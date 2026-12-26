// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace KRdp {
// An ACK includes frames in transit. Reduce capture only when backlog
// exceeds the flight window or the local sender is falling behind.
class FramePacing {
public:
    using Clock = std::chrono::steady_clock;

    void setMaxRate(int maxFps)
    {
        maxRate = std::clamp(maxFps, minRate, maxRateLimit);
        if (!initialized || rate > maxRate) {
            rate = maxRate;
        }
    }

    int maxFrameRate() const { return maxRate; }

    int sample(Clock::time_point now, std::chrono::milliseconds rtt, int outstanding, int queued)
    {
        if (initialized && now - last < sampleInterval) {
            return rate;
        }
        initialized = true;
        last = now;

        // Number of frames that can be in flight at the target rate and RTT.
        // Using maxRate avoids a feedback spiral where throttling shrinks the
        // window and traps req_fps at a low rate; the floor of 4/3 matches
        // VideoStream::maxPendingFrames() so normal ACK batching on low-RTT
        // links does not trigger false backoff.
        const int64_t rttMs = std::clamp<int64_t>(rtt.count(), 1, 250);
        const int inFlight = int((rttMs * maxRate + 999) / 1000);
        const int minPending = std::clamp(maxRate / 15, 4, 12);
        const int backoffThreshold = std::max(minPending, inFlight + 2);
        const int recoverThreshold = std::max(std::max(3, minPending - 1), inFlight + 1);
        const int stepUp = std::max(5, maxRate / 12);

        if (queued >= 3 || outstanding > backoffThreshold) {
            rate = std::max(minRate, rate * 3 / 4);
        } else if (queued <= 1 && outstanding <= recoverThreshold) {
            rate = std::min(maxRate, rate + stepUp);
        }
        return rate;
    }

private:
    static constexpr int minRate = 10;
    static constexpr int maxRateLimit = 240;
    static constexpr std::chrono::milliseconds sampleInterval{500};

    Clock::time_point last{};
    int maxRate = 60;
    int rate = 60;
    bool initialized = false;
};
}
