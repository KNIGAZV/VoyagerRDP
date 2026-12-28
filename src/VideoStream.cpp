// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// This file is roughly based on grd-rdp-graphics-pipeline.c from Gnome Remote
// Desktop which is:
//
// SPDX-FileCopyrightText: 2021 Pascal Nowack
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoStream.h"
#include "FramePacing.h"
#include "DesktopEncoder.h"
#include "MonitorLayout.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

#include <QDateTime>
#include <QGuiApplication>
#include <QQueue>
#include <QScreen>
#include <QSet>

#include <freerdp/codec/color.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/region.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>

#include "NetworkDetection.h"
#include "PeerContext_p.h"
#include "RdpConnection.h"

#include "krdp_logging.h"

namespace KRdp
{

namespace clk = std::chrono;

static bool hasTargetFrameRateEnv(int &envRate)
{
    bool ok = false;
    const int envFps = qEnvironmentVariableIntValue("KRDP_TARGET_FPS", &ok);
    if (ok && envFps >= 15 && envFps <= 240) {
        envRate = envFps;
        return true;
    }
    return false;
}

static int detectTargetFrameRate()
{
    int envRate = 60;
    if (hasTargetFrameRateEnv(envRate)) {
        return envRate;
    }
    // Start conservatively at 60 Hz until captured frames report their real active refresh rate
    // (avoids inheriting 240/300 Hz from a disabled physical monitor during virtual sessions).
    return 60;
}

static int computeEncoderBitrate(const QSize &size, int fps)
{
    bool ok = false;
    const int envMbps = qEnvironmentVariableIntValue("KRDP_NVENC_MAXRATE_MBPS", &ok);
    if (ok && envMbps >= 4 && envMbps <= 150) {
        return envMbps * 1000000;
    }
    const double pixelsPerSec = double(size.width()) * double(size.height()) * double(std::clamp(fps, 30, 240));
    const double bits = pixelsPerSec * 0.08;
    return int(std::clamp(bits, 16000000.0, 60000000.0));
}

static bool canSplitDualH264(const VideoFrame &frame, bool useProgressive)
{
    if (useProgressive || frame.screens.size() != 2) {
        return false;
    }
    const bool forceSplit = (qgetenv("KRDP_SPLIT_H264") == "1");
    if (!forceSplit && frame.size.width() <= 4096) {
        return false;
    }
    const QRect bounds(QPoint(0, 0), frame.size);
    for (const QRect &r : frame.screens) {
        if (!bounds.contains(r) || r.width() < 200 || r.height() < 200 ||
            r.width() > 4096 || r.height() > 4096 || (r.width() & 1) || (r.height() & 1)) {
            return false;
        }
    }
    return true;
}

struct RdpCapsInformation {
    uint32_t version;
    RDPGFX_CAPSET capSet;
    bool avcSupported : 1 = false;
    bool yuv420Supported : 1 = false;
};

const char *capVersionToString(uint32_t version)
{
    switch (version) {
    case RDPGFX_CAPVERSION_107:
        return "RDPGFX_CAPVERSION_107";
    case RDPGFX_CAPVERSION_106:
        return "RDPGFX_CAPVERSION_106";
    case RDPGFX_CAPVERSION_105:
        return "RDPGFX_CAPVERSION_105";
    case RDPGFX_CAPVERSION_104:
        return "RDPGFX_CAPVERSION_104";
    case RDPGFX_CAPVERSION_103:
        return "RDPGFX_CAPVERSION_103";
    case RDPGFX_CAPVERSION_102:
        return "RDPGFX_CAPVERSION_102";
    case RDPGFX_CAPVERSION_101:
        return "RDPGFX_CAPVERSION_101";
    case RDPGFX_CAPVERSION_10:
        return "RDPGFX_CAPVERSION_10";
    case RDPGFX_CAPVERSION_81:
        return "RDPGFX_CAPVERSION_81";
    case RDPGFX_CAPVERSION_8:
        return "RDPGFX_CAPVERSION_8";
    default:
        return "UNKNOWN_VERSION";
    }
}

static RdpCapsInformation capsFromSet(const RDPGFX_CAPSET &set)
{
    RdpCapsInformation caps{};
    caps.version = set.version;
    caps.capSet = set;

    if (set.version >= RDPGFX_CAPVERSION_104) {
        caps.yuv420Supported = true;
        caps.avcSupported = !(set.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED);
    } else if (set.version >= RDPGFX_CAPVERSION_10) {
        caps.avcSupported = !(set.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED);
    } else if (set.version == RDPGFX_CAPVERSION_81 && (set.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED)) {
        caps.avcSupported = true;
        caps.yuv420Supported = true;
    }
    return caps;
}

static RdpCapsInformation selectCapsInformation(const std::vector<RdpCapsInformation> &caps, bool &useProgressive)
{
    const auto highestVersion = [](const std::vector<RdpCapsInformation> &pool) {
        return *std::max_element(pool.begin(), pool.end(), [](const auto &a, const auto &b) {
            return a.version < b.version;
        });
    };

    std::vector<RdpCapsInformation> avcCaps;
    for (const auto &c : caps) {
        if (c.avcSupported && c.yuv420Supported) {
            avcCaps.push_back(c);
        }
    }
    if (!avcCaps.empty()) {
        useProgressive = false;
        return highestVersion(avcCaps);
    }

    std::vector<RdpCapsInformation> stdCaps;
    for (const auto &c : caps) {
        if (c.version <= RDPGFX_CAPVERSION_107) {
            stdCaps.push_back(c);
        }
    }
    useProgressive = true;
    return highestVersion(stdCaps.empty() ? caps : stdCaps);
}

BOOL gfxChannelIdAssigned(RdpgfxServerContext *context, uint32_t channelId)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    if (stream->onChannelIdAssigned(channelId)) {
        return TRUE;
    }
    return FALSE;
}

uint32_t gfxCapsAdvertise(RdpgfxServerContext *context, const RDPGFX_CAPS_ADVERTISE_PDU *capsAdvertise)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    return stream->onCapsAdvertise(capsAdvertise);
}

uint32_t gfxFrameAcknowledge(RdpgfxServerContext *context, const RDPGFX_FRAME_ACKNOWLEDGE_PDU *frameAcknowledge)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    return stream->onFrameAcknowledge(frameAcknowledge);
}

uint32_t gfxQoEFrameAcknowledge(RdpgfxServerContext *, const RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU *)
{
    return CHANNEL_RC_OK;
}

struct Surface {
    uint16_t id;
    QSize size;
};

struct ClientDisplays {
    QList<QRect> rects;
    int primary = 0;
};

static ClientDisplays clientDisplays(const rdpSettings *settings)
{
    ClientDisplays out;
    if (freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) != 2) {
        return {};
    }
    auto *defs = static_cast<const rdpMonitor *>(freerdp_settings_get_pointer(settings, FreeRDP_MonitorDefArray));
    if (!defs) {
        return {};
    }
    int primaryCount = 0;
    for (int i = 0; i < 2; ++i) {
        const auto &m = defs[i];
        if (m.width < 200 || m.height < 200 || m.width > 8192 || m.height > 8192 ||
            m.x < -8192 || m.y < -8192 || m.x > 8192 || m.y > 8192) {
            return {};
        }
        out.rects.append(QRect(m.x, m.y, m.width, m.height));
        if (m.is_primary) {
            out.primary = i;
            ++primaryCount;
        }
    }
    if (primaryCount != 1 || !DesktopMap::valid(out.rects)) {
        return {};
    }
    return out;
}

// RAII wrapper around FreeRDP's C REGION16 so early returns cannot leak bands.
struct Region16 {
    REGION16 region;
    Region16()
    {
        region16_init(&region);
    }
    ~Region16()
    {
        region16_uninit(&region);
    }
    Region16(const Region16 &) = delete;
    Region16 &operator=(const Region16 &) = delete;
};

// Builds an AVC420 surface command that references |data|. The region rect and
// quant quality stay alive as long as the command that points at them.
struct Avc420Command {
    RDPGFX_AVC420_BITMAP_STREAM stream{};
    RECTANGLE_16 rect{};
    RDPGFX_H264_QUANT_QUALITY quality{22, 0, 100};
    RDPGFX_SURFACE_COMMAND command{};

    Avc420Command(uint16_t surfaceId, const QByteArray &data, QSize size)
    {
        rect = {0, 0, UINT16(size.width()), UINT16(size.height())};
        stream.data = reinterpret_cast<BYTE *>(const_cast<char *>(data.constData()));
        stream.length = UINT32(data.size());
        stream.meta.numRegionRects = 1;
        stream.meta.regionRects = &rect;
        stream.meta.quantQualityVals = &quality;

        command.surfaceId = surfaceId;
        command.format = PIXEL_FORMAT_BGRX32;
        command.codecId = RDPGFX_CODECID_AVC420;
        command.left = 0;
        command.top = 0;
        command.right = UINT16(size.width());
        command.bottom = UINT16(size.height());
        command.extra = &stream;
    }
};

class KRDP_NO_EXPORT VideoStream::Private
{
public:
    using RdpGfxContextPtr = std::unique_ptr<RdpgfxServerContext, decltype(&rdpgfx_server_context_free)>;
    using ProgressivePtr = std::unique_ptr<PROGRESSIVE_CONTEXT, decltype(&progressive_context_free)>;

    enum class StatsMode {
        Progressive,
        H264Single,
        H264Split,
    };

    RdpConnection *session = nullptr;

    RdpGfxContextPtr gfxContext = RdpGfxContextPtr(nullptr, rdpgfx_server_context_free);

    uint32_t frameId = 0;

    uint16_t nextSurfaceId = 1;
    Surface surface{};

    std::mutex graphicsMutex;
    std::mutex mapMutex;
    DesktopMap mapping;
    DesktopMap::RenderCache renderCache;
    VideoFrame lastRawFrame;
    clk::steady_clock::time_point lastRawSnapshotAt{};
    DesktopEncoder encoder;
    QSize encoderSize;
    bool encoderRgba = false;
    int encoderFps = 60;

    std::array<DesktopEncoder, 2> splitEncoders;
    std::array<Surface, 2> splitSurfaces{};
    QList<QRect> splitRects;
    bool splitActive = false;
    bool splitRgba = false;
    int splitFps = 60;
    int maxFrameRate = 60;

    ProgressivePtr progressive = ProgressivePtr(nullptr, progressive_context_free);
    std::atomic_bool useProgressive = false;
    QImage prevProgressiveImage;
    std::atomic_bool pendingReset = true;
    std::atomic_bool enabled = false;
    std::atomic_bool capsConfirmed = false;

    std::jthread frameSubmissionThread;
    std::mutex frameQueueMutex;

    QQueue<VideoFrame> frameQueue;
    QSet<uint32_t> pendingFrames;

    std::mutex pendingFramesMutex;

    std::mutex pacingMutex;
    FramePacing pacing;
    std::atomic_int requestedFrameRate = 60;
    std::condition_variable_any frameReady;

    std::atomic_int frameDelay = 0;

    bool statsEnabled = qEnvironmentVariableIsSet("KRDP_STATS");
    clk::steady_clock::time_point statsStart = clk::steady_clock::now();
    int statsFrames = 0;
    qint64 statsBytes = 0;
    double statsComposeMs = 0.0;
    double statsEncodeMs = 0.0;
    double statsCopyMs = 0.0;
    double statsDiffMs = 0.0;
    double statsSwsMs = 0.0;
    qint64 statsTiles = 0;
    std::atomic_int statsRawFrames = 0;

    clk::steady_clock::time_point lastFrameSent{};
    std::atomic_bool ackSuspended = false;

    struct FrameStats {
        qint64 bytes = 0;
        double copyMs = 0.0;
        double composeMs = 0.0;
        double swsMs = 0.0;
        double encodeMs = 0.0;
        double diffMs = 0.0;
        qint64 tiles = 0;
    };

    int maxPendingFrames() const
    {
        return useProgressive ? 4 : std::clamp(maxFrameRate / 15, 4, 12);
    }

    // Frame preparation.
    const QImage *composeFrame(VideoFrame &frame, double &composeMs);

    // RDPGFX surfaces.
    bool createSurface(uint16_t &surfaceId, QSize size);
    bool mapSurfaceToOutput(uint16_t surfaceId, QPoint origin);

    // Encoder setup.
    DesktopEncoder::Config makeEncoderConfig(QSize size, bool wantRgba) const;
    bool reopenSingleEncoder(QSize size, bool wantRgba);
    bool reopenSplitEncoders(const VideoFrame &frame, bool wantRgba);

    // Codec paths.
    bool encodeProgressiveFrame(VideoStream &owner, VideoFrame &frame, const VideoFrame &incoming, bool &reset, const QImage &image, double composeMs);
    bool encodeSingleH264Frame(VideoFrame &frame, bool &reset, const QImage &image, bool wantRgba, double composeMs, double copyMs);
    void encodeSplitH264Frame(VideoStream &owner, VideoFrame &frame, bool &reset, const QImage &image, bool wantRgba, double composeMs, double copyMs);

    // Progressive diff helpers.
    bool collectDirtyTiles(const QImage &image, const VideoFrame &incoming, Region16 &region, std::vector<RECTANGLE_16> &tiles) const;
    int compressProgressive(const QImage &image, const REGION16 *region, BYTE **dstData, UINT32 *dstSize);
    void updatePreviousImage(const QImage &image, const std::vector<RECTANGLE_16> &tiles);

    // Frame submission.
    uint32_t queueFrameForAck();
    void dropQueuedFrame(uint32_t frameId);
    bool sendGfxFrame(uint32_t id, RDPGFX_SURFACE_COMMAND *commands, int count);
    void submitFrame(const VideoFrame &frame, bool progressiveFrame);

    // Stats.
    void recordStats(const FrameStats &stats);
    void logStatsIfDue(clk::steady_clock::time_point now, StatsMode mode, bool hasDamage);
};

const QImage *VideoStream::Private::composeFrame(VideoFrame &frame, double &composeMs)
{
    const auto displays = clientDisplays(session->rdpPeerContext()->settings);
    DesktopMap map = DesktopMap::make(frame.screens, displays.rects, displays.primary);
    if (map.target.isEmpty()) {
        qCWarning(KRDP) << "composeFrame: map.target is empty; screens=" << frame.screens << "clientRects=" << displays.rects;
        pendingReset = true;
        return nullptr;
    }

    const auto tCompose0 = clk::steady_clock::now();
    const QImage &image = map.renderInto(frame.raw, renderCache);
    const auto tCompose1 = clk::steady_clock::now();
    if (image.isNull()) {
        qCWarning(KRDP) << "composeFrame: renderInto returned null image; raw=" << frame.raw.size() << frame.raw.format();
        pendingReset = true;
        return nullptr;
    }

    frame.size = image.size();
    frame.screens = map.target;
    frame.wireMonitors = map.wireMonitors;
    frame.primaryScreen = map.primaryTarget;
    {
        std::lock_guard lock(mapMutex);
        mapping = std::move(map);
    }

    composeMs = clk::duration<double, std::milli>(tCompose1 - tCompose0).count();
    return &image;
}

bool VideoStream::Private::createSurface(uint16_t &surfaceId, QSize size)
{
    RDPGFX_CREATE_SURFACE_PDU createSurfacePdu{};
    createSurfacePdu.width = size.width();
    createSurfacePdu.height = size.height();
    surfaceId = nextSurfaceId++;
    createSurfacePdu.surfaceId = surfaceId;
    createSurfacePdu.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
    return gfxContext->CreateSurface(gfxContext.get(), &createSurfacePdu) == CHANNEL_RC_OK;
}

bool VideoStream::Private::mapSurfaceToOutput(uint16_t surfaceId, QPoint origin)
{
    RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU mapSurfaceToOutputPdu{};
    mapSurfaceToOutputPdu.outputOriginX = UINT32(origin.x());
    mapSurfaceToOutputPdu.outputOriginY = UINT32(origin.y());
    mapSurfaceToOutputPdu.surfaceId = surfaceId;
    return gfxContext->MapSurfaceToOutput(gfxContext.get(), &mapSurfaceToOutputPdu) == CHANNEL_RC_OK;
}

DesktopEncoder::Config VideoStream::Private::makeEncoderConfig(QSize size, bool wantRgba) const
{
    DesktopEncoder::Config config{size};
    config.fps = maxFrameRate;
    config.gopSize = std::max(config.fps * 2, 60);
    config.bitrate = computeEncoderBitrate(config.size, config.fps);
    config.rgbaOrder = wantRgba;
    return config;
}

bool VideoStream::Private::reopenSingleEncoder(QSize size, bool wantRgba)
{
    bool hw = qEnvironmentVariable("KRDP_DESKTOP_VIDEO") != QStringLiteral("software");
    const DesktopEncoder::Config config = makeEncoderConfig(size, wantRgba);
    if (hw && !encoder.open(config, true)) {
        qCWarning(KRDP) << "NVENC unavailable, falling back to CPU" << encoder.error();
        hw = false;
    }
    if (!hw && !encoder.open(config, false)) {
        qCWarning(KRDP) << encoder.error();
        return false;
    }
    qCInfo(KRDP) << "Desktop H264" << (hw ? "NVENC" : "x264") << size
                 << (wantRgba ? "RGB0" : "BGR0") << "fps=" << config.fps;
    encoderSize = size;
    encoderRgba = wantRgba;
    encoderFps = maxFrameRate;
    return true;
}

bool VideoStream::Private::reopenSplitEncoders(const VideoFrame &frame, bool wantRgba)
{
    const bool wantHw = qEnvironmentVariable("KRDP_DESKTOP_VIDEO") != QStringLiteral("software");
    for (int i = 0; i < 2; ++i) {
        bool hw = wantHw;
        const DesktopEncoder::Config config = makeEncoderConfig(frame.screens[i].size(), wantRgba);
        if (hw && !splitEncoders[i].open(config, true)) {
            qCWarning(KRDP) << "NVENC unavailable for monitor" << i << "falling back to CPU" << splitEncoders[i].error();
            hw = false;
        }
        if (!hw && !splitEncoders[i].open(config, false)) {
            qCWarning(KRDP) << splitEncoders[i].error();
            return false;
        }
        qCInfo(KRDP) << "Desktop H264 split[" << i << "]" << (hw ? "NVENC" : "x264")
                     << config.size << (wantRgba ? "RGB0" : "BGR0") << "fps=" << config.fps;
    }
    return true;
}

bool VideoStream::Private::collectDirtyTiles(const QImage &image, const VideoFrame &incoming, Region16 &region, std::vector<RECTANGLE_16> &tiles) const
{
    const int W = image.width();
    const int H = image.height();
    const bool useDamage = incoming.hasDamage && (&image == &incoming.raw);

    if (useDamage) {
        if (incoming.damage.isEmpty()) {
            return false;
        }
        const int tilesX = (W + 63) / 64;
        const int tilesY = (H + 63) / 64;
        std::vector<uint8_t> seen(size_t(tilesX) * size_t(tilesY), 0);
        for (const QRect &dr : incoming.damage) {
            const QRect cr = dr.intersected(QRect(0, 0, W, H));
            if (cr.isEmpty()) {
                continue;
            }
            const int tx0 = cr.left() / 64;
            const int tx1 = cr.right() / 64;
            const int ty0 = cr.top() / 64;
            const int ty1 = cr.bottom() / 64;
            for (int gy = ty0; gy <= ty1; ++gy) {
                for (int gx = tx0; gx <= tx1; ++gx) {
                    uint8_t &s = seen[size_t(gy) * size_t(tilesX) + size_t(gx)];
                    if (s) {
                        continue;
                    }
                    s = 1;
                    const int tx = gx * 64;
                    const int ty = gy * 64;
                    const int tw = std::min(64, W - tx);
                    const int th = std::min(64, H - ty);
                    const RECTANGLE_16 r{uint16_t(tx), uint16_t(ty), uint16_t(tx + tw), uint16_t(ty + th)};
                    tiles.push_back(r);
                    region16_union_rect(&region.region, &region.region, &r);
                }
            }
        }
        return !tiles.empty();
    }

    // Sequential row-major scan eliminates L1/L2 cache thrashing across wide multi-monitor buffers
    const int tilesX = (W + 63) / 64;
    const int tilesY = (H + 63) / 64;
    std::vector<uint8_t> dirtyMap(size_t(tilesX) * size_t(tilesY), 0);
    const qsizetype srcStride = image.bytesPerLine();
    const qsizetype prevStride = prevProgressiveImage.bytesPerLine();
    const uint8_t *srcBase = image.constBits();
    const uint8_t *prevBase = prevProgressiveImage.constBits();
    const size_t rowBytes = size_t(W) * 4;
    for (int gy = 0; gy < tilesY; ++gy) {
        const int y0 = gy * 64;
        const int y1 = std::min(H, y0 + 64);
        uint8_t *rowDirty = dirtyMap.data() + size_t(gy) * size_t(tilesX);
        for (int y = y0; y < y1; ++y) {
            const uint8_t *sr = srcBase + size_t(y) * size_t(srcStride);
            const uint8_t *pr = prevBase + size_t(y) * size_t(prevStride);
            if (std::memcmp(sr, pr, rowBytes) == 0) {
                continue;
            }
            for (int gx = 0; gx < tilesX; ++gx) {
                if (rowDirty[gx]) {
                    continue;
                }
                const int tx = gx * 64;
                const size_t bytes = size_t(std::min(64, W - tx)) * 4;
                if (std::memcmp(sr + tx * 4, pr + tx * 4, bytes) != 0) {
                    rowDirty[gx] = 1;
                }
            }
        }
    }
    for (int gy = 0; gy < tilesY; ++gy) {
        const int ty = gy * 64;
        const int th = std::min(64, H - ty);
        const uint8_t *rowDirty = dirtyMap.data() + size_t(gy) * size_t(tilesX);
        for (int gx = 0; gx < tilesX; ++gx) {
            if (!rowDirty[gx]) {
                continue;
            }
            const int tx = gx * 64;
            const int tw = std::min(64, W - tx);
            const RECTANGLE_16 r{uint16_t(tx), uint16_t(ty), uint16_t(tx + tw), uint16_t(ty + th)};
            tiles.push_back(r);
            region16_union_rect(&region.region, &region.region, &r);
        }
    }
    return !tiles.empty();
}

int VideoStream::Private::compressProgressive(const QImage &image, const REGION16 *region, BYTE **dstData, UINT32 *dstSize)
{
    const UINT32 srcFmt = DesktopEncoder::isRgbaFormat(image.format()) ? PIXEL_FORMAT_RGBX32 : PIXEL_FORMAT_BGRX32;
    return progressive_compress(progressive.get(),
                                image.constBits(),
                                UINT32(image.sizeInBytes()),
                                srcFmt,
                                UINT32(image.width()),
                                UINT32(image.height()),
                                UINT32(image.bytesPerLine()),
                                region,
                                dstData,
                                dstSize);
}

void VideoStream::Private::updatePreviousImage(const QImage &image, const std::vector<RECTANGLE_16> &tiles)
{
    // Only update dirty 64x64 tiles instead of copying the entire multi-monitor buffer every frame
    for (const auto &r : tiles) {
        const size_t bytes = size_t(r.right - r.left) * 4;
        const int offX = int(r.left) * 4;
        for (int y = r.top; y < r.bottom; ++y) {
            std::memcpy(prevProgressiveImage.scanLine(y) + offX, image.constScanLine(y) + offX, bytes);
        }
    }
}

bool VideoStream::Private::encodeProgressiveFrame(VideoStream &owner, VideoFrame &frame, const VideoFrame &incoming, bool &reset, const QImage &image, double composeMs)
{
    if (reset || frame.size != surface.size || !progressive) {
        if (!owner.performReset(frame)) {
            pendingReset = true;
            return false;
        }
        if (!progressive) {
            progressive.reset(progressive_context_new(TRUE));
            if (!progressive) {
                qCWarning(KRDP) << "Failed to allocate PROGRESSIVE_CONTEXT";
                pendingReset = true;
                return false;
            }
        }
        qCInfo(KRDP) << "Desktop RFX_PROGRESSIVE" << frame.size;
        if (!progressive_context_reset(progressive.get())) {
            qCWarning(KRDP) << "progressive_context_reset failed";
        }
        prevProgressiveImage = QImage();
        reset = false;
    }

    bool havePrev = false;
    std::vector<RECTANGLE_16> dirtyTiles;
    BYTE *dstData = nullptr;
    UINT32 dstSize = 0;
    int rc = 0;
    double diffMs = 0.0;
    double encodeMs = 0.0;
    clk::steady_clock::time_point tEnc0{};
    clk::steady_clock::time_point tEnc1{};

    {
        Region16 region;
        const auto tDiff0 = clk::steady_clock::now();
        havePrev = !prevProgressiveImage.isNull() &&
                   prevProgressiveImage.size() == image.size() &&
                   prevProgressiveImage.format() == image.format();
        if (havePrev && !collectDirtyTiles(image, incoming, region, dirtyTiles)) {
            return false;
        }
        const auto tDiff1 = clk::steady_clock::now();
        diffMs = clk::duration<double, std::milli>(tDiff1 - tDiff0).count();

        tEnc0 = clk::steady_clock::now();
        rc = compressProgressive(image, havePrev ? &region.region : nullptr, &dstData, &dstSize);
    }
    tEnc1 = clk::steady_clock::now();
    encodeMs = clk::duration<double, std::milli>(tEnc1 - tEnc0).count();

    if (rc <= 0 || !dstData || dstSize == 0) {
        if (rc < 0) {
            qCWarning(KRDP) << "progressive_compress failed rc=" << rc;
            pendingReset = true;
        }
        return false;
    }

    if (havePrev) {
        updatePreviousImage(image, dirtyTiles);
    } else {
        prevProgressiveImage = image.copy();
        prevProgressiveImage.detach();
    }

    frame.data = QByteArray(reinterpret_cast<const char *>(dstData), int(dstSize));
    frame.isKeyFrame = true;

    if (statsEnabled) {
        recordStats({qint64(dstSize), incoming.captureCopyMs, composeMs, 0.0, encodeMs, diffMs, qint64(dirtyTiles.size())});
        logStatsIfDue(tEnc1, StatsMode::Progressive, incoming.hasDamage);
    }
    return true;
}

bool VideoStream::Private::encodeSingleH264Frame(VideoFrame &frame, bool &reset, const QImage &image, bool wantRgba, double composeMs, double copyMs)
{
    if (splitActive) {
        splitActive = false;
        splitRects.clear();
        reset = true;
    }

    if (frame.size != encoderSize || wantRgba != encoderRgba || maxFrameRate != encoderFps) {
        if (!reopenSingleEncoder(frame.size, wantRgba)) {
            pendingReset = true;
            return false;
        }
        reset = true;
    }

    auto packet = encoder.encode(image, reset);
    const auto tEnc1 = clk::steady_clock::now();

    if (statsEnabled && packet && !packet->annexB.isEmpty()) {
        recordStats({qint64(packet->annexB.size()), copyMs, composeMs, encoder.lastSwsMs(), encoder.lastEncodeMs()});
        logStatsIfDue(tEnc1, StatsMode::H264Single, false);
    }

    if (!packet || packet->annexB.isEmpty()) {
        pendingReset = true;
        if (!packet) {
            encoderSize = {};
            qCWarning(KRDP) << encoder.error();
        }
        return false;
    }

    frame.data = packet->annexB;
    frame.isKeyFrame = packet->keyFrame;
    return true;
}

void VideoStream::Private::encodeSplitH264Frame(VideoStream &owner, VideoFrame &frame, bool &reset, const QImage &image, bool wantRgba, double composeMs, double copyMs)
{
    const bool needReopen = !splitActive || frame.screens != splitRects ||
                            wantRgba != splitRgba || maxFrameRate != splitFps;
    if (needReopen) {
        if (!reopenSplitEncoders(frame, wantRgba)) {
            pendingReset = true;
            return;
        }
        splitRgba = wantRgba;
        splitFps = maxFrameRate;
        reset = true;
    }

    const QRect r0 = frame.screens[0];
    const QRect r1 = frame.screens[1];
    auto future1 = std::async(std::launch::async, [&] {
        return splitEncoders[1].encode(image, reset, r1);
    });
    auto packet0 = splitEncoders[0].encode(image, reset, r0);
    auto packet1 = future1.get();
    const auto tEnc1 = clk::steady_clock::now();

    if (!packet0 || packet0->annexB.isEmpty() || !packet1 || packet1->annexB.isEmpty()) {
        qCWarning(KRDP) << "Split H264 encoder returned empty packet:"
                        << "p0=" << (packet0 ? packet0->annexB.size() : -1)
                        << "p1=" << (packet1 ? packet1->annexB.size() : -1)
                        << "err0=" << splitEncoders[0].error()
                        << "err1=" << splitEncoders[1].error();
        pendingReset = true;
        splitRects.clear();
        return;
    }

    if (statsEnabled) {
        recordStats({qint64(packet0->annexB.size() + packet1->annexB.size()), copyMs, composeMs,
                     std::max(splitEncoders[0].lastSwsMs(), splitEncoders[1].lastSwsMs()),
                     std::max(splitEncoders[0].lastEncodeMs(), splitEncoders[1].lastEncodeMs())});
        logStatsIfDue(tEnc1, StatsMode::H264Split, false);
    }

    if (reset || frame.size != surface.size || !splitActive) {
        if (!packet0->keyFrame || !packet1->keyFrame || !owner.performReset(frame)) {
            qCWarning(KRDP) << "Split H264 reset deferred:"
                            << "kf0=" << packet0->keyFrame << "kf1=" << packet1->keyFrame
                            << "size=" << frame.size << "surf=" << surface.size << "splitActive=" << splitActive;
            pendingReset = true;
            return;
        }
    }

    session->networkDetection()->startBandwidthMeasure();
    const uint32_t id = queueFrameForAck();

    Avc420Command command0(splitSurfaces[0].id, packet0->annexB, r0.size());
    Avc420Command command1(splitSurfaces[1].id, packet1->annexB, r1.size());
    RDPGFX_SURFACE_COMMAND commands[2] = {command0.command, command1.command};
    if (!sendGfxFrame(id, commands, 2)) {
        dropQueuedFrame(id);
    }
    session->networkDetection()->stopBandwidthMeasure();
}

uint32_t VideoStream::Private::queueFrameForAck()
{
    const uint32_t id = frameId++;
    std::lock_guard lock(pendingFramesMutex);
    pendingFrames.insert(id);
    frameDelay = int(pendingFrames.size());
    lastFrameSent = clk::steady_clock::now();
    return id;
}

void VideoStream::Private::dropQueuedFrame(uint32_t id)
{
    pendingReset = true;
    std::lock_guard lock(pendingFramesMutex);
    pendingFrames.remove(id);
    frameDelay = int(pendingFrames.size());
}

bool VideoStream::Private::sendGfxFrame(uint32_t id, RDPGFX_SURFACE_COMMAND *commands, int count)
{
    RDPGFX_START_FRAME_PDU startFramePdu{};
    RDPGFX_END_FRAME_PDU endFramePdu{};

    const auto now = QDateTime::currentDateTimeUtc().time();
    startFramePdu.timestamp = now.hour() << 22 | now.minute() << 16 | now.second() << 10 | now.msec();
    startFramePdu.frameId = id;
    endFramePdu.frameId = id;

    if (gfxContext->StartFrame(gfxContext.get(), &startFramePdu) != CHANNEL_RC_OK) {
        return false;
    }
    for (int i = 0; i < count; ++i) {
        if (gfxContext->SurfaceCommand(gfxContext.get(), &commands[i]) != CHANNEL_RC_OK) {
            gfxContext->EndFrame(gfxContext.get(), &endFramePdu);
            return false;
        }
    }
    return gfxContext->EndFrame(gfxContext.get(), &endFramePdu) == CHANNEL_RC_OK;
}

void VideoStream::Private::submitFrame(const VideoFrame &frame, bool progressiveFrame)
{
    session->networkDetection()->startBandwidthMeasure();
    const uint32_t id = queueFrameForAck();

    bool ok = false;
    if (progressiveFrame) {
        RDPGFX_SURFACE_COMMAND command{};
        command.surfaceId = surface.id;
        command.format = PIXEL_FORMAT_BGRX32;
        command.left = 0;
        command.top = 0;
        command.right = frame.size.width();
        command.bottom = frame.size.height();
        command.codecId = RDPGFX_CODECID_CAPROGRESSIVE;
        command.length = UINT32(frame.data.length());
        command.data = reinterpret_cast<BYTE *>(const_cast<char *>(frame.data.constData()));
        command.extra = nullptr;
        ok = sendGfxFrame(id, &command, 1);
    } else {
        Avc420Command avc(surface.id, frame.data, frame.size);
        ok = sendGfxFrame(id, &avc.command, 1);
    }

    if (!ok) {
        dropQueuedFrame(id);
    }
    session->networkDetection()->stopBandwidthMeasure();
}

void VideoStream::Private::recordStats(const FrameStats &frameStats)
{
    statsFrames++;
    statsBytes += frameStats.bytes;
    statsCopyMs += frameStats.copyMs;
    statsComposeMs += frameStats.composeMs;
    statsSwsMs += frameStats.swsMs;
    statsEncodeMs += frameStats.encodeMs;
    statsDiffMs += frameStats.diffMs;
    statsTiles += frameStats.tiles;
}

void VideoStream::Private::logStatsIfDue(clk::steady_clock::time_point now, StatsMode mode, bool hasDamage)
{
    const double sec = clk::duration<double>(now - statsStart).count();
    if (sec < 2.0) {
        return;
    }

    const int rawFrames = statsRawFrames.exchange(0, std::memory_order_relaxed);
    const auto rtt = clk::duration_cast<clk::milliseconds>(session->networkDetection()->averageRTT()).count();

    if (mode == StatsMode::Progressive) {
        qCInfo(KRDP) << "KRDP_STATS_RFX fps=" << (statsFrames / sec)
                     << "raw_fps=" << (rawFrames / sec)
                     << "copy_ms=" << (statsCopyMs / statsFrames)
                     << "compose_avg_ms=" << (statsComposeMs / statsFrames)
                     << "diff_ms=" << (statsDiffMs / statsFrames)
                     << "encode_avg_ms=" << (statsEncodeMs / statsFrames)
                     << "avg_tiles=" << (double(statsTiles) / statsFrames)
                     << "has_dmg=" << hasDamage
                     << "mbps=" << (statsBytes * 8.0 / (sec * 1e6))
                     << "pending=" << frameDelay.load()
                     << "rtt_ms=" << rtt;
    } else {
        qCInfo(KRDP) << "KRDP_STATS fps=" << (statsFrames / sec)
                     << "raw_fps=" << (rawFrames / sec)
                     << "copy_ms=" << (statsCopyMs / statsFrames)
                     << "compose_avg_ms=" << (statsComposeMs / statsFrames)
                     << "sws_ms=" << (statsSwsMs / statsFrames)
                     << "encode_avg_ms=" << (statsEncodeMs / statsFrames)
                     << "mbps=" << (statsBytes * 8.0 / (sec * 1e6))
                     << "pending=" << frameDelay.load()
                     << "rtt_ms=" << rtt
                     << "req_fps=" << requestedFrameRate.load()
                     << "fps_cap=" << maxFrameRate
                     << "split=" << (mode == StatsMode::H264Split ? 1 : 0);
    }

    statsStart = now;
    statsFrames = 0;
    statsBytes = 0;
    statsCopyMs = 0.0;
    statsComposeMs = 0.0;
    statsDiffMs = 0.0;
    statsSwsMs = 0.0;
    statsEncodeMs = 0.0;
    statsTiles = 0;
}

VideoStream::VideoStream(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
    d->maxFrameRate = detectTargetFrameRate();
    d->pacing.setMaxRate(d->maxFrameRate);
    d->requestedFrameRate = d->maxFrameRate;
}

VideoStream::~VideoStream()
{
    close();
}

bool VideoStream::initialize()
{
    if (d->gfxContext) {
        return true;
    }

    auto peerContext = reinterpret_cast<PeerContext *>(d->session->rdpPeerContext());

    d->gfxContext = Private::RdpGfxContextPtr{rdpgfx_server_context_new(peerContext->virtualChannelManager), rdpgfx_server_context_free};
    if (!d->gfxContext) {
        qCWarning(KRDP) << "Failed creating RDPGFX context";
        return false;
    }

    d->gfxContext->ChannelIdAssigned = gfxChannelIdAssigned;
    d->gfxContext->CapsAdvertise = gfxCapsAdvertise;
    d->gfxContext->FrameAcknowledge = gfxFrameAcknowledge;
    d->gfxContext->QoeFrameAcknowledge = gfxQoEFrameAcknowledge;

    d->gfxContext->custom = this;
    d->gfxContext->rdpcontext = d->session->rdpPeerContext();

    if (!d->gfxContext->Open(d->gfxContext.get())) {
        qCWarning(KRDP) << "Could not open GFX context";
        d->gfxContext.reset();
        return false;
    }

    connect(d->session->networkDetection(), &NetworkDetection::rttChanged, this, &VideoStream::updateRequestedFrameRate);

    d->frameSubmissionThread = std::jthread([this](std::stop_token token) {
        while (!token.stop_requested()) {
            VideoFrame nextFrame;
            {
                std::unique_lock lock(d->frameQueueMutex);
                if (!d->frameReady.wait_for(lock, token, std::chrono::milliseconds(2500), [this] {
                        return d->capsConfirmed && !d->frameQueue.isEmpty();
                    })) {
                    if (token.stop_requested()) {
                        break;
                    }
                    if (d->enabled && d->capsConfirmed && d->session->state() == RdpConnection::State::Streaming) {
                        qCInfo(KRDP) << "KRDP_FRAME_STARVATION raw_pending=" << d->statsRawFrames.load()
                                     << "queue=" << d->frameQueue.size()
                                     << "hasLastRaw=" << !d->lastRawFrame.raw.isNull()
                                     << "pending=" << d->frameDelay.load()
                                     << "pendingReset=" << d->pendingReset.load();
                        lock.unlock();
                        QMetaObject::invokeMethod(this, [this]() { Q_EMIT frameStarvation(); }, Qt::QueuedConnection);
                    }
                    continue;
                }
                // Non-stalling backpressure: keep pipeline full over 80ms mobile RTT without 450ms freezes.
                // When Android sets SUSPEND_FRAME_ACKNOWLEDGEMENT, never block waiting for suppressed ACKs.
                const int maxPending = d->maxPendingFrames();
                if (!d->ackSuspended.load() && d->frameDelay.load() >= maxPending) {
                    d->frameReady.wait_for(lock, token, std::chrono::milliseconds(80), [this, maxPending] {
                        return d->ackSuspended.load() || d->frameDelay.load() < maxPending;
                    });
                    if (token.stop_requested()) {
                        break;
                    }
                    if (!d->ackSuspended.load() && d->frameDelay.load() >= maxPending) {
                        std::lock_guard plock(d->pendingFramesMutex);
                        d->pendingFrames.clear();
                        d->frameDelay = 0;
                    }
                }
                if (d->frameQueue.isEmpty()) {
                    continue;
                }
                // Preserve encoded H.264 P-frame ordering (FIFO); coalesce only raw unencoded snapshots.
                if (d->frameQueue.front().raw.isNull()) {
                    nextFrame = d->frameQueue.takeFirst();
                } else {
                    nextFrame = d->frameQueue.takeLast();
                    d->frameQueue.clear();
                }
            }
            if (nextFrame.size.isEmpty()) {
                continue;
            }
            // Light pacing only when ACKs are suspended or queue is busy; zero artificial sleep when clear.
            if (d->useProgressive && d->lastFrameSent.time_since_epoch().count() != 0) {
                const int minIntervalMs = d->ackSuspended.load() ? 16 : 0;
                if (minIntervalMs > 0) {
                    const auto elapsed = clk::duration_cast<clk::milliseconds>(clk::steady_clock::now() - d->lastFrameSent).count();
                    if (elapsed < minIntervalMs) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(minIntervalMs - elapsed));
                        if (token.stop_requested()) {
                            break;
                        }
                    }
                }
            }
            sendFrame(nextFrame);
            if (!nextFrame.raw.isNull()) {
                const auto nowSnap = clk::steady_clock::now();
                bool needSnap = (d->lastRawSnapshotAt.time_since_epoch().count() == 0)
                             || (clk::duration_cast<clk::milliseconds>(nowSnap - d->lastRawSnapshotAt).count() >= 250);
                if (!needSnap) {
                    std::lock_guard lock(d->frameQueueMutex);
                    needSnap = d->lastRawFrame.raw.isNull() || d->lastRawFrame.raw.size() != nextFrame.raw.size();
                }
                if (needSnap) {
                    VideoFrame snap = nextFrame;
                    snap.raw = nextFrame.raw.copy(); // detach from PipeWire pw_buffer before returning lease
                    snap.rawOwner.reset();
                    d->lastRawSnapshotAt = nowSnap;
                    std::lock_guard lock(d->frameQueueMutex);
                    d->lastRawFrame = std::move(snap);
                }
            }
        }
    });

    qCDebug(KRDP) << "Video stream initialized";

    return true;
}

void VideoStream::close()
{
    if (!d->gfxContext) {
        return;
    }

    // Stop the frame submission thread first to prevent
    // use-after-free on gfxContext during close.
    if (d->frameSubmissionThread.joinable()) {
        d->frameSubmissionThread.request_stop();
        d->frameSubmissionThread.join();
    }

    {
        std::lock_guard lock(d->pendingFramesMutex);
        d->pendingFrames.clear();
    }
    {
        std::lock_guard lock(d->frameQueueMutex);
        d->frameQueue.clear();
        d->lastRawFrame = {};
    }

    d->gfxContext->Close(d->gfxContext.get());
    d->gfxContext.reset();

    Q_EMIT closed();
}

void VideoStream::queueFrame(const KRdp::VideoFrame &frame)
{
    if (d->session->state() != RdpConnection::State::Streaming || !d->enabled) {
        return;
    }

    if (d->statsEnabled && !frame.raw.isNull()) {
        d->statsRawFrames.fetch_add(1, std::memory_order_relaxed);
    }
    std::lock_guard lock(d->frameQueueMutex);
    // Discard only unencoded snapshots. Encoded P-frames depend on prior frames.
    if (!frame.raw.isNull()) {
        d->frameQueue.clear();
    }
    d->frameQueue.append(frame);
    d->frameReady.notify_one();
}

RdpConnection *VideoStream::connection() const
{
    return d->session;
}

void VideoStream::reset()
{
    d->pendingReset = true;
    std::lock_guard lock(d->frameQueueMutex);
    d->frameQueue.clear();
}

bool VideoStream::enabled() const
{
    return d->enabled;
}

void VideoStream::requestRefresh()
{
    d->pendingReset = true;
    {
        std::lock_guard qlock(d->frameQueueMutex);
        {
            std::lock_guard plock(d->pendingFramesMutex);
            d->pendingFrames.clear();
            d->frameDelay = 0;
            d->ackSuspended = false;
        }
        if (d->frameQueue.isEmpty() && !d->lastRawFrame.raw.isNull()) {
            d->frameQueue.append(d->lastRawFrame);
        }
        d->frameReady.notify_one();
    }
}

void VideoStream::setEnabled(bool enabled)
{
    if (d->enabled == enabled) {
        return;
    }

    d->enabled = enabled;
    if (enabled) {
        requestRefresh();
    }
    Q_EMIT enabledChanged();
}

uint32_t VideoStream::requestedFrameRate() const
{
    return d->requestedFrameRate;
}

bool VideoStream::onChannelIdAssigned(uint32_t channelId)
{
    Q_UNUSED(channelId);
    return true;
}

uint32_t VideoStream::onCapsAdvertise(const RDPGFX_CAPS_ADVERTISE_PDU *capsAdvertise)
{
    std::lock_guard graphics(d->graphicsMutex);
    // Windows clients (mstsc) send CapsAdvertise twice: once during
    // initial setup and again after confirming. If we already confirmed
    // caps, this is a GFX channel reset — clear surface state so
    // surfaces get re-created on the next frame.
    if (d->capsConfirmed) {
        qCDebug(KRDP) << "GFX channel reset (re-advertisement), resetting surface state";
        d->capsConfirmed = false;
        d->pendingReset = true;
        d->surface = Surface{};
        d->splitActive = false;
        d->splitRects.clear();
        d->splitSurfaces = {};
        d->encoderSize = {};
        d->prevProgressiveImage = {};
        d->ackSuspended = false;
        std::lock_guard qlock(d->frameQueueMutex);
        {
            std::lock_guard plock(d->pendingFramesMutex);
            d->pendingFrames.clear();
            d->frameDelay = 0;
        }
        d->frameQueue.clear();
    }

    const auto *capsSets = capsAdvertise ? capsAdvertise->capsSets : nullptr;
    const uint32_t count = (capsAdvertise && capsSets) ? capsAdvertise->capsSetCount : 0;

    std::vector<RdpCapsInformation> capsInformation;
    capsInformation.reserve(count);

    qCDebug(KRDP) << "Received caps:";
    for (uint32_t i = 0; i < count; ++i) {
        const RdpCapsInformation caps = capsFromSet(capsSets[i]);

        qCInfo(KRDP) << "  cap" << capVersionToString(caps.version)
                     << "ver=" << Qt::hex << caps.version
                     << "flags=" << caps.capSet.flags << Qt::dec
                     << "AVC:" << caps.avcSupported << "YUV420:" << caps.yuv420Supported;

        capsInformation.push_back(caps);
    }

    if (capsInformation.empty()) {
        qCWarning(KRDP) << "Client advertised no RDPGFX capability sets!";
        d->session->close(RdpConnection::CloseReason::VideoInitFailed);
        return CHANNEL_RC_INITIALIZATION_ERROR;
    }

    bool useProgressive = false;
    RdpCapsInformation selected = selectCapsInformation(capsInformation, useProgressive);
    d->useProgressive = useProgressive;

    qCInfo(KRDP) << "Selected caps:" << capVersionToString(selected.version)
                 << "ver=" << Qt::hex << selected.version << Qt::dec
                 << "mode=" << (useProgressive ? "RFX_PROGRESSIVE" : "H264_AVC420");

    RDPGFX_CAPS_CONFIRM_PDU capsConfirmPdu;
    capsConfirmPdu.capsSet = &selected.capSet;
    if (d->gfxContext->CapsConfirm(d->gfxContext.get(), &capsConfirmPdu) != CHANNEL_RC_OK) {
        return CHANNEL_RC_INITIALIZATION_ERROR;
    }

    {
        std::lock_guard lock(d->frameQueueMutex);
        d->capsConfirmed = true;
        if (d->frameQueue.isEmpty() && !d->lastRawFrame.raw.isNull()) {
            d->frameQueue.append(d->lastRawFrame);
        }
    }
    d->frameReady.notify_one();

    return CHANNEL_RC_OK;
}

uint32_t VideoStream::onFrameAcknowledge(const RDPGFX_FRAME_ACKNOWLEDGE_PDU *frameAcknowledge)
{
    const uint32_t id = frameAcknowledge->frameId;

    {
        std::lock_guard qlock(d->frameQueueMutex);
        {
            std::lock_guard plock(d->pendingFramesMutex);
            // Cumulative cleanup: Android clients batch ACKs under SUSPEND_FRAME_ACKNOWLEDGEMENT,
            // so acknowledging frame N implies all earlier frames (<= N) are no longer pending.
            for (auto it = d->pendingFrames.begin(); it != d->pendingFrames.end();) {
                if (int32_t(id - *it) >= 0) {
                    it = d->pendingFrames.erase(it);
                } else {
                    ++it;
                }
            }
            const bool suspended = (frameAcknowledge->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT);
            d->ackSuspended = suspended;
            if (suspended) {
                d->pendingFrames.clear();
            }
            d->frameDelay = int(d->pendingFrames.size());
        }
        d->frameReady.notify_one();
    }

    return CHANNEL_RC_OK;
}

static uint32_t buildMonitorDefs(const VideoFrame &frame, uint32_t requested, MONITOR_DEF *monitors)
{
    if (!frame.wireMonitors.isEmpty() && frame.wireMonitors.size() <= 2 &&
        (frame.wireMonitors.size() == 1 || requested == uint32_t(frame.wireMonitors.size()))) {
        const int primaryIdx = (frame.primaryScreen >= 0 && frame.primaryScreen < frame.wireMonitors.size()) ? frame.primaryScreen : 0;
        for (int i = 0; i < frame.wireMonitors.size(); ++i) {
            const auto &r = frame.wireMonitors[i];
            monitors[i].left = r.x();
            monitors[i].right = r.x() + r.width() - 1;
            monitors[i].top = r.y();
            monitors[i].bottom = r.y() + r.height() - 1;
            monitors[i].flags = (i == primaryIdx) ? MONITOR_PRIMARY : 0;
        }
        return uint32_t(frame.wireMonitors.size());
    }

    Layout layout;
    for (const auto &rect : frame.screens) {
        layout.add({rect.x(), rect.y(), rect.width(), rect.height()});
    }
    const bool dual = layout.dual(frame.size.width(), frame.size.height(), requested);
    const uint32_t count = dual ? 2 : 1;
    for (uint32_t i = 0; i < count; ++i) {
        const auto box = dual ? layout.relative(int(i)) : ScreenBox{0, 0, frame.size.width(), frame.size.height()};
        monitors[i].left = box.x;
        monitors[i].right = box.x + box.w - 1;
        monitors[i].top = box.y;
        monitors[i].bottom = box.y + box.h - 1;
        monitors[i].flags = i == 0 ? MONITOR_PRIMARY : 0;
    }
    return count;
}

bool VideoStream::performReset(const VideoFrame &frame)
{
    const QSize size = frame.size;
    RDPGFX_RESET_GRAPHICS_PDU resetGraphicsPdu{};
    resetGraphicsPdu.width = size.width();
    resetGraphicsPdu.height = size.height();
    const auto *settings = d->session->rdpPeer()->context->settings;
    const auto requested = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);

    MONITOR_DEF monitors[2]{};
    resetGraphicsPdu.monitorCount = buildMonitorDefs(frame, requested, monitors);
    qCInfo(KRDP) << "Client monitors" << requested << "GFX monitors" << resetGraphicsPdu.monitorCount << size;
    resetGraphicsPdu.monitorDefArray = monitors;
    if (d->gfxContext->ResetGraphics(d->gfxContext.get(), &resetGraphicsPdu) != CHANNEL_RC_OK) {
        return false;
    }

    // ResetGraphics invalidates all prior client surfaces immediately.
    d->splitActive = false;
    d->splitRects.clear();
    d->splitSurfaces = {};
    d->surface = Surface{};

    if (canSplitDualH264(frame, d->useProgressive)) {
        for (int i = 0; i < 2; ++i) {
            const QRect r = frame.screens[i];
            uint16_t surfaceId = 0;
            if (!d->createSurface(surfaceId, r.size()) || !d->mapSurfaceToOutput(surfaceId, r.topLeft())) {
                return false;
            }
            d->splitSurfaces[i] = Surface{.id = surfaceId, .size = r.size()};
        }
        d->surface = Surface{.id = d->splitSurfaces[0].id, .size = size};
        d->splitRects = frame.screens;
        d->splitActive = true;
        qCInfo(KRDP) << "Dual-surface GFX mapped:" << frame.screens[0] << frame.screens[1];
        return true;
    }

    d->splitActive = false;
    d->splitRects.clear();
    uint16_t surfaceId = 0;
    if (!d->createSurface(surfaceId, size)) {
        return false;
    }
    d->surface = Surface{.id = surfaceId, .size = size};
    return d->mapSurfaceToOutput(surfaceId, QPoint(0, 0));
}

QPointF VideoStream::mapInput(QPointF point) const
{
    std::lock_guard lock(d->mapMutex);
    const auto &m = d->mapping;
    return m.target.isEmpty() ? point : m.input(point) - QPointF(m.desktop.topLeft());
}

void VideoStream::sendFrame(const VideoFrame &incoming)
{
    std::lock_guard graphics(d->graphicsMutex);
    if (!d->gfxContext || !d->capsConfirmed) {
        return;
    }

    VideoFrame frame = incoming;
    int envRate = 0;
    if (!hasTargetFrameRateEnv(envRate) && frame.refreshRate >= 30 && frame.refreshRate <= 240 && frame.refreshRate != d->maxFrameRate) {
        qCInfo(KRDP) << "Adaptive target FPS updated from captured outputs:" << d->maxFrameRate << "->" << frame.refreshRate;
        d->maxFrameRate = frame.refreshRate;
        {
            std::lock_guard plock(d->pacingMutex);
            d->pacing.setMaxRate(d->maxFrameRate);
        }
        d->requestedFrameRate = d->maxFrameRate;
    }
    bool reset = d->pendingReset.exchange(false);
    bool isProgressiveFrame = false;

    if (!frame.raw.isNull()) {
        double composeMs = 0.0;
        const QImage *image = d->composeFrame(frame, composeMs);
        if (!image) {
            return;
        }

        if (d->useProgressive) {
            if (!d->encodeProgressiveFrame(*this, frame, incoming, reset, *image, composeMs)) {
                return;
            }
            isProgressiveFrame = true;
        } else {
            const bool wantRgba = DesktopEncoder::isRgbaFormat(image->format());
            if (canSplitDualH264(frame, d->useProgressive)) {
                d->encodeSplitH264Frame(*this, frame, reset, *image, wantRgba, composeMs, incoming.captureCopyMs);
                return;
            }
            if (!d->encodeSingleH264Frame(frame, reset, *image, wantRgba, composeMs, incoming.captureCopyMs)) {
                return;
            }
        }
    }

    if (frame.data.isEmpty()) {
        d->pendingReset = true;
        return;
    }

    if (!isProgressiveFrame && (reset || frame.size != d->surface.size || d->splitActive)) {
        if (!frame.isKeyFrame || !performReset(frame)) {
            d->pendingReset = true;
            return;
        }
    }

    d->submitFrame(frame, isProgressiveFrame);
}

void VideoStream::updateRequestedFrameRate()
{
    const auto rtt = clk::duration_cast<clk::milliseconds>(d->session->networkDetection()->averageRTT());
    int queued;
    {
        std::lock_guard lock(d->frameQueueMutex);
        queued = int(d->frameQueue.size());
    }
    int frameRate;
    {
        std::lock_guard plock(d->pacingMutex);
        frameRate = d->pacing.sample(FramePacing::Clock::now(), rtt, d->frameDelay.load(), queued);
    }
    if (frameRate != d->requestedFrameRate) {
        d->requestedFrameRate = frameRate;
        Q_EMIT requestedFrameRateChanged();
    }
}
}

#include "moc_VideoStream.cpp"
