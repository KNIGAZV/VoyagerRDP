// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// This file is roughly based on grd-session-rdp.c from gnome-remote-desktop,
// which is:
//
// SPDX-FileCopyrightText: 2020-2023 Pascal Nowack
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "RdpConnection.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>

#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QHostAddress>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QThread>

#include <freerdp/channels/wtsvc.h>
#include <freerdp/error.h>
#include <freerdp/freerdp.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpei.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/server/cliprdr.h>

#include <freerdp/channels/drdynvc.h>

#include "AudioStream.h"
#include "Clipboard.h"
#include "Cursor.h"
#include "InputHandler.h"
#include "NetworkDetection.h"
#include "PeerContext_p.h"
#include "Server.h"
#include "VideoStream.h"

#include <KUser>

#include "krdp_logging.h"

namespace KRdp
{

#include <security/pam_appl.h>

typedef struct {
    QByteArray user;
    QByteArray password;
} RDPConnectionAuthData;

typedef struct {
    pam_handle_t *handle;
    struct pam_conv pamc;
    RDPConnectionAuthData appdata;
} RdpConnectionPamHandle;

static int pam_conv(int num_msg, const struct pam_message **msg, struct pam_response **resp, void *appdata_ptr)
{
    int pam_status = PAM_CONV_ERR;
    RDPConnectionAuthData *appdata = NULL;
    struct pam_response *response = NULL;
    if (!msg || !resp || num_msg < 0) {
        return PAM_CONV_ERR;
    }
    WINPR_ASSERT(num_msg >= 0);
    appdata = (RDPConnectionAuthData *)appdata_ptr;
    if (!appdata) {
        return PAM_CONV_ERR;
    }

    if (!(response = (struct pam_response *)calloc((size_t)num_msg, sizeof(struct pam_response))))
        return PAM_BUF_ERR;

    for (int index = 0; index < num_msg; index++) {
        switch (msg[index]->msg_style) {
        case PAM_PROMPT_ECHO_ON:
            response[index].resp = _strdup(appdata->user.constData());

            if (!response[index].resp)
                goto out_fail;

            response[index].resp_retcode = PAM_SUCCESS;
            break;

        case PAM_PROMPT_ECHO_OFF:
            response[index].resp = _strdup(appdata->password.constData());

            if (!response[index].resp)
                goto out_fail;

            response[index].resp_retcode = PAM_SUCCESS;
            break;

        default:
            pam_status = PAM_CONV_ERR;
            goto out_fail;
        }
    }

    *resp = response;
    return PAM_SUCCESS;
out_fail:

    for (int index = 0; index < num_msg; ++index) {
        if (response[index].resp) {
            memset(response[index].resp, 0, strlen(response[index].resp));
            free(response[index].resp);
        }
    }

    memset(response, 0, sizeof(struct pam_response) * (size_t)num_msg);
    free(response);
    *resp = NULL;
    return pam_status;
}

static bool envFlagEnabled(const char *name)
{
    const QByteArray raw = qgetenv(name).trimmed().toLower();
    return raw == "1" || raw == "true" || raw == "yes" || raw == "on";
}

static bool ensureScreenLockedForTlsLogin(RdpConnection *conn)
{
    bool locked = false;
    QMetaObject::invokeMethod(
        conn,
        [&locked]() {
            QDBusInterface ss(QStringLiteral("org.freedesktop.ScreenSaver"),
                              QStringLiteral("/ScreenSaver"),
                              QStringLiteral("org.freedesktop.ScreenSaver"),
                              QDBusConnection::sessionBus());
            if (!ss.isValid()) {
                qCWarning(KRDP) << "TLS lockscreen auth: org.freedesktop.ScreenSaver interface unavailable";
                return;
            }
            QDBusReply<bool> active = ss.call(QStringLiteral("GetActive"));
            if (active.isValid() && active.value()) {
                locked = true;
                return;
            }
            ss.call(QStringLiteral("Lock"));
            for (int i = 0; i < 20; ++i) {
                QThread::msleep(100);
                active = ss.call(QStringLiteral("GetActive"));
                if (active.isValid() && active.value()) {
                    locked = true;
                    return;
                }
            }
        },
        Qt::BlockingQueuedConnection);
    return locked;
}

static int pamAuthenticate(const QString &user, const QString &password)
{
    int pam_status = 0;
    RdpConnectionPamHandle info = {0};

    info.appdata.user = user.toLatin1();
    info.appdata.password = password.toLatin1();
    info.pamc.conv = &pam_conv;
    info.pamc.appdata_ptr = &info.appdata;

    pam_status = pam_start("login", 0, &info.pamc, &info.handle);

    if (pam_status != PAM_SUCCESS) {
        qWarning() << "pam_start failure:" << pam_strerror(info.handle, pam_status);
        return -1;
    }

    pam_status = pam_authenticate(info.handle, 0);

    if (pam_status != PAM_SUCCESS) {
        qWarning() << "pam_authenticate failure:" << pam_strerror(info.handle, pam_status);
        pam_end(info.handle, pam_status);
        return -1;
    }

    pam_status = pam_acct_mgmt(info.handle, 0);

    if (pam_status != PAM_SUCCESS) {
        qWarning() << "pam_acct_mgmt failure:" << pam_strerror(info.handle, pam_status);
        pam_end(info.handle, pam_status);
        return -1;
    }

    pam_end(info.handle, PAM_SUCCESS);
    return 1;
}

/**
 * FreeRDP callback for the capabilities event.
 */
BOOL peerCapabilities(freerdp_peer *peer)
{
    auto context = reinterpret_cast<PeerContext *>(peer->context);
    if (context->connection->onCapabilities()) {
        return TRUE;
    }

    return FALSE;
}

/**
 * FreeRDP callback for the post connect event.
 */
BOOL peerPostConnect(freerdp_peer *peer)
{
    auto context = reinterpret_cast<PeerContext *>(peer->context);
    if (context->connection->onPostConnect()) {
        return TRUE;
    }

    return FALSE;
}

/**
 * FreeRDP callback for the activate event.
 */
BOOL peerActivate(freerdp_peer *peer)
{
    auto context = reinterpret_cast<PeerContext *>(peer->context);
    if (context->connection->onActivate()) {
        return TRUE;
    }

    return FALSE;
}

BOOL suppressOutput(rdpContext *context, uint8_t allow, const RECTANGLE_16 *)
{
    auto peerContext = reinterpret_cast<PeerContext *>(context);
    if (peerContext->connection->onSuppressOutput(allow)) {
        return TRUE;
    }

    return FALSE;
}

BOOL refreshRect(rdpContext *context, uint8_t count, const RECTANGLE_16 *areas)
{
    auto peerContext = reinterpret_cast<PeerContext *>(context);
    if (peerContext->connection->onRefreshRect(count, areas)) {
        return TRUE;
    }

    return FALSE;
}

void handleDispMonitorLayout(RdpConnection *conn, const QSize &size, uint32_t desktopScale, uint32_t deviceScale)
{
    if (!conn) return;
    QMetaObject::invokeMethod(conn, [conn, size, desktopScale, deviceScale]() {
        Q_EMIT conn->displayLayoutChanged(size, desktopScale, deviceScale);
    }, Qt::QueuedConnection);
}

BOOL dispChannelIdAssigned(DispServerContext *context, UINT32 channelId)
{
    qCDebug(KRDP) << "DISP channel assigned id=" << channelId;
    if (context && context->DisplayControlCaps) {
        const UINT rc = context->DisplayControlCaps(context);
        if (rc != CHANNEL_RC_OK) {
            qCWarning(KRDP) << "DISP DisplayControlCaps failed rc=" << rc;
        }
    }
    return TRUE;
}

UINT dispMonitorLayout(DispServerContext *context, const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU *pdu)
{
    if (!context || !pdu || !pdu->Monitors || pdu->NumMonitors == 0) {
        return CHANNEL_RC_OK;
    }
    auto *conn = static_cast<RdpConnection *>(context->custom);
    qCInfo(KRDP) << "DISP monitor layout PDU: numMonitors=" << pdu->NumMonitors
                 << "m0=" << pdu->Monitors[0].Width << "x" << pdu->Monitors[0].Height
                 << "desktopScale=" << pdu->Monitors[0].DesktopScaleFactor
                 << "deviceScale=" << pdu->Monitors[0].DeviceScaleFactor
                 << "orient=" << pdu->Monitors[0].Orientation;
    if (pdu->NumMonitors == 1) {
        const auto &m = pdu->Monitors[0];
        if (m.Width >= DISPLAY_CONTROL_MIN_MONITOR_WIDTH && m.Height >= DISPLAY_CONTROL_MIN_MONITOR_HEIGHT &&
            m.Width <= DISPLAY_CONTROL_MAX_MONITOR_WIDTH && m.Height <= DISPLAY_CONTROL_MAX_MONITOR_HEIGHT) {
            handleDispMonitorLayout(conn, QSize(int(m.Width), int(m.Height)), m.DesktopScaleFactor, m.DeviceScaleFactor);
        }
    }
    return CHANNEL_RC_OK;
}

void handleRdpeiTouch(RdpConnection *conn, uint32_t contactId, int action, const QPointF &pos)
{
    if (!conn) return;
    QMetaObject::invokeMethod(conn, [conn, contactId, action, pos]() {
        Q_EMIT conn->touchEvent(contactId, action, pos);
    }, Qt::QueuedConnection);
}

BOOL rdpeiChannelIdAssigned(RdpeiServerContext *context, UINT32 channelId)
{
    qCInfo(KRDP) << "RDPEI touch channel assigned id=" << channelId;
    if (context) {
        const UINT rc = rdpei_server_send_sc_ready(context, RDPINPUT_PROTOCOL_V101, 0);
        if (rc != CHANNEL_RC_OK) {
            qCWarning(KRDP) << "rdpei_server_send_sc_ready failed rc=" << rc;
        }
    }
    return TRUE;
}

UINT rdpeiClientReady(RdpeiServerContext *context)
{
    if (context) {
        qCInfo(KRDP) << "RDPEI client ready version=" << Qt::hex << context->clientVersion << Qt::dec
                     << "maxTouchPoints=" << context->maxTouchPoints;
    }
    return CHANNEL_RC_OK;
}

UINT rdpeiTouchEvent(RdpeiServerContext *context, const RDPINPUT_TOUCH_EVENT *ev)
{
    if (!context || !ev || !ev->frames) return CHANNEL_RC_OK;
    auto *conn = static_cast<RdpConnection *>(context->user_data);
    if (!conn) return CHANNEL_RC_OK;
    for (UINT16 f = 0; f < ev->frameCount; ++f) {
        const auto &frame = ev->frames[f];
        bool any = false;
        for (UINT16 c = 0; c < frame.contactCount; ++c) {
            const auto &cd = frame.contacts[c];
            const QPointF mapped = conn->videoStream()->mapInput(QPointF(cd.x, cd.y));
            int action = -1;
            if (cd.contactFlags & RDPINPUT_CONTACT_FLAG_CANCELED) {
                action = 3;
            } else if (cd.contactFlags & RDPINPUT_CONTACT_FLAG_DOWN) {
                action = 0;
            } else if (cd.contactFlags & RDPINPUT_CONTACT_FLAG_UP) {
                action = 2;
            } else if (cd.contactFlags & RDPINPUT_CONTACT_FLAG_UPDATE) {
                action = 1;
            }
            if (action >= 0) {
                handleRdpeiTouch(conn, cd.contactId, action, mapped);
                any = true;
            }
        }
        if (any) {
            handleRdpeiTouch(conn, 0, 4, QPointF{});
        }
    }
    return CHANNEL_RC_OK;
}

class KRDP_NO_EXPORT RdpConnection::Private
{
public:
    Server *server = nullptr;

    State state = State::Initial;

    qintptr socketHandle = -1;

    std::unique_ptr<InputHandler> inputHandler;
    std::unique_ptr<VideoStream> videoStream;
    std::unique_ptr<Cursor> cursor;
    std::unique_ptr<NetworkDetection> networkDetection;
    std::unique_ptr<AudioStream> audioStream;
    std::unique_ptr<Clipboard> clipboard;

    freerdp_peer *peer = nullptr;
    DispServerContext *dispContext = nullptr;
    RdpeiServerContext *rdpeiContext = nullptr;

    std::atomic<bool> forceClose{false};
    std::jthread thread;
};

RdpConnection::RdpConnection(Server *server, qintptr socketHandle)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->server = server;
    d->socketHandle = socketHandle;

    d->inputHandler = std::make_unique<InputHandler>(this);
    d->videoStream = std::make_unique<VideoStream>(this);
    connect(d->videoStream.get(), &VideoStream::closed, this, [this]() {
        if (d->state == State::Running || d->state == State::Streaming) {
            qCDebug(KRDP) << "Video stream closed, closing session";
            d->peer->Close(d->peer);
        }
    });
    d->cursor = std::make_unique<Cursor>(this);
    d->networkDetection = std::make_unique<NetworkDetection>(this);
    d->audioStream = std::make_unique<AudioStream>(this);
    d->clipboard = std::make_unique<Clipboard>(this);

    QMetaObject::invokeMethod(this, &RdpConnection::initialize, Qt::QueuedConnection);
}

RdpConnection::~RdpConnection()
{
    // Close the peer first to unblock WaitForMultipleObjects in the
    // run thread. Without this, thread.join() can deadlock when the
    // session is not in the Streaming state but the thread is still
    // blocked waiting for socket events.
    d->forceClose.store(true);
    if (d->socketHandle >= 0) {
        ::shutdown(int(d->socketHandle), SHUT_RDWR);
    }
    if (d->peer && d->peer->context) {
        d->peer->Close(d->peer);
    }

    if (d->thread.joinable()) {
        d->thread.request_stop();
        d->thread.join();
    }

    if (d->dispContext) {
        d->dispContext->Close(d->dispContext);
        disp_server_context_free(d->dispContext);
        d->dispContext = nullptr;
    }
    if (d->rdpeiContext) {
        rdpei_server_context_free(d->rdpeiContext);
        d->rdpeiContext = nullptr;
    }
    if (d->audioStream) {
        d->audioStream->close();
    }
    if (d->peer) {
        freerdp_peer_free(d->peer);
        d->peer = nullptr;
    }
    if (d->socketHandle >= 0) {
        qCInfo(KRDP) << "Closing RdpConnection socket fd=" << d->socketHandle;
        ::shutdown(int(d->socketHandle), SHUT_RDWR);
        ::close(int(d->socketHandle));
        d->socketHandle = -1;
    }
}

RdpConnection::State RdpConnection::state() const
{
    return d->state;
}

void RdpConnection::setState(KRdp::RdpConnection::State newState)
{
    if (newState == d->state) {
        return;
    }

    d->state = newState;
    Q_EMIT stateChanged(newState);
}

void RdpConnection::close(RdpConnection::CloseReason reason)
{
    const bool hasRdpContext = d->peer && d->peer->context && d->peer->context->rdp;

    switch (reason) {
    case CloseReason::VideoInitFailed:
        if (hasRdpContext) {
            freerdp_set_error_info(d->peer->context->rdp, ERRINFO_GRAPHICS_SUBSYSTEM_FAILED);
        }
        break;
    case CloseReason::LocalTakeover:
        if (hasRdpContext) {
            freerdp_set_error_info(d->peer->context->rdp, ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION);
        }
        d->forceClose.store(true);
        break;
    case CloseReason::ReplacedByNewConnection:
        if (hasRdpContext) {
            freerdp_set_error_info(d->peer->context->rdp, ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION);
        }
        d->forceClose.store(true);
        Q_EMIT replacedByNewConnection();
        if (d->socketHandle >= 0) {
            ::shutdown(int(d->socketHandle), SHUT_RDWR);
        }
        break;
    case CloseReason::None:
        break;
    }

    if (d->peer) { // may be null if creating the peer failed
        d->peer->Close(d->peer);
    }
}

InputHandler *RdpConnection::inputHandler() const
{
    return d->inputHandler.get();
}

KRdp::VideoStream *RdpConnection::videoStream() const
{
    return d->videoStream.get();
}

Cursor *RdpConnection::cursor() const
{
    return d->cursor.get();
}

AudioStream *RdpConnection::audioStream() const
{
    return d->audioStream.get();
}

Clipboard *RdpConnection::clipboard() const
{
    return d->clipboard.get();
}

NetworkDetection *RdpConnection::networkDetection() const
{
    return d->networkDetection.get();
}

void RdpConnection::initialize()
{
    setState(State::Starting);

    d->peer = freerdp_peer_new(d->socketHandle);
    if (!d->peer) {
        qCWarning(KRDP) << "Failed to create peer";
        setState(State::Closed);
        return;
    }

    // Create an instance of our custom PeerContext extended context as context
    // rather than the plain rdpContext.
    d->peer->ContextSize = sizeof(PeerContext);
    d->peer->ContextNew = (psPeerContextNew)newPeerContext;
    d->peer->ContextFree = (psPeerContextFree)freePeerContext;

    auto result = freerdp_peer_context_new_ex(d->peer, d->server->rdpSettings());
    if (!result) {
        qCWarning(KRDP) << "Failed to create peer context";
        setState(State::Closed);
        return;
    }

    auto context = reinterpret_cast<PeerContext *>(d->peer->context);
    context->connection = this;

    auto settings = d->peer->context->settings;

    auto certificate = freerdp_certificate_new_from_file(d->server->tlsCertificate().string().data());
    if (!certificate) {
        qCWarning(KRDP) << "Could not read certificate file" << d->server->tlsCertificate().string();
        setState(State::Closed);
        return;
    }
    freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, certificate, 1);

    auto key = freerdp_key_new_from_file(d->server->tlsCertificateKey().string().data());
    if (!key) {
        qCWarning(KRDP) << "Could not read certificate file" << d->server->tlsCertificate().string();
        setState(State::Closed);
        return;
    }
    freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1);

    freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, false);
    freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, true);
    freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, false);
    const QByteArray samFile = qgetenv("KRDP_SAM_FILE");
    if (envFlagEnabled("KRDP_TLS_ONLY")) {
        freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, false);
    } else if (!samFile.isEmpty() && std::filesystem::exists(samFile.constData())) {
        freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, true);
        freerdp_settings_set_string(settings, FreeRDP_NtlmSamFile, samFile.constData());
    } else {
        freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, false);
    }
    freerdp_settings_set_bool(settings, FreeRDP_SupportMonitorLayoutPdu, true);
    freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, true);

    freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX);
    // PSEUDO_XSERVER is apparently required for things to work properly.
    freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType, OSMINORTYPE_PSEUDO_XSERVER);

    freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, AudioStream::isEnabledFromEnv());

    freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);

    // Plain YUV420 AVC is currently the most straightforward of the the AVC
    // related codecs to implement. Moreover, it makes the encoding side also
    // simpler so it is currently the only supported codec. This uses the RdpGfx
    // pipeline, so make sure to request that.
    freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, true);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, false);
    freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, false);
    freerdp_settings_set_bool(settings, FreeRDP_GfxH264, true);


    freerdp_settings_set_bool(settings, FreeRDP_GfxSmallCache, false);
    freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient, false);

    freerdp_settings_set_bool(settings, FreeRDP_HasExtendedMouseEvent, true);
    freerdp_settings_set_bool(settings, FreeRDP_HasHorizontalWheel, true);
    freerdp_settings_set_bool(settings, FreeRDP_UnicodeInput, true);

    // TODO: Implement network performance detection
    freerdp_settings_set_bool(settings, FreeRDP_NetworkAutoDetect, true);

    freerdp_settings_set_bool(settings, FreeRDP_RefreshRect, true);
    freerdp_settings_set_bool(settings, FreeRDP_RemoteConsoleAudio, false);
    freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, false);
    freerdp_settings_set_bool(settings, FreeRDP_NSCodec, false);
    freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, true);
    freerdp_settings_set_bool(settings, FreeRDP_SurfaceFrameMarkerEnabled, true);

    d->peer->Capabilities = peerCapabilities;
    d->peer->Activate = peerActivate;
    d->peer->PostConnect = peerPostConnect;

    d->peer->context->update->SuppressOutput = suppressOutput;
    d->peer->context->update->RefreshRect = refreshRect;

    d->inputHandler->initialize(d->peer->context->input);
    context->inputHandler = d->inputHandler.get();

    context->networkDetection = d->networkDetection.get();
    d->networkDetection->initialize();

    if (!d->peer->Initialize(d->peer)) {
        qCWarning(KRDP) << "Unable to initialize peer";
        setState(State::Closed);
        return;
    }

    qCDebug(KRDP) << "Session setup completed, start processing...";

    // Perform actual communication on a separate thread.
    d->thread = std::jthread([this](std::stop_token stopToken) {
        run(stopToken);
    });
    pthread_setname_np(d->thread.native_handle(), "krdp_session");
}

void RdpConnection::run(std::stop_token stopToken)
{
    auto context = reinterpret_cast<PeerContext *>(d->peer->context);
    auto channelEvent = WTSVirtualChannelManagerGetEventHandle(context->virtualChannelManager);

    setState(State::Running);

    while (!stopToken.stop_requested() && !d->forceClose.load()) {
        if (!channelEvent || channelEvent == INVALID_HANDLE_VALUE) {
            qCDebug(KRDP) << "Unable to get virtual channel event handle";
            break;
        }

        std::array<HANDLE, 32> events{};
        DWORD baseCount = 0;
        events[baseCount++] = channelEvent;
        HANDLE rdpeiEvent = nullptr;
        if (d->rdpeiContext) {
            rdpeiEvent = rdpei_server_get_event_handle(d->rdpeiContext);
            if (rdpeiEvent == INVALID_HANDLE_VALUE) {
                rdpeiEvent = nullptr;
            }
        }
        if (rdpeiEvent) {
            events[baseCount++] = rdpeiEvent;
        }
        HANDLE rdpsndEvent = d->audioStream->eventHandle();
        if (rdpsndEvent && baseCount < 30) {
            events[baseCount++] = rdpsndEvent;
        }
        HANDLE audioDataEvent = d->audioStream->isActive() ? d->audioStream->dataEventHandle() : nullptr;
        if (audioDataEvent && audioDataEvent != INVALID_HANDLE_VALUE && baseCount < 30) {
            events[baseCount++] = audioDataEvent;
        }
        auto handleCount = d->peer->GetEventHandles(d->peer, events.data() + baseCount, 32 - baseCount);
        if (handleCount <= 0) {
            qCDebug(KRDP) << "Unable to get transport event handles";
            break;
        }
        // Wait for something to happen on the connection (bounded wait so LocalTakeover exits promptly).
        const DWORD waitRc = WaitForMultipleObjects(baseCount + handleCount, events.data(), FALSE, 250);
        if (stopToken.stop_requested() || d->forceClose.load()) {
            qCInfo(KRDP) << "Session loop interrupted by stop/local takeover";
            break;
        }
        if (waitRc == WAIT_TIMEOUT) {
            continue;
        }
        if (waitRc == WAIT_FAILED) {
            qCDebug(KRDP) << "Waiting for connection events failed";
            break;
        }

        // Read data from the socket and have FreeRDP process it.
        if (d->peer->CheckFileDescriptor(d->peer) != TRUE) {
            qCDebug(KRDP) << "Unable to check file descriptor";
            break;
        }

        // Initialize any dynamic channels once the dynamic channel channel is setup.
        if (d->peer->connected && WTSVirtualChannelManagerIsChannelJoined(context->virtualChannelManager, DRDYNVC_SVC_CHANNEL_NAME)) {
            auto state = WTSVirtualChannelManagerGetDrdynvcState(context->virtualChannelManager);
            // Dynamic channels can only be set up properly once the dynamic channel channel is properly setup.
            if (state == DRDYNVC_STATE_NONE) {
                // This ensures that WTSVirtualChannelManagerCheckFileDescriptor() will be called, which initializes the drdynvc channel.
                SetEvent(channelEvent);
            } else if (state == DRDYNVC_STATE_READY) {
                if (!d->videoStream->initialize()) {
                    break;
                }
                if (!d->dispContext) {
                    auto *disp = disp_server_context_new(context->virtualChannelManager);
                    if (disp) {
                        disp->custom = this;
                        disp->rdpcontext = d->peer->context;
                        disp->MaxNumMonitors = 2;
                        disp->MaxMonitorAreaFactorA = 8192;
                        disp->MaxMonitorAreaFactorB = 8192;
                        disp->ChannelIdAssigned = dispChannelIdAssigned;
                        disp->DispMonitorLayout = dispMonitorLayout;
                        if (disp->Open(disp) != CHANNEL_RC_OK) {
                            qCWarning(KRDP) << "Could not open DISP channel";
                            disp_server_context_free(disp);
                        } else {
                            d->dispContext = disp;
                        }
                    }
                }
                if (!d->rdpeiContext) {
                    auto *rdpei = rdpei_server_context_new(context->virtualChannelManager);
                    if (rdpei) {
                        rdpei->user_data = this;
                        rdpei->onChannelIdAssigned = rdpeiChannelIdAssigned;
                        rdpei->onClientReady = rdpeiClientReady;
                        rdpei->onTouchEvent = rdpeiTouchEvent;
                        if (rdpei_server_init(rdpei) != CHANNEL_RC_OK) {
                            qCWarning(KRDP) << "Could not init RDPEI touch channel";
                            rdpei_server_context_free(rdpei);
                        } else {
                            d->rdpeiContext = rdpei;
                        }
                    }
                }
                if (d->state != State::Streaming) {
                    d->videoStream->setEnabled(true);
                    setState(State::Streaming);
                }
            }
        }

        if (WaitForSingleObject(channelEvent, 0) == (DWORD)WAIT_OBJECT_0 && WTSVirtualChannelManagerCheckFileDescriptor(context->virtualChannelManager) != TRUE) {
            qCDebug(KRDP) << "Unable to check Virtual Channel Manager file descriptor, closing connection";
            break;
        }
        if (d->rdpeiContext) {
            if (!rdpeiEvent) {
                rdpeiEvent = rdpei_server_get_event_handle(d->rdpeiContext);
            }
            if (rdpeiEvent && rdpeiEvent != INVALID_HANDLE_VALUE && WaitForSingleObject(rdpeiEvent, 0) == (DWORD)WAIT_OBJECT_0) {
                const UINT rc = rdpei_server_handle_messages(d->rdpeiContext);
                if (rc != CHANNEL_RC_OK && rc != ERROR_NO_DATA) {
                    qCWarning(KRDP) << "rdpei_server_handle_messages rc=" << rc;
                }
            }
        }

        if (d->peer->connected && WTSVirtualChannelManagerIsChannelJoined(context->virtualChannelManager, CLIPRDR_SVC_CHANNEL_NAME)) {
            if (!d->clipboard->initialize()) {
                break;
            }
        }

        if (d->peer->connected) {
            const bool rdpsndJoined = WTSVirtualChannelManagerIsChannelJoined(context->virtualChannelManager, RDPSND_CHANNEL_NAME);
            const bool drdynvcReady = WTSVirtualChannelManagerIsChannelJoined(context->virtualChannelManager, DRDYNVC_SVC_CHANNEL_NAME)
                && WTSVirtualChannelManagerGetDrdynvcState(context->virtualChannelManager) == DRDYNVC_STATE_READY;
            d->audioStream->initialize(rdpsndJoined, drdynvcReady);
            if (!rdpsndEvent) {
                rdpsndEvent = d->audioStream->eventHandle();
            }
            if (rdpsndEvent && WaitForSingleObject(rdpsndEvent, 0) == (DWORD)WAIT_OBJECT_0) {
                d->audioStream->handleMessages();
            }
            if (d->audioStream->isActive()) {
                if (HANDLE ade = d->audioStream->dataEventHandle(); ade && ade != INVALID_HANDLE_VALUE && WaitForSingleObject(ade, 0) == (DWORD)WAIT_OBJECT_0) {
                    d->audioStream->flush();
                }
            }
        }

        d->networkDetection->update();
    }

    qCDebug(KRDP) << "Closing session";
    onClose();
}

bool RdpConnection::onCapabilities()
{
    auto settings = d->peer->context->settings;
    // We only support GraphicsPipeline clients currently as that is required
    // for AVC streaming.
    if (!freerdp_settings_get_bool(settings, FreeRDP_SupportGraphicsPipeline)) {
        qCWarning(KRDP) << "Client does not support graphics pipeline which is required";
        return false;
    }

    auto colorDepth = freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth);
    if (colorDepth != 32) {
        qCDebug(KRDP) << "Correcting invalid color depth from client:" << colorDepth;
        freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);
    }

    if (!freerdp_settings_get_bool(settings, FreeRDP_DesktopResize)) {
        qCWarning(KRDP) << "Client doesn't support resizing, aborting";
        return false;
    }

    if (freerdp_settings_get_uint32(settings, FreeRDP_PointerCacheSize) == 0) {
        qCWarning(KRDP) << "Client doesn't support pointer caching, aborting";
        return false;
    }

    return true;
}

bool RdpConnection::onActivate()
{
    return true;
}

bool RdpConnection::onPostConnect()
{
    qCInfo(KRDP) << "New client connected:" << d->peer->hostname << freerdp_peer_os_major_type_string(d->peer) << freerdp_peer_os_minor_type_string(d->peer);
    qCInfo(KRDP) << "Client display settings:"
                 << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_DesktopWidth) << "x"
                 << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_DesktopHeight)
                 << "monitors=" << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_MonitorCount)
                 << "desktopScale=" << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_DesktopScaleFactor)
                 << "deviceScale=" << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_DeviceScaleFactor)
                 << "osMajor=" << freerdp_settings_get_uint32(d->peer->context->settings, FreeRDP_OsMajorType);

    rdpSettings *settings = d->peer->context->settings;

    if (!freerdp_settings_set_bool(settings, FreeRDP_AutoLogonEnabled, true)) {
        return false;
    }

    const QString username = QString::fromUtf8(freerdp_settings_get_string(settings, FreeRDP_Username));
    const QString domain = QString::fromUtf8(freerdp_settings_get_string(settings, FreeRDP_Domain));
    const QString password = QString::fromUtf8(freerdp_settings_get_string(settings, FreeRDP_Password));
    const uint32_t selectedProto = freerdp_settings_get_uint32(settings, FreeRDP_SelectedProtocol);
    qCDebug(KRDP) << "PostConnect auth check: user=" << username << "domain=" << domain << "pwLen=" << password.size() << "proto=" << selectedProto;

    bool authenticated = false;
    if (((selectedProto & 0x00000002u) != 0) && !qgetenv("KRDP_SAM_FILE").isEmpty()) {
        qCInfo(KRDP) << "NLA authentication succeeded for user" << username;
        authenticated = true;
    } else if ((selectedProto & 0x00000002u) == 0 && (selectedProto & 0x00000001u) != 0 && envFlagEnabled("KRDP_TLS_LOCKSCREEN_AUTH")) {
        if (ensureScreenLockedForTlsLogin(this)) {
            qCInfo(KRDP) << "TLS lockscreen auth: screen is locked, handing off login to KDE lock screen";
            authenticated = true;
        } else {
            qCWarning(KRDP) << "TLS lockscreen auth: failed to confirm screen lock — rejecting connection";
            return false;
        }
    } else if (d->server->usePAMAuthentication()) {
        qCDebug(KRDP) << "Attempting authenticating user with PAM";
        if (username == KUser().loginName() && pamAuthenticate(username, password) >= 0) {
            qCDebug(KRDP) << "PAM authentication succeeded for user" << username;
            authenticated = true;
        }
    }

    if (!authenticated) {
        const auto users = d->server->users();
        for (const auto &user : users) {
            if (user.password.isEmpty()) {
                continue;
            }
            if (user.name == username && user.password == password) {
                qCDebug(KRDP) << "User" << username << "authenticated successfully";
                authenticated = true;
                break;
            }
        }
    }

    if (!authenticated) {
        return false;
    }

    if (envFlagEnabled("KRDP_SINGLE_CLIENT_VIRTUAL") && d->server) {
        QPointer<RdpConnection> keepPtr(this);
        QMetaObject::invokeMethod(
            d->server,
            [server = d->server, keepPtr]() {
                if (!keepPtr || keepPtr->d->forceClose.load()) {
                    return;
                }
                server->disconnectOtherSessions(keepPtr.data());
            },
            Qt::QueuedConnection);
    }

    return true;
}

bool RdpConnection::onClose()
{
    if (d->dispContext) {
        d->dispContext->Close(d->dispContext);
        disp_server_context_free(d->dispContext);
        d->dispContext = nullptr;
    }
    if (d->rdpeiContext) {
        rdpei_server_context_free(d->rdpeiContext);
        d->rdpeiContext = nullptr;
    }
    d->audioStream->close();
    d->clipboard->close();
    d->videoStream->close();
    if (d->socketHandle >= 0) {
        ::shutdown(int(d->socketHandle), SHUT_RDWR);
    }
    setState(State::Closed);
    return true;
}

bool RdpConnection::onSuppressOutput(uint8_t allow)
{
    qCInfo(KRDP) << "SuppressOutput allow=" << allow;
    const bool enable = (allow != 0);
    if (enable) {
        d->videoStream->requestRefresh();
    }
    d->videoStream->setEnabled(enable);
    return true;
}

bool RdpConnection::onRefreshRect(uint8_t count, const RECTANGLE_16 * /*areas*/)
{
    qCInfo(KRDP) << "RefreshRect count=" << count;
    d->videoStream->requestRefresh();
    return true;
}

freerdp_peer *RdpConnection::rdpPeer() const
{
    return d->peer;
}

rdpContext *RdpConnection::rdpPeerContext() const
{
    return d->peer ? d->peer->context : nullptr;
}
}

#include "moc_RdpConnection.cpp"
