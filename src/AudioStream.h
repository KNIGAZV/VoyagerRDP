// SPDX-FileCopyrightText: 2026 Enhanced KRdp Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include <QObject>

#include <freerdp/codec/audio.h>
#include <winpr/wtypes.h>

#include "krdp_export.h"

namespace KRdp
{

class RdpConnection;

/**
 * Server-side RDPSND audio output channel backed by a virtual PipeWire sink.
 *
 * When a client negotiates RDPSND playback (and does not request audio on the
 * remote console), AudioStream creates a temporary virtual PipeWire Audio/Sink
 * and switches the runtime default sink (never the persistent configured sink)
 * so PC audio plays on the remote client instead of local speakers.
 */
class KRDP_EXPORT AudioStream : public QObject
{
    Q_OBJECT

public:
    explicit AudioStream(RdpConnection *session);
    ~AudioStream() override;

    static bool isEnabledFromEnv();

    /**
     * Initialize the RDPSND channel once either the static "rdpsnd" channel
     * is joined or DRDYNVC is ready for dynamic fallback.
     * Returns true if initialized or waiting for channel readiness.
     */
    bool initialize(bool staticChannelJoined, bool drdynvcReady);

    /**
     * Handle pending incoming RDPSND messages. Should be called from the
     * RdpConnection thread when eventHandle() is signaled.
     */
    bool handleMessages();

    /**
     * Drain buffered PipeWire PCM chunks and send them to the client.
     * Should be called from the RdpConnection thread when dataEventHandle()
     * is signaled.
     */
    void flush();

    /**
     * Periodic housekeeping called from the session loop to finish guarding
     * the initial WirePlumber default-sink switch race right after connect.
     */
    void tick();

    /**
     * Enqueue PCM frames into the ring buffer and signal dataEventHandle()
     * (same path used by the PipeWire capture callback).
     */
    void enqueuePcmFrames(const void *data, size_t nframes);

    /**
     * Send PCM frames directly (matching selectedFormat()). Intended for
     * internal flushing and synthetic loopback testing.
     */
    bool sendPcmFrames(const void *data, size_t nframes, uint16_t timestampMs);

    HANDLE eventHandle() const;
    HANDLE dataEventHandle() const;

    bool isInitialized() const;
    bool isActive() const;
    AUDIO_FORMAT selectedFormat() const;
    uint64_t bytesSent() const;

    void close();

private:
    class Private;
    const std::unique_ptr<Private> d;
};

} // namespace KRdp
