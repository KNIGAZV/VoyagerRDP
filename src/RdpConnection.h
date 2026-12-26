// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#pragma once

#include <memory>
#include <thread>

#include <QObject>
#include <QPointF>
#include <QSize>

#include <freerdp/freerdp.h>

#include "krdp_export.h"

namespace KRdp
{

class InputHandler;
class Server;
class VideoStream;
class Cursor;
class NetworkDetection;
class AudioStream;
class Clipboard;

/**
 * An RDP session.
 *
 * This represents an RDP session, that is, a connection between an RDP client
 * and the server. It primarily takes care of the RDP communication side of
 * things.
 *
 * Note that this class starts its own thread for performing the actual
 * communication.
 */
class KRDP_EXPORT RdpConnection : public QObject
{
    Q_OBJECT

public:
    /**
     * Session state.
     */
    enum class State {
        Initial,
        Starting,
        Running,
        Streaming,
        Closed,
    };

    /**
     * Reasons for closing the stream.
     */
    enum class CloseReason {
        None, ///< No particular reason, e.g. closing due to normal operation
              ///  like client disconnect.
        VideoInitFailed, ///< VideoStream failed to initialize.
        LocalTakeover, ///< Disconnected because local console user unlocked the session.
        ReplacedByNewConnection, ///< Disconnected because a new client authenticated in single-client mode.
    };

    /**
     * Constructor.
     *
     * \param server The KRdp::Server instance this session is part of.
     * \param socketHandle A file handle to the socket this session should use
     *                     for communication.
     */
    explicit RdpConnection(Server *server, qintptr socketHandle);
    ~RdpConnection() override;

    /**
     * The current session state.
     */
    State state() const;
    bool isAuthenticated() const;
    bool isTlsLockscreenAuth() const;
    Q_SIGNAL void stateChanged(State newState);
    Q_SIGNAL void authenticated();
    Q_SIGNAL void displayLayoutChanged(const QSize &size, uint32_t desktopScale, uint32_t deviceScale);
    Q_SIGNAL void touchEvent(uint32_t contactId, int action, const QPointF &position);
    Q_SIGNAL void replacedByNewConnection();

    /**
     * Close the connection
     *
     * \param reason The reason to close the connection. May set error state if
     *               it is something different than CloseReason::None.
     */
    void close(CloseReason reason = CloseReason::None);

    /**
     * The InputHandler instance associated with this session.
     */
    InputHandler *inputHandler() const;
    /**
     * The VideoStream instance associated with this session.
     */
    VideoStream *videoStream() const;
    /**
     * The Cursor instance associated with this session.
     */
    Cursor *cursor() const;

    AudioStream *audioStream() const;
    Clipboard *clipboard() const;

    NetworkDetection *networkDetection() const;

private:
    friend BOOL peerCapabilities(freerdp_peer *);
    friend BOOL peerActivate(freerdp_peer *);
    friend BOOL peerPostConnect(freerdp_peer *);
    friend BOOL suppressOutput(rdpContext *, uint8_t, const RECTANGLE_16 *);
    friend BOOL refreshRect(rdpContext *, uint8_t, const RECTANGLE_16 *);

    friend class Cursor;
    friend class VideoStream;
    friend class NetworkDetection;
    friend class AudioStream;
    friend class Clipboard;
    friend class PlasmaScreencastV1Session;
    friend void handleDispMonitorLayout(RdpConnection *, const QSize &, uint32_t, uint32_t);
    friend void handleRdpeiTouch(RdpConnection *, uint32_t, int, const QPointF &);

    void setState(State newState);
    void initialize();
    void run(std::stop_token stopToken);

    freerdp_peer *rdpPeer() const;
    rdpContext *rdpPeerContext() const;

    bool onCapabilities();
    bool onActivate();
    bool onPostConnect();
    bool onClose();
    bool onSuppressOutput(uint8_t allow);
    bool onRefreshRect(uint8_t count, const RECTANGLE_16 *areas);

    class Private;
    const std::unique_ptr<Private> d;
};

}
