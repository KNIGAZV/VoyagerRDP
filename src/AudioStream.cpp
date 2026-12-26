// SPDX-FileCopyrightText: 2026 VoyagerRDP Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "AudioStream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <freerdp/channels/rdpsnd.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/rdpsnd.h>
#include <winpr/synch.h>

#ifdef HAVE_PIPEWIRE_AUDIO
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#endif

#include "PeerContext_p.h"
#include "RdpConnection.h"
#include "krdp_logging.h"

namespace KRdp
{

namespace
{

std::mutex s_sinkNameMutex;
std::vector<int> s_activeSinkSlots;

int acquireSinkSlot()
{
    std::lock_guard<std::mutex> lock(s_sinkNameMutex);
    int slot = 1;
    while (std::find(s_activeSinkSlots.begin(), s_activeSinkSlots.end(), slot) != s_activeSinkSlots.end()) {
        ++slot;
    }
    s_activeSinkSlots.push_back(slot);
    return slot;
}

void releaseSinkSlot(int slot)
{
    if (slot <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_sinkNameMutex);
    s_activeSinkSlots.erase(std::remove(s_activeSinkSlots.begin(), s_activeSinkSlots.end(), slot), s_activeSinkSlots.end());
}

bool envTruthy(const char *name, bool defaultValue)
{
    const QByteArray raw = qgetenv(name).trimmed().toLower();
    if (raw.isEmpty()) {
        return defaultValue;
    }
    if (raw == "0" || raw == "false" || raw == "no" || raw == "off") {
        return false;
    }
    if (raw == "1" || raw == "true" || raw == "yes" || raw == "on") {
        return true;
    }
    return defaultValue;
}

int envIntClamped(const char *name, int defaultValue, int minValue, int maxValue)
{
    const QByteArray raw = qgetenv(name).trimmed();
    if (raw.isEmpty()) {
        return defaultValue;
    }
    bool ok = false;
    const int val = raw.toInt(&ok);
    if (!ok) {
        return defaultValue;
    }
    return std::clamp(val, minValue, maxValue);
}

int64_t nowMs()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

AUDIO_FORMAT makePcmFormat(UINT32 sampleRate, UINT16 channels, UINT16 bitsPerSample = 16)
{
    AUDIO_FORMAT fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = channels;
    fmt.nSamplesPerSec = sampleRate;
    fmt.wBitsPerSample = bitsPerSample;
    fmt.nBlockAlign = static_cast<UINT16>(channels * (bitsPerSample / 8));
    fmt.nAvgBytesPerSec = sampleRate * fmt.nBlockAlign;
    fmt.cbSize = 0;
    fmt.data = nullptr;
    return fmt;
}

int scoreClientPcmFormat(const AUDIO_FORMAT &fmt)
{
    if (fmt.wFormatTag != WAVE_FORMAT_PCM || fmt.wBitsPerSample != 16) {
        return -1;
    }
    if (fmt.nChannels != 1 && fmt.nChannels != 2) {
        return -1;
    }
    if (fmt.nSamplesPerSec < 8000 || fmt.nSamplesPerSec > 96000) {
        return -1;
    }
    if (fmt.nChannels == 2 && fmt.nSamplesPerSec == 48000) {
        return 1000;
    }
    if (fmt.nChannels == 2 && fmt.nSamplesPerSec == 44100) {
        return 900;
    }
    if (fmt.nChannels == 1 && fmt.nSamplesPerSec == 48000) {
        return 800;
    }
    if (fmt.nChannels == 2 && fmt.nSamplesPerSec == 22050) {
        return 700;
    }
    if (fmt.nChannels == 1 && fmt.nSamplesPerSec == 44100) {
        return 600;
    }
    return (fmt.nChannels == 2 ? 200 : 100) + static_cast<int>(fmt.nSamplesPerSec / 1000);
}

#ifdef HAVE_PIPEWIRE_AUDIO
QString parseJsonNodeName(const char *rawValue)
{
    if (!rawValue || rawValue[0] == 0) {
        return {};
    }
    const auto doc = QJsonDocument::fromJson(QByteArray(rawValue));
    if (!doc.isObject()) {
        return {};
    }
    return doc.object().value(QStringLiteral("name")).toString().trimmed();
}

QByteArray encodeJsonNodeName(const QString &name)
{
    return QJsonDocument(QJsonObject{{QStringLiteral("name"), name}}).toJson(QJsonDocument::Compact);
}

QString parseFilterSmartTargetNodeName(const char *rawValue)
{
    if (!rawValue || rawValue[0] == 0) {
        return {};
    }
    const QString raw = QString::fromUtf8(rawValue).trimmed();
    if (raw.isEmpty()) {
        return {};
    }
    // Support both relaxed SPA JSON ({ node.name = "..." }) and strict JSON ({"node.name": "..."}).
    // Require a valid key boundary so "target.node.name" or values containing "node.name" never match.
    const QString key = QStringLiteral("node.name");
    int searchFrom = 0;
    while (searchFrom < raw.size()) {
        int idx = raw.indexOf(key, searchFrom);
        if (idx < 0) {
            return {};
        }
        // Check character preceding the key (allowing optional opening quote).
        int prevIdx = idx - 1;
        QChar openQuote;
        if (prevIdx >= 0 && (raw[prevIdx] == QLatin1Char('"') || raw[prevIdx] == QLatin1Char('\''))) {
            openQuote = raw[prevIdx];
            --prevIdx;
        }
        while (prevIdx >= 0 && raw[prevIdx].isSpace()) {
            --prevIdx;
        }
        const bool validStart = (prevIdx < 0) || raw[prevIdx] == QLatin1Char('{') || raw[prevIdx] == QLatin1Char(',') || raw[prevIdx] == QLatin1Char(';');

        int after = idx + key.size();
        if (!openQuote.isNull()) {
            if (after >= raw.size() || raw[after] != openQuote) {
                searchFrom = idx + key.size();
                continue;
            }
            ++after;
        }
        while (after < raw.size() && raw[after].isSpace()) {
            ++after;
        }
        if (!validStart || after >= raw.size() || (raw[after] != QLatin1Char('=') && raw[after] != QLatin1Char(':'))) {
            searchFrom = idx + key.size();
            continue;
        }
        ++after;
        while (after < raw.size() && raw[after].isSpace()) {
            ++after;
        }
        if (after >= raw.size()) {
            return {};
        }
        const QChar quote = (raw[after] == QLatin1Char('"') || raw[after] == QLatin1Char('\'')) ? raw[after++] : QChar();
        int end = after;
        while (end < raw.size()) {
            const QChar ch = raw[end];
            if (!quote.isNull()) {
                if (ch == quote) {
                    break;
                }
            } else if (ch.isSpace() || ch == QLatin1Char('}') || ch == QLatin1Char(',') || ch == QLatin1Char(';')) {
                break;
            }
            ++end;
        }
        return raw.mid(after, end - after).trimmed();
    }
    return {};
}

bool isFilterChainNode(const struct spa_dict *props)
{
    if (!props) {
        return false;
    }
    if (const char *lg = spa_dict_lookup(props, PW_KEY_NODE_LINK_GROUP); lg && lg[0] != 0) {
        return true;
    }
    if (const char *grp = spa_dict_lookup(props, PW_KEY_NODE_GROUP); grp && std::strncmp(grp, "filter-chain", 12) == 0) {
        return true;
    }
    if (const char *smart = spa_dict_lookup(props, "filter.smart"); smart && std::strcmp(smart, "true") == 0) {
        return true;
    }
    if (const char *passive = spa_dict_lookup(props, "node.passive"); passive && std::strcmp(passive, "true") == 0) {
        return true;
    }
    if (const char *virt = spa_dict_lookup(props, "node.virtual"); virt && std::strcmp(virt, "true") == 0) {
        return true;
    }
    return false;
}
#endif

} // namespace

class KRDP_NO_EXPORT AudioStream::Private
{
public:
    explicit Private(AudioStream *qq, RdpConnection *conn)
        : q(qq)
        , connection(conn)
    {
        serverFormats = {
            makePcmFormat(48000, 2, 16),
            makePcmFormat(44100, 2, 16),
            makePcmFormat(48000, 1, 16),
            makePcmFormat(22050, 2, 16),
        };
        latencyMs = envIntClamped("KRDP_AUDIO_LATENCY_MS", 40, 10, 200);
        silenceTailMs = envIntClamped("KRDP_AUDIO_SILENCE_MS", 250, 50, 5000);
        // WinPR implements manual-reset events reliably (auto-reset logs an error).
        dataEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        if (!dataEvent || dataEvent == INVALID_HANDLE_VALUE) {
            qCWarning(KRDP) << "RDPSND failed to create manual-reset dataEvent";
            dataEvent = nullptr;
        }
    }

    ~Private()
    {
        close();
        if (dataEvent && dataEvent != INVALID_HANDLE_VALUE) {
            CloseHandle(dataEvent);
            dataEvent = nullptr;
        }
    }

    static BOOL onChannelIdAssigned(RdpsndServerContext *ctx, UINT32 channelId)
    {
        qCInfo(KRDP) << "RDPSND DVC channel assigned id=" << channelId;
        (void)ctx;
        return TRUE;
    }

    static void onActivated(RdpsndServerContext *ctx)
    {
        auto *self = static_cast<Private *>(ctx->data);
        if (!self) {
            return;
        }
        self->handleActivated();
    }

    static UINT onTrainingConfirm(RdpsndServerContext *ctx, UINT16 timestamp, UINT16 packsize)
    {
        (void)ctx;
        qCDebug(KRDP) << "RDPSND TrainingConfirm ts=" << timestamp << "size=" << packsize;
        return CHANNEL_RC_OK;
    }

    static UINT onConfirmBlock(RdpsndServerContext *ctx, BYTE confirmBlockNum, UINT16 wtimestamp)
    {
        auto *self = static_cast<Private *>(ctx->data);
        if (self) {
            self->confirmedBlocks.fetch_add(1, std::memory_order_relaxed);
        }
        (void)confirmBlockNum;
        (void)wtimestamp;
        return CHANNEL_RC_OK;
    }

    void handleActivated()
    {
        if (!rdpsnd || !connection) {
            return;
        }
        auto *peer = connection->rdpPeer();
        auto *settings = (peer && peer->context) ? peer->context->settings : nullptr;
        if (settings && freerdp_settings_get_bool(settings, FreeRDP_RemoteConsoleAudio)) {
            qCInfo(KRDP) << "RDPSND client requested RemoteConsoleAudio (audiomode=1); leaving audio on PC";
            return;
        }

        if (!rdpsnd->client_formats || rdpsnd->num_client_formats == 0) {
            qCWarning(KRDP) << "RDPSND client offered no audio formats";
            return;
        }

        int bestIdx = -1;
        int bestScore = -1;
        for (UINT16 i = 0; i < rdpsnd->num_client_formats; ++i) {
            const int sc = scoreClientPcmFormat(rdpsnd->client_formats[i]);
            if (sc > bestScore) {
                bestScore = sc;
                bestIdx = static_cast<int>(i);
            }
        }
        if (bestIdx < 0) {
            qCWarning(KRDP) << "RDPSND client offered" << rdpsnd->num_client_formats << "formats, none compatible with 16-bit PCM";
            return;
        }

        const AUDIO_FORMAT &chosen = rdpsnd->client_formats[bestIdx];
        const AUDIO_FORMAT newFormat = makePcmFormat(chosen.nSamplesPerSec, chosen.nChannels, 16);
        rdpsnd->latency = static_cast<UINT32>(latencyMs);

        // Stop any prior PipeWire capture before mutating srcFormat so the RT callback never races or mismatches format.
        active.store(false, std::memory_order_release);
#ifdef HAVE_PIPEWIRE_AUDIO
        if (pwLoop) {
            stopPipeWireCapture();
        }
#endif
        srcFormat = newFormat;
        rdpsnd->src_format = &srcFormat;

        const UINT rc = rdpsnd->SelectFormat(rdpsnd, static_cast<UINT16>(bestIdx));
        if (rc != CHANNEL_RC_OK) {
            qCWarning(KRDP) << "RDPSND SelectFormat failed rc=" << rc;
            return;
        }

        chunkFrames = std::max<size_t>(1, srcFormat.nSamplesPerSec / 50); // 20 ms chunks
        chunkBytes = chunkFrames * srcFormat.nBlockAlign;
        {
            std::lock_guard<std::mutex> lock(ringMutex);
            // ~240 ms ring buffer (12 chunks)
            ringBuffer.assign(chunkBytes * 12, 0);
            ringRead = 0;
            ringWrite = 0;
            ringUsed = 0;
        }
        active.store(true, std::memory_order_release);
        lastNonSilentMs.store(0, std::memory_order_relaxed);
        qCInfo(KRDP) << "RDPSND activated:" << srcFormat.nSamplesPerSec << "Hz" << srcFormat.nChannels
                     << "ch 16-bit PCM (clientIdx=" << bestIdx << "dvc=" << usingDvc
                     << "clientVer=" << rdpsnd->clientVersion << "latencyMs=" << latencyMs << ")";

        if (envTruthy("KRDP_AUDIO_CAPTURE", true)) {
            startPipeWireCapture();
        }
    }

#ifdef HAVE_PIPEWIRE_AUDIO
    struct SavedTargetMeta {
        bool hadValue = false;
        std::string type;
        std::string value;
    };

    static void onPwCoreDone(void *userdata, uint32_t id, int seq)
    {
        auto *self = static_cast<Private *>(userdata);
        if (!self || id != PW_ID_CORE) {
            return;
        }
        if (seq == self->pendingSyncSeq) {
            self->doneSyncSeq = seq;
            pw_thread_loop_signal(self->pwLoop, false);
        }
    }

    bool isOurOrKrdpSink(const QString &name) const
    {
        if (name.isEmpty()) {
            return false;
        }
        if (name.startsWith(QStringLiteral("krdp_audio_sink"))) {
            return true;
        }
        if (!sinkName.isEmpty() && (name == sinkName || name == sinkName + QStringLiteral(".monitor"))) {
            return true;
        }
        return false;
    }

    // Must be called while pwLoop is locked.
    void syncCoreLocked(int timeoutSec = 1)
    {
        if (!pwCore || !pwLoop) {
            return;
        }
        const int seq = pw_core_sync(pwCore, PW_ID_CORE, pendingSyncSeq);
        if (seq < 0) {
            qCWarning(KRDP) << "pw_core_sync failed rc=" << seq;
            return;
        }
        pendingSyncSeq = seq;
        const int64_t deadline = nowMs() + timeoutSec * 1000;
        while (doneSyncSeq != pendingSyncSeq && nowMs() < deadline) {
            pw_thread_loop_timed_wait(pwLoop, 1);
        }
    }

    // Must be called while pwLoop is locked.
    void applyDefaultSinkLocked(const char *reason)
    {
        if (!redirectEnabled || closing.load(std::memory_order_acquire) || !defaultMetadata || ourSinkId == SPA_ID_INVALID) {
            return;
        }
        const QByteArray json = encodeJsonNodeName(sinkName);
        if (pw_metadata_set_property(defaultMetadata, PW_ID_CORE, "default.audio.sink", "Spa:String:JSON", json.constData()) >= 0) {
            switchedDefaultSink = true;
            currentDefaultSink = sinkName;
            if (!loggedRedirect) {
                loggedRedirect = true;
                qCInfo(KRDP) << "Audio redirected via PipeWire metadata:" << previousDefaultSink << "->" << sinkName << "(" << reason << ")";
            } else {
                qCInfo(KRDP) << "Audio redirect re-applied via PipeWire metadata:" << sinkName << "(" << reason << ")";
            }
        } else {
            qCWarning(KRDP) << "pw_metadata_set_property(default.audio.sink) failed for" << sinkName;
        }
    }

    struct PendingNodeProbe {
        Private *self = nullptr;
        uint32_t id = SPA_ID_INVALID;
        struct pw_node *node = nullptr;
        struct spa_hook listener{};
    };

    static void onProbeNodeInfo(void *userdata, const struct pw_node_info *info)
    {
        auto *probe = static_cast<PendingNodeProbe *>(userdata);
        if (!probe || !probe->self || !info) {
            return;
        }
        auto *self = probe->self;
        const uint32_t id = probe->id;
        // Tear down probe listener/proxy after receiving the full property dict once.
        spa_hook_remove(&probe->listener);
        if (probe->node) {
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(probe->node));
            probe->node = nullptr;
        }
        const bool isFilter = isFilterChainNode(info->props);
        const char *nodeName = info->props ? spa_dict_lookup(info->props, PW_KEY_NODE_NAME) : nullptr;
        const bool isOurs = nodeName && self->isOurOrKrdpSink(QString::fromUtf8(nodeName));
        auto it = self->pendingProbes.find(id);
        if (it != self->pendingProbes.end()) {
            self->pendingProbes.erase(it);
        }
        if (isFilter || isOurs) {
            qCDebug(KRDP) << "Skipping virtual/filter audio stream node" << id << (nodeName ? nodeName : "");
            return;
        }
        self->moveStreamLocked(id);
    }

    // Must be called while pwLoop is locked.
    void inspectAndMoveStreamLocked(uint32_t streamId)
    {
        if (!pwRegistry || !redirectEnabled || closing.load(std::memory_order_acquire) || ourSinkSerial == 0) {
            return;
        }
        if (movedStreamTargets.find(streamId) != movedStreamTargets.end() || pendingProbes.find(streamId) != pendingProbes.end()) {
            return;
        }
        auto *node = static_cast<struct pw_node *>(pw_registry_bind(pwRegistry, streamId, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
        if (!node) {
            return;
        }
        auto probe = std::make_unique<PendingNodeProbe>();
        probe->self = this;
        probe->id = streamId;
        probe->node = node;
        static const struct pw_node_events nodeEvents = []() {
            struct pw_node_events ev{};
            ev.version = PW_VERSION_NODE_EVENTS;
            ev.info = &Private::onProbeNodeInfo;
            return ev;
        }();
        pw_node_add_listener(node, &probe->listener, &nodeEvents, probe.get());
        pendingProbes.emplace(streamId, std::move(probe));
    }

    void clearPendingProbesLocked()
    {
        for (auto &[id, probe] : pendingProbes) {
            (void)id;
            if (probe && probe->node) {
                spa_hook_remove(&probe->listener);
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(probe->node));
                probe->node = nullptr;
            }
        }
        pendingProbes.clear();
    }

    // Must be called while pwLoop is locked.
    void moveStreamLocked(uint32_t streamId)
    {
        if (!redirectEnabled || closing.load(std::memory_order_acquire) || !defaultMetadata || ourSinkSerial == 0) {
            return;
        }
        if (movedStreamTargets.find(streamId) != movedStreamTargets.end()) {
            return;
        }
        SavedTargetMeta prev{};
        if (auto it = streamTargetMeta.find(streamId); it != streamTargetMeta.end()) {
            prev = it->second;
        }
        const std::string serialStr = std::to_string(ourSinkSerial);
        if (pw_metadata_set_property(defaultMetadata, streamId, "target.object", "Spa:Id", serialStr.c_str()) >= 0) {
            movedStreamTargets.emplace(streamId, std::move(prev));
            qCInfo(KRDP) << "Moved audio stream node" << streamId << "to" << sinkName << "(serial=" << ourSinkSerial << ")";
        }
    }

    struct SinkVolumeProbe {
        Private *self = nullptr;
        struct pw_node *node = nullptr;
        struct spa_hook listener{};
        bool gotInfo = false;
        bool isSmartFilter = false;
        QString smartTargetName;
        uint32_t driverId = SPA_ID_INVALID;
        bool gotProps = false;
        bool hasMute = false;
        bool mute = false;
        bool hasVolume = false;
        float volume = 1.0f;
        std::vector<float> channelVolumes;
    };

    static void onSinkVolumeNodeInfo(void *userdata, const struct pw_node_info *info)
    {
        auto *probe = static_cast<SinkVolumeProbe *>(userdata);
        if (!probe || !info || probe->gotInfo || !info->props) {
            return;
        }
        probe->gotInfo = true;
        if (const char *smart = spa_dict_lookup(info->props, "filter.smart"); smart && std::strcmp(smart, "true") == 0) {
            probe->isSmartFilter = true;
        }
        if (const char *target = spa_dict_lookup(info->props, "filter.smart.target")) {
            probe->smartTargetName = parseFilterSmartTargetNodeName(target);
        }
        if (const char *drv = spa_dict_lookup(info->props, "node.driver-id"); drv && drv[0] >= '0' && drv[0] <= '9') {
            errno = 0;
            char *endPtr = nullptr;
            const unsigned long parsed = std::strtoul(drv, &endPtr, 10);
            if (errno == 0 && endPtr && *endPtr == 0 && parsed != SPA_ID_INVALID && parsed <= UINT32_MAX) {
                probe->driverId = static_cast<uint32_t>(parsed);
            }
        }
    }

    static void onSinkVolumeParam(void *userdata, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
    {
        (void)seq;
        (void)index;
        (void)next;
        auto *probe = static_cast<SinkVolumeProbe *>(userdata);
        if (!probe || id != SPA_PARAM_Props || !param || probe->gotProps) {
            return;
        }
        bool muteVal = false;
        float volVal = 1.0f;
        const struct spa_pod *chVolsPod = nullptr;
        const int parsed = spa_pod_parse_object(
            param,
            SPA_TYPE_OBJECT_Props, nullptr,
            SPA_PROP_mute, SPA_POD_OPT_Bool(&muteVal),
            SPA_PROP_volume, SPA_POD_OPT_Float(&volVal),
            SPA_PROP_channelVolumes, SPA_POD_OPT_Pod(&chVolsPod));
        if (parsed < 0) {
            return;
        }
        // Check which keys were actually present via iterator.
        const auto *obj = reinterpret_cast<const struct spa_pod_object *>(param);
        struct spa_pod_prop *prop = nullptr;
        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key == SPA_PROP_mute && spa_pod_is_bool(&prop->value)) {
                bool b = false;
                if (spa_pod_get_bool(&prop->value, &b) == 0) {
                    probe->hasMute = true;
                    probe->mute = b;
                }
            } else if (prop->key == SPA_PROP_volume && spa_pod_is_float(&prop->value)) {
                float f = 1.0f;
                if (spa_pod_get_float(&prop->value, &f) == 0 && std::isfinite(f)) {
                    probe->hasVolume = true;
                    probe->volume = std::clamp(f, 0.0f, 1.5f);
                }
            } else if (prop->key == SPA_PROP_channelVolumes && chVolsPod == &prop->value) {
                uint32_t nVals = 0;
                uint32_t elemSize = 0;
                uint32_t elemType = 0;
                const auto *arr = static_cast<const float *>(spa_pod_get_array_full(&prop->value, &nVals, &elemSize, &elemType));
                if (arr && elemType == SPA_TYPE_Float && elemSize == sizeof(float) && nVals > 0 && nVals <= 16) {
                    probe->channelVolumes.clear();
                    probe->channelVolumes.reserve(nVals);
                    for (uint32_t i = 0; i < nVals; ++i) {
                        if (std::isfinite(arr[i])) {
                            probe->channelVolumes.push_back(std::clamp(arr[i], 0.0f, 1.5f));
                        }
                    }
                }
            }
        }
        probe->gotProps = true;
    }

    // Must be called while pwLoop is locked.
    void syncVolumeFromPreviousSinkLocked()
    {
        if (!pwRegistry || !pwStream) {
            return;
        }
        QString targetName = previousDefaultSink;
        if (targetName.isEmpty() || isOurOrKrdpSink(targetName)) {
            targetName = configuredDefaultSink;
        }
        if (targetName.isEmpty() || isOurOrKrdpSink(targetName)) {
            return;
        }
        static const struct pw_node_events ev = []() {
            struct pw_node_events e{};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = &Private::onSinkVolumeNodeInfo;
            e.param = &Private::onSinkVolumeParam;
            return e;
        }();

        QString resolvedName = targetName;
        QString lastValidName = targetName;
        std::vector<uint32_t> visitedIds;
        bool filterMuted = false;
        bool sawFilterMute = false;
        bool hasLastValid = false;
        SinkVolumeProbe lastValid{};

        for (int hop = 0; hop < 4; ++hop) {
            auto it = sinkNodeIdsByName.find(resolvedName);
            if (it == sinkNodeIdsByName.end() || it->second == SPA_ID_INVALID) {
                break;
            }
            const uint32_t nodeId = it->second;
            if (std::find(visitedIds.begin(), visitedIds.end(), nodeId) != visitedIds.end()) {
                break;
            }
            visitedIds.push_back(nodeId);

            auto *node = static_cast<struct pw_node *>(pw_registry_bind(pwRegistry, nodeId, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
            if (!node) {
                break;
            }
            SinkVolumeProbe cur{};
            cur.self = this;
            cur.node = node;
            pw_node_add_listener(node, &cur.listener, &ev, &cur);
            pw_node_enum_params(node, 0, SPA_PARAM_Props, 0, 1, nullptr);
            syncCoreLocked(1);
            spa_hook_remove(&cur.listener);
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(node));

            if (cur.gotProps && (cur.hasMute || cur.hasVolume || !cur.channelVolumes.empty())) {
                lastValid = cur;
                lastValidName = resolvedName;
                hasLastValid = true;
            }
            if (!cur.isSmartFilter) {
                break;
            }
            if (cur.hasMute) {
                sawFilterMute = true;
                filterMuted = filterMuted || cur.mute;
            }

            QString nextName;
            if (!cur.smartTargetName.isEmpty()) {
                if (!isOurOrKrdpSink(cur.smartTargetName)
                    && sinkNodeIdsByName.find(cur.smartTargetName) != sinkNodeIdsByName.end()) {
                    nextName = cur.smartTargetName;
                }
            } else if (cur.driverId != SPA_ID_INVALID && cur.driverId != nodeId) {
                for (const auto &[candName, candId] : sinkNodeIdsByName) {
                    if (candId == cur.driverId && !isOurOrKrdpSink(candName)) {
                        nextName = candName;
                        break;
                    }
                }
            }
            if (nextName.isEmpty() || nextName == resolvedName) {
                break;
            }
            qCInfo(KRDP) << "Resolved filter.smart sink" << resolvedName << "->" << nextName << "for volume inheritance";
            resolvedName = nextName;
        }

        SinkVolumeProbe probe = hasLastValid ? lastValid : SinkVolumeProbe{};
        if (sawFilterMute && filterMuted) {
            probe.hasMute = true;
            probe.mute = true;
            probe.gotProps = true;
        }
        targetName = hasLastValid ? lastValidName : resolvedName;

        if (!probe.gotProps || (!probe.hasMute && !probe.hasVolume && probe.channelVolumes.empty())) {
            return;
        }
        // Build SPA_PARAM_Props matching our stream channel count.
        const uint32_t outCh = std::max<uint32_t>(1, srcFormat.nChannels);
        const float masterMul = (probe.hasVolume && std::isfinite(probe.volume)) ? probe.volume : 1.0f;
        std::vector<float> outVols;
        if (!probe.channelVolumes.empty()) {
            if (probe.channelVolumes.size() == outCh) {
                outVols = probe.channelVolumes;
            } else {
                float sum = 0.0f;
                for (float v : probe.channelVolumes) {
                    sum += v;
                }
                const float avg = sum / static_cast<float>(probe.channelVolumes.size());
                outVols.assign(outCh, avg);
            }
            if (std::abs(masterMul - 1.0f) > 1e-4f) {
                for (float &v : outVols) {
                    v = std::clamp(v * masterMul, 0.0f, 1.5f);
                }
            }
        } else if (probe.hasVolume) {
            outVols.assign(outCh, std::clamp(probe.volume, 0.0f, 1.5f));
        }

        uint8_t podBuf[512];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuf, sizeof(podBuf));
        struct spa_pod_frame frame{};
        spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
        if (probe.hasMute) {
            spa_pod_builder_prop(&b, SPA_PROP_mute, 0);
            spa_pod_builder_bool(&b, probe.mute);
        }
        if (!outVols.empty()) {
            spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
            spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, static_cast<uint32_t>(outVols.size()), outVols.data());
        }
        const auto *propsPod = static_cast<const struct spa_pod *>(spa_pod_builder_pop(&b, &frame));
        if (propsPod) {
            const int rc = pw_stream_set_param(pwStream, SPA_PARAM_Props, propsPod);
            if (rc >= 0) {
                qCInfo(KRDP) << "Inherited initial audio volume from" << targetName
                             << "mute=" << probe.mute
                             << "ch0=" << (outVols.empty() ? -1.0f : outVols[0]);
            } else {
                qCWarning(KRDP) << "pw_stream_set_param(SPA_PARAM_Props) failed rc=" << rc;
            }
        }
    }

    // Must be called while pwLoop is locked.
    void applyInitialRedirectLocked()
    {
        if (!redirectEnabled || initialRedirectDone || !defaultMetadata || ourSinkId == SPA_ID_INVALID) {
            return;
        }
        if (previousDefaultSink.isEmpty() && !configuredDefaultSink.isEmpty() && !isOurOrKrdpSink(configuredDefaultSink)) {
            previousDefaultSink = configuredDefaultSink;
        }
        if (!configuredDefaultSource.isEmpty() && !isOurOrKrdpSink(configuredDefaultSource)) {
            if (previousDefaultSource.isEmpty()
                || (!sourceNodeIdsByName.empty() && sourceNodeIdsByName.find(previousDefaultSource) == sourceNodeIdsByName.end())) {
                previousDefaultSource = configuredDefaultSource;
            }
        }
        initialRedirectDone = true;
        // Event-driven guard window only for WirePlumber startup recomputation right after node creation.
        redirectGuardUntilMs = nowMs() + 5000;
        sinkReapplyCount = 0;
        sourceRestoreCount = 0;
        applyDefaultSinkLocked("initial");
        for (const uint32_t streamId : movableStreamIds) {
            inspectAndMoveStreamLocked(streamId);
        }
    }

    // Must be called while pwLoop is locked.
    void restoreSystemAudioLocked()
    {
        if (!defaultMetadata) {
            return;
        }
        if (switchedDefaultSink && !previousDefaultSink.isEmpty() && (currentDefaultSink == sinkName || currentDefaultSink.isEmpty())) {
            const QByteArray json = encodeJsonNodeName(previousDefaultSink);
            pw_metadata_set_property(defaultMetadata, PW_ID_CORE, "default.audio.sink", "Spa:String:JSON", json.constData());
            qCInfo(KRDP) << "Audio restored via PipeWire metadata: default.audio.sink ->" << previousDefaultSink;
        }
        if (restoredSourceToOriginal && !previousDefaultSource.isEmpty() && (isOurOrKrdpSink(currentDefaultSource) || currentDefaultSource.isEmpty())) {
            const QByteArray json = encodeJsonNodeName(previousDefaultSource);
            pw_metadata_set_property(defaultMetadata, PW_ID_CORE, "default.audio.source", "Spa:String:JSON", json.constData());
            qCInfo(KRDP) << "Audio source restored via PipeWire metadata: default.audio.source ->" << previousDefaultSource;
        }
        const std::string ourSerialStr = std::to_string(ourSinkSerial);
        for (const auto &[streamId, saved] : movedStreamTargets) {
            auto curIt = streamTargetMeta.find(streamId);
            if (ourSinkSerial == 0 || curIt == streamTargetMeta.end() || curIt->second.value != ourSerialStr) {
                continue; // User or another RDP session moved this stream; do not override.
            }
            if (saved.hadValue) {
                pw_metadata_set_property(defaultMetadata, streamId, "target.object", saved.type.c_str(), saved.value.c_str());
            } else {
                pw_metadata_set_property(defaultMetadata, streamId, "target.object", nullptr, nullptr);
            }
        }
        clearPendingProbesLocked();
        if (switchedDefaultSink || restoredSourceToOriginal || !movedStreamTargets.empty()) {
            syncCoreLocked(1);
        }
        switchedDefaultSink = false;
        restoredSourceToOriginal = false;
        movedStreamTargets.clear();
        initialRedirectDone = false;
    }

    static int onPwMetadataProperty(void *userdata, uint32_t subject, const char *key, const char *type, const char *value)
    {
        auto *self = static_cast<Private *>(userdata);
        if (!self || !key) {
            return 0;
        }
        const bool isClosing = self->closing.load(std::memory_order_acquire);

        if (subject == PW_ID_CORE) {
            if (std::strcmp(key, "default.configured.audio.sink") == 0) {
                const QString name = parseJsonNodeName(value);
                if (!name.isEmpty()) {
                    self->configuredDefaultSink = name;
                    if (self->previousDefaultSink.isEmpty() && !self->isOurOrKrdpSink(name)) {
                        self->previousDefaultSink = name;
                    }
                }
            } else if (std::strcmp(key, "default.configured.audio.source") == 0) {
                const QString name = parseJsonNodeName(value);
                if (!name.isEmpty()) {
                    self->configuredDefaultSource = name;
                    if (self->previousDefaultSource.isEmpty() && !self->isOurOrKrdpSink(name)) {
                        self->previousDefaultSource = name;
                    }
                }
            } else if (std::strcmp(key, "default.audio.sink") == 0) {
                const QString name = parseJsonNodeName(value);
                self->currentDefaultSink = name;
                if (self->previousDefaultSink.isEmpty() && !name.isEmpty() && !self->isOurOrKrdpSink(name)) {
                    self->previousDefaultSink = name;
                }
                if (!isClosing && self->initialRedirectDone && self->redirectEnabled && !name.isEmpty() && name != self->sinkName) {
                    if (nowMs() <= self->redirectGuardUntilMs && self->sinkReapplyCount < 5) {
                        ++self->sinkReapplyCount;
                        self->applyDefaultSinkLocked("wireplumber-race");
                    }
                }
            } else if (std::strcmp(key, "default.audio.source") == 0) {
                const QString name = parseJsonNodeName(value);
                self->currentDefaultSource = name;
                if (self->previousDefaultSource.isEmpty() && !name.isEmpty() && !self->isOurOrKrdpSink(name)
                    && (self->sourceNodeIdsByName.empty() || self->sourceNodeIdsByName.find(name) != self->sourceNodeIdsByName.end())) {
                    self->previousDefaultSource = name;
                }
                // Prevent WirePlumber from switching the default mic to our virtual sink monitor.
                if (!isClosing && self->redirectEnabled && self->switchedDefaultSink && self->isOurOrKrdpSink(name) && !self->previousDefaultSource.isEmpty()
                    && self->sourceRestoreCount < 5) {
                    ++self->sourceRestoreCount;
                    const QByteArray json = encodeJsonNodeName(self->previousDefaultSource);
                    pw_metadata_set_property(self->defaultMetadata, PW_ID_CORE, "default.audio.source", "Spa:String:JSON", json.constData());
                    self->restoredSourceToOriginal = true;
                    qCInfo(KRDP) << "Kept default.audio.source on" << self->previousDefaultSource << "instead of virtual sink monitor";
                }
            }
        } else if (std::strcmp(key, "target.object") == 0) {
            if (value && value[0] != 0) {
                self->streamTargetMeta[subject] = SavedTargetMeta{true, type ? std::string(type) : std::string(), std::string(value)};
            } else {
                self->streamTargetMeta.erase(subject);
            }
        }
        return 0;
    }

    static void onPwRegistryGlobal(void *userdata, uint32_t id, uint32_t permissions, const char *type, uint32_t version, const struct spa_dict *props)
    {
        (void)permissions;
        (void)version;
        auto *self = static_cast<Private *>(userdata);
        if (!self || !type || !props || self->closing.load(std::memory_order_acquire)) {
            return;
        }

        if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && !self->defaultMetadata) {
            const char *metaName = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
            if (metaName && std::strcmp(metaName, "default") == 0) {
                static const struct pw_metadata_events metadataEvents = []() {
                    struct pw_metadata_events ev{};
                    ev.version = PW_VERSION_METADATA_EVENTS;
                    ev.property = &Private::onPwMetadataProperty;
                    return ev;
                }();
                self->defaultMetadataId = id;
                self->defaultMetadata = static_cast<struct pw_metadata *>(pw_registry_bind(self->pwRegistry, id, type, PW_VERSION_METADATA, 0));
                if (self->defaultMetadata) {
                    pw_metadata_add_listener(self->defaultMetadata, &self->defaultMetadataListener, &metadataEvents, self);
                }
            }
            return;
        }

        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
            const char *nodeName = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            if (nodeName && self->sinkName == QString::fromUtf8(nodeName)) {
                self->ourSinkId = id;
                if (const char *serialStr = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL)) {
                    self->ourSinkSerial = std::strtoull(serialStr, nullptr, 10);
                }
                qCDebug(KRDP) << "PipeWire registry resolved virtual sink id=" << self->ourSinkId << "serial=" << self->ourSinkSerial;
                return;
            }
            if (mediaClass && std::strcmp(mediaClass, "Audio/Sink") == 0 && nodeName && nodeName[0] != 0) {
                self->sinkNodeIdsByName[QString::fromUtf8(nodeName)] = id;
                return;
            }
            if (mediaClass && std::strcmp(mediaClass, "Audio/Source") == 0 && nodeName && nodeName[0] != 0) {
                self->sourceNodeIdsByName[QString::fromUtf8(nodeName)] = id;
                return;
            }
            if (mediaClass && std::strcmp(mediaClass, "Stream/Output/Audio") == 0 && !isFilterChainNode(props)) {
                if (nodeName && self->isOurOrKrdpSink(QString::fromUtf8(nodeName))) {
                    return;
                }
                if (std::find(self->movableStreamIds.begin(), self->movableStreamIds.end(), id) == self->movableStreamIds.end()) {
                    self->movableStreamIds.push_back(id);
                }
            }
        }
    }

    static void onPwRegistryGlobalRemove(void *userdata, uint32_t id)
    {
        auto *self = static_cast<Private *>(userdata);
        if (!self) {
            return;
        }
        if (id == self->defaultMetadataId && self->defaultMetadata) {
            spa_hook_remove(&self->defaultMetadataListener);
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(self->defaultMetadata));
            self->defaultMetadata = nullptr;
            self->defaultMetadataId = SPA_ID_INVALID;
        }
        if (id == self->ourSinkId) {
            self->ourSinkId = SPA_ID_INVALID;
            self->ourSinkSerial = 0;
        }
        self->movableStreamIds.erase(std::remove(self->movableStreamIds.begin(), self->movableStreamIds.end(), id), self->movableStreamIds.end());
        if (auto it = self->pendingProbes.find(id); it != self->pendingProbes.end()) {
            if (it->second && it->second->node) {
                spa_hook_remove(&it->second->listener);
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(it->second->node));
                it->second->node = nullptr;
            }
            self->pendingProbes.erase(it);
        }
        self->movedStreamTargets.erase(id);
        self->streamTargetMeta.erase(id);
        for (auto it = self->sinkNodeIdsByName.begin(); it != self->sinkNodeIdsByName.end();) {
            if (it->second == id) {
                it = self->sinkNodeIdsByName.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = self->sourceNodeIdsByName.begin(); it != self->sourceNodeIdsByName.end();) {
            if (it->second == id) {
                it = self->sourceNodeIdsByName.erase(it);
            } else {
                ++it;
            }
        }
    }

    static void onPwStreamStateChanged(void *userdata, enum pw_stream_state oldState, enum pw_stream_state newState, const char *error)
    {
        auto *self = static_cast<Private *>(userdata);
        (void)oldState;
        if (!self) {
            return;
        }
        if (error) {
            qCWarning(KRDP) << "PipeWire audio sink state error:" << error;
        } else {
            qCDebug(KRDP) << "PipeWire audio sink state:" << pw_stream_state_as_string(newState);
        }
        if (self->pwLoop) {
            self->pwState.store(static_cast<int>(newState), std::memory_order_release);
            pw_thread_loop_signal(self->pwLoop, false);
        }
    }

    static void onPwStreamProcess(void *userdata)
    {
        auto *self = static_cast<Private *>(userdata);
        if (!self || !self->pwStream || self->closing.load(std::memory_order_acquire)) {
            return;
        }
        struct pw_buffer *b = pw_stream_dequeue_buffer(self->pwStream);
        if (!b) {
            return;
        }
        if (b->buffer && b->buffer->n_datas > 0) {
            const struct spa_data &d = b->buffer->datas[0];
            if (d.data && d.chunk && d.chunk->size > 0 && d.chunk->offset < d.maxsize) {
                const uint32_t avail = std::min<uint32_t>(d.chunk->size, d.maxsize - d.chunk->offset);
                const uint8_t *ptr = static_cast<const uint8_t *>(d.data) + d.chunk->offset;
                self->pushPcmBytes(ptr, avail);
            }
        }
        pw_stream_queue_buffer(self->pwStream, b);
    }

    bool startPipeWireCapture()
    {
        if (pwLoop) {
            return true;
        }
        static std::once_flag s_pwInitFlag;
        std::call_once(s_pwInitFlag, []() {
            pw_init(nullptr, nullptr);
        });

        redirectEnabled = envTruthy("KRDP_AUDIO_REDIRECT_DEFAULT", true);

        const QByteArray overrideName = qgetenv("KRDP_AUDIO_SINK_NAME").trimmed();
        if (!overrideName.isEmpty()) {
            sinkName = QString::fromUtf8(overrideName);
            sinkSlot = 0;
        } else {
            sinkSlot = acquireSinkSlot();
            sinkName = (sinkSlot == 1)
                ? QStringLiteral("krdp_audio_sink")
                : QStringLiteral("krdp_audio_sink_%1").arg(sinkSlot);
        }
        const QByteArray sinkNameUtf8 = sinkName.toUtf8();
        const QByteArray latencyProp = QStringLiteral("%1/%2").arg(chunkFrames).arg(srcFormat.nSamplesPerSec).toUtf8();

        pwLoop = pw_thread_loop_new("krdp_audio", nullptr);
        if (!pwLoop) {
            qCWarning(KRDP) << "Failed to create PipeWire thread loop";
            if (sinkSlot > 0) {
                releaseSinkSlot(sinkSlot);
                sinkSlot = 0;
            }
            return false;
        }
        pwContext = pw_context_new(pw_thread_loop_get_loop(pwLoop), nullptr, 0);
        if (!pwContext) {
            qCWarning(KRDP) << "Failed to create PipeWire context";
            stopPipeWireCapture();
            return false;
        }
        if (pw_thread_loop_start(pwLoop) < 0) {
            qCWarning(KRDP) << "Failed to start PipeWire thread loop";
            stopPipeWireCapture();
            return false;
        }

        pw_thread_loop_lock(pwLoop);
        pwCore = pw_context_connect(pwContext, nullptr, 0);
        if (!pwCore) {
            pw_thread_loop_unlock(pwLoop);
            qCWarning(KRDP) << "Failed to connect to PipeWire daemon for audio capture";
            stopPipeWireCapture();
            return false;
        }

        static const struct pw_core_events coreEvents = []() {
            struct pw_core_events ev{};
            ev.version = PW_VERSION_CORE_EVENTS;
            ev.done = &Private::onPwCoreDone;
            return ev;
        }();
        pw_core_add_listener(pwCore, &pwCoreListener, &coreEvents, this);

        static const struct pw_registry_events registryEvents = []() {
            struct pw_registry_events ev{};
            ev.version = PW_VERSION_REGISTRY_EVENTS;
            ev.global = &Private::onPwRegistryGlobal;
            ev.global_remove = &Private::onPwRegistryGlobalRemove;
            return ev;
        }();
        pwRegistry = pw_core_get_registry(pwCore, PW_VERSION_REGISTRY, 0);
        if (pwRegistry) {
            pw_registry_add_listener(pwRegistry, &pwRegistryListener, &registryEvents, this);
        } else {
            qCWarning(KRDP) << "pw_core_get_registry returned null; audio redirect and volume inheritance disabled";
        }

        struct pw_properties *props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CLASS, "Audio/Sink",
            PW_KEY_NODE_VIRTUAL, "true",
            PW_KEY_NODE_NAME, sinkNameUtf8.constData(),
            PW_KEY_NODE_DESCRIPTION, "Remote Desktop Audio (KRdp)",
            PW_KEY_NODE_PAUSE_ON_IDLE, "false",
            PW_KEY_NODE_PASSIVE, "false",
            PW_KEY_OBJECT_LINGER, "false",
            PW_KEY_NODE_LATENCY, latencyProp.constData(),
            nullptr);

        static const struct pw_stream_events streamEvents = []() {
            struct pw_stream_events ev{};
            ev.version = PW_VERSION_STREAM_EVENTS;
            ev.state_changed = &Private::onPwStreamStateChanged;
            ev.process = &Private::onPwStreamProcess;
            return ev;
        }();

        pwState.store(static_cast<int>(PW_STREAM_STATE_UNCONNECTED), std::memory_order_release);
        pwStream = pw_stream_new(pwCore, sinkNameUtf8.constData(), props);
        if (!pwStream) {
            pw_thread_loop_unlock(pwLoop);
            qCWarning(KRDP) << "Failed to create PipeWire virtual audio sink";
            stopPipeWireCapture();
            return false;
        }
        pw_stream_add_listener(pwStream, &pwStreamListener, &streamEvents, this);

        uint8_t podBuf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuf, sizeof(podBuf));
        struct spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_S16_LE;
        info.rate = srcFormat.nSamplesPerSec;
        info.channels = srcFormat.nChannels;
        if (srcFormat.nChannels == 2) {
            info.position[0] = SPA_AUDIO_CHANNEL_FL;
            info.position[1] = SPA_AUDIO_CHANNEL_FR;
        } else {
            info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        }
        const struct spa_pod *params[1];
        params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

        const int connectRc = pw_stream_connect(
            pwStream,
            PW_DIRECTION_INPUT,
            PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
            params,
            1);
        if (connectRc < 0) {
            pw_thread_loop_unlock(pwLoop);
            qCWarning(KRDP) << "pw_stream_connect failed rc=" << connectRc;
            stopPipeWireCapture();
            return false;
        }

        // First roundtrip discovers existing metadata + active streams + binds "default" metadata.
        syncCoreLocked(1);
        // Second roundtrip delivers all metadata properties (default sink/source/targets) and our new node ID/serial.
        syncCoreLocked(1);

        const auto finalState = static_cast<pw_stream_state>(pwState.load(std::memory_order_acquire));
        if (finalState == PW_STREAM_STATE_ERROR) {
            pw_thread_loop_unlock(pwLoop);
            qCWarning(KRDP) << "PipeWire virtual sink entered error state";
            stopPipeWireCapture();
            return false;
        }

        qCInfo(KRDP) << "PipeWire virtual audio sink created:" << sinkName
                     << srcFormat.nSamplesPerSec << "Hz" << srcFormat.nChannels << "ch"
                     << "(id=" << ourSinkId << "serial=" << ourSinkSerial << ")";

        syncVolumeFromPreviousSinkLocked();
        if (redirectEnabled) {
            applyInitialRedirectLocked();
        }
        pw_thread_loop_unlock(pwLoop);
        return true;
    }

    void stopPipeWireCapture()
    {
        if (pwLoop) {
            pw_thread_loop_lock(pwLoop);
            restoreSystemAudioLocked();
            if (defaultMetadata) {
                spa_hook_remove(&defaultMetadataListener);
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(defaultMetadata));
                defaultMetadata = nullptr;
                defaultMetadataId = SPA_ID_INVALID;
            }
            if (pwRegistry) {
                spa_hook_remove(&pwRegistryListener);
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(pwRegistry));
                pwRegistry = nullptr;
            }
            if (pwStream) {
                spa_hook_remove(&pwStreamListener);
                pw_stream_destroy(pwStream);
                pwStream = nullptr;
            }
            if (pwCore) {
                spa_hook_remove(&pwCoreListener);
                pw_core_disconnect(pwCore);
                pwCore = nullptr;
            }
            pw_thread_loop_unlock(pwLoop);
            pw_thread_loop_stop(pwLoop);
        }
        if (pwContext) {
            pw_context_destroy(pwContext);
            pwContext = nullptr;
        }
        if (pwLoop) {
            pw_thread_loop_destroy(pwLoop);
            pwLoop = nullptr;
        }
        if (sinkSlot > 0) {
            releaseSinkSlot(sinkSlot);
            sinkSlot = 0;
        }
    }
#else
    bool startPipeWireCapture()
    {
        qCWarning(KRDP) << "Built without libpipewire-0.3; RDPSND active without local PipeWire sink capture";
        return false;
    }
    void stopPipeWireCapture() {}
#endif

    void pushPcmBytes(const uint8_t *data, size_t size)
    {
        const size_t align = srcFormat.nBlockAlign > 0 ? srcFormat.nBlockAlign : 4;
        const size_t aligned = size - (size % align);
        if (aligned == 0) {
            return;
        }

        // Detect non-silent audio (threshold > 1 LSB to ignore rounding dither), avoiding unaligned dereference.
        const size_t sampleCount = aligned / sizeof(int16_t);
        bool hasSignal = false;
        for (size_t i = 0; i < sampleCount; ++i) {
            int16_t sample = 0;
            std::memcpy(&sample, data + i * sizeof(int16_t), sizeof(sample));
            if (sample > 1 || sample < -1) {
                hasSignal = true;
                break;
            }
        }
        if (hasSignal) {
            lastNonSilentMs.store(nowMs(), std::memory_order_relaxed);
        }

        bool shouldSignal = false;
        {
            std::lock_guard<std::mutex> lock(ringMutex);
            const size_t cap = ringBuffer.size();
            if (cap == 0) {
                return;
            }
            if (aligned >= cap) {
                const uint8_t *tail = data + (aligned - cap);
                std::memcpy(ringBuffer.data(), tail, cap);
                ringRead = 0;
                ringWrite = 0;
                ringUsed = cap;
            } else {
                if (aligned > cap - ringUsed) {
                    size_t drop = aligned - (cap - ringUsed);
                    drop = ((drop + align - 1) / align) * align;
                    if (drop > ringUsed) {
                        drop = ringUsed;
                    }
                    ringRead = (ringRead + drop) % cap;
                    ringUsed -= drop;
                }
                const size_t first = std::min(aligned, cap - ringWrite);
                std::memcpy(ringBuffer.data() + ringWrite, data, first);
                if (first < aligned) {
                    std::memcpy(ringBuffer.data(), data + first, aligned - first);
                }
                ringWrite = (ringWrite + aligned) % cap;
                ringUsed += aligned;
            }
            shouldSignal = (ringUsed >= chunkBytes);
        }
        if (shouldSignal && dataEvent && dataEvent != INVALID_HANDLE_VALUE) {
            SetEvent(dataEvent);
        }
    }

    bool popChunk(std::vector<uint8_t> &out, bool &moreReady)
    {
        std::lock_guard<std::mutex> lock(ringMutex);
        const size_t cap = ringBuffer.size();
        if (cap == 0 || ringUsed < chunkBytes) {
            moreReady = false;
            if (dataEvent && dataEvent != INVALID_HANDLE_VALUE) {
                ResetEvent(dataEvent);
            }
            return false;
        }
        out.resize(chunkBytes);
        const size_t first = std::min(chunkBytes, cap - ringRead);
        std::memcpy(out.data(), ringBuffer.data() + ringRead, first);
        if (first < chunkBytes) {
            std::memcpy(out.data() + first, ringBuffer.data(), chunkBytes - first);
        }
        ringRead = (ringRead + chunkBytes) % cap;
        ringUsed -= chunkBytes;
        moreReady = (ringUsed >= chunkBytes);
        if (!moreReady && dataEvent && dataEvent != INVALID_HANDLE_VALUE) {
            ResetEvent(dataEvent);
        }
        return true;
    }

    void close()
    {
        bool expected = false;
        if (!closing.compare_exchange_strong(expected, true)) {
            return;
        }
        active.store(false, std::memory_order_release);
        if (dataEvent && dataEvent != INVALID_HANDLE_VALUE) {
            ResetEvent(dataEvent);
        }
        stopPipeWireCapture();
        if (rdpsnd) {
            if (initialized && rdpsnd->Close) {
                rdpsnd->Close(rdpsnd);
            }
            // server_formats/src_format are owned by Private (std::array / member), not FreeRDP.
            rdpsnd->server_formats = nullptr;
            rdpsnd->num_server_formats = 0;
            rdpsnd->src_format = nullptr;
            rdpsnd_server_context_free(rdpsnd);
            rdpsnd = nullptr;
        }
        initialized = false;
    }

    AudioStream *q = nullptr;
    RdpConnection *connection = nullptr;
    RdpsndServerContext *rdpsnd = nullptr;
    HANDLE dataEvent = nullptr;

    std::array<AUDIO_FORMAT, 4> serverFormats{};
    AUDIO_FORMAT srcFormat{};
    int latencyMs = 40;
    int silenceTailMs = 250;
    size_t chunkFrames = 960;
    size_t chunkBytes = 3840;

    bool initialized = false;
    bool attemptedStatic = false;
    bool attemptedDvc = false;
    bool usingDvc = false;
    std::atomic<bool> active{false};
    std::atomic<bool> closing{false};

    std::mutex ringMutex;
    std::vector<uint8_t> ringBuffer;
    size_t ringRead = 0;
    size_t ringWrite = 0;
    size_t ringUsed = 0;
    std::atomic<int64_t> lastNonSilentMs{0};
    std::atomic<uint64_t> bytesSent{0};
    std::atomic<uint64_t> confirmedBlocks{0};
    std::atomic<bool> loggedFirstSend{false};
    std::vector<uint8_t> sendScratch;
    int64_t lastWarnMs = 0;

    QString sinkName;
    int sinkSlot = 0;
    bool redirectEnabled = true;

#ifdef HAVE_PIPEWIRE_AUDIO
    struct pw_thread_loop *pwLoop = nullptr;
    struct pw_context *pwContext = nullptr;
    struct pw_core *pwCore = nullptr;
    struct pw_registry *pwRegistry = nullptr;
    struct pw_metadata *defaultMetadata = nullptr;
    struct pw_stream *pwStream = nullptr;
    struct spa_hook pwCoreListener{};
    struct spa_hook pwRegistryListener{};
    struct spa_hook defaultMetadataListener{};
    struct spa_hook pwStreamListener{};

    std::atomic<int> pwState{0};
    int pendingSyncSeq = 0;
    int doneSyncSeq = -1;

    uint32_t defaultMetadataId = SPA_ID_INVALID;
    uint32_t ourSinkId = SPA_ID_INVALID;
    uint64_t ourSinkSerial = 0;

    QString previousDefaultSink;
    QString configuredDefaultSink;
    QString currentDefaultSink;
    QString previousDefaultSource;
    QString configuredDefaultSource;
    QString currentDefaultSource;

    bool initialRedirectDone = false;
    bool switchedDefaultSink = false;
    bool restoredSourceToOriginal = false;
    bool loggedRedirect = false;
    int64_t redirectGuardUntilMs = 0;
    int sinkReapplyCount = 0;
    int sourceRestoreCount = 0;

    std::map<QString, uint32_t> sinkNodeIdsByName;
    std::map<QString, uint32_t> sourceNodeIdsByName;
    std::vector<uint32_t> movableStreamIds;
    std::map<uint32_t, std::unique_ptr<PendingNodeProbe>> pendingProbes;
    std::map<uint32_t, SavedTargetMeta> streamTargetMeta;
    std::map<uint32_t, SavedTargetMeta> movedStreamTargets;
#endif
};

AudioStream::AudioStream(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>(this, session))
{
}

AudioStream::~AudioStream() = default;

bool AudioStream::isEnabledFromEnv()
{
    return envTruthy("KRDP_AUDIO", true);
}

bool AudioStream::initialize(bool staticChannelJoined, bool drdynvcReady)
{
    if (!isEnabledFromEnv() || d->closing.load(std::memory_order_acquire)) {
        return true;
    }
    if (d->initialized) {
        return true;
    }

    auto *peer = d->connection ? d->connection->rdpPeer() : nullptr;
    if (!peer || !peer->context) {
        return true;
    }
    auto *settings = peer->context->settings;
    if (settings && freerdp_settings_get_bool(settings, FreeRDP_RemoteConsoleAudio)) {
        return true;
    }

    auto *peerCtx = reinterpret_cast<PeerContext *>(peer->context);
    if (!peerCtx->virtualChannelManager) {
        return true;
    }

    const QByteArray dvcEnv = qgetenv("KRDP_AUDIO_DVC").trimmed();
    const bool forceDvc = (dvcEnv == "1" || dvcEnv.toLower() == "true");
    const bool allowDvcFallback = (dvcEnv != "0" && dvcEnv.toLower() != "false");

    bool useDvc = false;
    if (forceDvc) {
        if (!drdynvcReady || d->attemptedDvc) {
            return true;
        }
        useDvc = true;
    } else if (staticChannelJoined && !d->attemptedStatic) {
        useDvc = false;
    } else if (!staticChannelJoined && allowDvcFallback && drdynvcReady && !d->attemptedDvc) {
        if (settings && !freerdp_settings_get_bool(settings, FreeRDP_AudioPlayback)) {
            return true;
        }
        useDvc = true;
    } else {
        return true;
    }

    if (useDvc) {
        d->attemptedDvc = true;
    } else {
        d->attemptedStatic = true;
    }

    auto *rdpsnd = rdpsnd_server_context_new(peerCtx->virtualChannelManager);
    if (!rdpsnd) {
        qCWarning(KRDP) << "Failed to allocate RdpsndServerContext";
        return true;
    }

    rdpsnd->data = d.get();
    rdpsnd->rdpcontext = peer->context;
    rdpsnd->use_dynamic_virtual_channel = useDvc ? TRUE : FALSE;
    rdpsnd->server_formats = d->serverFormats.data();
    rdpsnd->num_server_formats = d->serverFormats.size();
    rdpsnd->src_format = &d->serverFormats[0];
    rdpsnd->latency = static_cast<UINT32>(d->latencyMs);
    rdpsnd->Activated = &Private::onActivated;
    rdpsnd->TrainingConfirm = &Private::onTrainingConfirm;
    rdpsnd->ConfirmBlock = &Private::onConfirmBlock;
    rdpsnd->ChannelIdAssigned = &Private::onChannelIdAssigned;

    const UINT rc = rdpsnd->Initialize(rdpsnd, FALSE);
    if (rc != CHANNEL_RC_OK) {
        qCInfo(KRDP) << "RDPSND Initialize failed (dvc=" << useDvc << "rc=" << rc << "); audio disabled for this session";
        rdpsnd_server_context_free(rdpsnd);
        return true;
    }

    d->rdpsnd = rdpsnd;
    d->usingDvc = useDvc;
    d->initialized = true;
    qCInfo(KRDP) << "RDPSND channel initialized (dvc=" << useDvc << ")";
    return true;
}

bool AudioStream::handleMessages()
{
    if (!d->rdpsnd || !d->initialized || d->closing.load(std::memory_order_acquire)) {
        return true;
    }
    const UINT rc = rdpsnd_server_handle_messages(d->rdpsnd);
    if (rc != CHANNEL_RC_OK && rc != ERROR_NO_DATA) {
        qCWarning(KRDP) << "rdpsnd_server_handle_messages rc=" << rc;
    }
    return true;
}

void AudioStream::flush()
{
    if (!d->active.load(std::memory_order_acquire) || !d->rdpsnd || d->closing.load(std::memory_order_acquire)) {
        if (d->dataEvent && d->dataEvent != INVALID_HANDLE_VALUE) {
            ResetEvent(d->dataEvent);
        }
        return;
    }

    constexpr int maxChunksPerWake = 4;
    for (int i = 0; i < maxChunksPerWake; ++i) {
        bool moreReady = false;
        if (!d->popChunk(d->sendScratch, moreReady)) {
            break;
        }
        const int64_t now = nowMs();
        const int64_t lastSig = d->lastNonSilentMs.load(std::memory_order_relaxed);
        if (lastSig == 0 || (now - lastSig) > d->silenceTailMs) {
            continue; // skip pure idle silence to save bandwidth
        }
        const uint16_t ts = static_cast<uint16_t>(now & 0xFFFF);
        if (!sendPcmFrames(d->sendScratch.data(), d->chunkFrames, ts)) {
            break;
        }
    }
}

void AudioStream::enqueuePcmFrames(const void *data, size_t nframes)
{
    if (!data || nframes == 0 || !d->active.load(std::memory_order_acquire)) {
        return;
    }
    const size_t align = d->srcFormat.nBlockAlign > 0 ? d->srcFormat.nBlockAlign : 4;
    if (nframes > std::numeric_limits<size_t>::max() / align) {
        return;
    }
    d->pushPcmBytes(static_cast<const uint8_t *>(data), nframes * align);
}

bool AudioStream::sendPcmFrames(const void *data, size_t nframes, uint16_t timestampMs)
{
    if (!data || nframes == 0 || !d->rdpsnd || !d->active.load(std::memory_order_acquire)) {
        return false;
    }
    const UINT rc = d->rdpsnd->SendSamples(d->rdpsnd, data, nframes, timestampMs);
    if (rc != CHANNEL_RC_OK) {
        const int64_t now = nowMs();
        if (now - d->lastWarnMs > 2000) {
            qCWarning(KRDP) << "RDPSND SendSamples failed rc=" << rc;
            d->lastWarnMs = now;
        }
        return false;
    }
    const uint64_t total = d->bytesSent.fetch_add(nframes * d->srcFormat.nBlockAlign, std::memory_order_relaxed) + nframes * d->srcFormat.nBlockAlign;
    bool expectedLog = false;
    if (d->loggedFirstSend.compare_exchange_strong(expectedLog, true)) {
        qCInfo(KRDP) << "RDPSND first audio packet sent:" << total << "bytes" << d->srcFormat.nSamplesPerSec << "Hz" << d->srcFormat.nChannels << "ch";
    }
    return true;
}

HANDLE AudioStream::eventHandle() const
{
    if (!d->rdpsnd || !d->initialized) {
        return nullptr;
    }
    HANDLE h = rdpsnd_server_get_event_handle(d->rdpsnd);
    return (h == INVALID_HANDLE_VALUE) ? nullptr : h;
}

HANDLE AudioStream::dataEventHandle() const
{
    return d->dataEvent;
}

bool AudioStream::isInitialized() const
{
    return d->initialized;
}

bool AudioStream::isActive() const
{
    return d->active.load(std::memory_order_acquire);
}

AUDIO_FORMAT AudioStream::selectedFormat() const
{
    return d->srcFormat;
}

uint64_t AudioStream::bytesSent() const
{
    return d->bytesSent.load(std::memory_order_relaxed);
}

void AudioStream::close()
{
    d->close();
}

} // namespace KRdp

#include "moc_AudioStream.cpp"
