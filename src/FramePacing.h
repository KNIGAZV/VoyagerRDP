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

        // Number of frames that can be in flight at the current RTT and rate.
        const int64_t rttMs = std::clamp<int64_t>(rtt.count(), 1, 2000);
        const int inFlight = int((rttMs * rate + 999) / 1000);
        const int stepUp = std::max(5, maxRate / 12);

        if (queued >= 3 || outstanding > inFlight + 2) {
            rate = std::max(minRate, rate * 3 / 4);
        } else if (queued <= 1 && outstanding <= inFlight + 1) {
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
