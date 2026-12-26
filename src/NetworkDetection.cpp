// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// This file is roughly based on grd-rdp-network-autodetection.c from Gnome
// Remote Desktop which is:
//
// SPDX-FileCopyrightText: 2021 Pascal Nowack
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "NetworkDetection.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

#include <QQueue>
#include <QTimer>

#include "PeerContext_p.h"
#include "RdpConnection.h"

#include "krdp_logging.h"

namespace KRdp
{

namespace clk = std::chrono;

constexpr auto rttUpdateInterval = clk::milliseconds(70);
constexpr auto rttAverageInterval = clk::milliseconds(500);
constexpr auto networkResultInterval = clk::seconds(1);
constexpr auto rttRequestTimeout = clk::seconds(10);
constexpr auto pendingResultsTimeout = clk::seconds(15);
constexpr qsizetype maxRttRequests = 256;

BOOL rttMeasureResponse(rdpAutoDetect *rdpAutodetect, RDP_TRANSPORT_TYPE, uint16_t sequence)
{
    if (!rdpAutodetect || !rdpAutodetect->context) {
        return FALSE;
    }
    auto *context = reinterpret_cast<PeerContext *>(rdpAutodetect->context);
    if (!context->networkDetection) {
        return FALSE;
    }
    return context->networkDetection->onRttMeasureResponse(sequence) ? TRUE : FALSE;
}

BOOL bwMeasureResults(rdpAutoDetect *rdpAutodetect, RDP_TRANSPORT_TYPE, uint16_t, uint16_t, uint32_t, uint32_t)
{
    if (!rdpAutodetect || !rdpAutodetect->context) {
        return FALSE;
    }
    auto *context = reinterpret_cast<PeerContext *>(rdpAutodetect->context);
    if (!context->networkDetection) {
        return FALSE;
    }
    return context->networkDetection->onBandwidthMeasureResults() ? TRUE : FALSE;
}

struct RTTMeasurement {
    clk::steady_clock::time_point measurementTime;
    clk::steady_clock::duration roundTripTime;
};

class NetworkDetection::Private
{
public:
    uint16_t nextSequenceNumberLocked();
    void expireStaleStateLocked(clk::steady_clock::time_point now);

    RdpConnection *session = nullptr;
    rdpAutoDetect *rdpAutodetect = nullptr;

    std::mutex apiMutex;
    std::mutex mutex;
    State state = State::None;
    clk::steady_clock::time_point stateTimestamp{};

    uint16_t sequenceNumber = 0;

    std::optional<uint32_t> lastBandwithMeasurement;

    bool rttEnabled = false;
    clk::steady_clock::time_point lastRttUpdate{};
    QHash<uint16_t, clk::steady_clock::time_point> rttRequests;
    std::vector<RTTMeasurement> rttMeasurements;

    clk::steady_clock::duration minimumRtt{};
    clk::steady_clock::duration averageRtt{};

    clk::steady_clock::time_point lastNetworkResult{};
};

NetworkDetection::NetworkDetection(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
}

NetworkDetection::~NetworkDetection() = default;

std::chrono::system_clock::duration NetworkDetection::minimumRTT() const
{
    std::lock_guard lock(d->mutex);
    return clk::duration_cast<clk::system_clock::duration>(d->minimumRtt);
}

std::chrono::system_clock::duration NetworkDetection::averageRTT() const
{
    std::lock_guard lock(d->mutex);
    return clk::duration_cast<clk::system_clock::duration>(d->averageRtt);
}

void NetworkDetection::initialize()
{
    auto *context = d->session ? d->session->rdpPeerContext() : nullptr;
    if (!context || !context->autodetect) {
        qCWarning(KRDP) << "Network autodetection is not available";
        return;
    }

    std::lock_guard apiLock(d->apiMutex);
    d->rdpAutodetect = context->autodetect;
    d->rdpAutodetect->RTTMeasureResponse = rttMeasureResponse;
    d->rdpAutodetect->BandwidthMeasureResults = bwMeasureResults;
}

void NetworkDetection::startBandwidthMeasure()
{
    const auto now = clk::steady_clock::now();
    {
        std::lock_guard lock(d->mutex);
        d->expireStaleStateLocked(now);
        if (d->state != State::None) {
            return;
        }
        d->state = State::PendingStop;
        d->stateTimestamp = now;
    }

    std::lock_guard apiLock(d->apiMutex);
    if (!d->rdpAutodetect || !d->rdpAutodetect->BandwidthMeasureStart) {
        std::lock_guard lock(d->mutex);
        d->state = State::None;
        return;
    }
    d->rdpAutodetect->BandwidthMeasureStart(d->rdpAutodetect, RDP_TRANSPORT_TCP, 0);
}

void NetworkDetection::stopBandwidthMeasure()
{
    const auto now = clk::steady_clock::now();
    {
        std::lock_guard lock(d->mutex);
        if (d->state != State::PendingStop) {
            return;
        }
        d->state = State::PendingResults;
        d->stateTimestamp = now;
    }

    std::lock_guard apiLock(d->apiMutex);
    if (!d->rdpAutodetect || !d->rdpAutodetect->BandwidthMeasureStop) {
        std::lock_guard lock(d->mutex);
        d->state = State::None;
        return;
    }
    d->rdpAutodetect->BandwidthMeasureStop(d->rdpAutodetect, RDP_TRANSPORT_TCP, 0, 0);
}

void NetworkDetection::update()
{
    if (!d->session || d->session->state() != RdpConnection::State::Streaming) {
        return;
    }

    const auto now = clk::steady_clock::now();
    uint16_t sequence = 0;
    {
        std::lock_guard lock(d->mutex);
        d->expireStaleStateLocked(now);

        if (d->lastRttUpdate.time_since_epoch().count() != 0 && (now - d->lastRttUpdate) < rttUpdateInterval) {
            return;
        }

        if (d->rttRequests.size() >= maxRttRequests) {
            return;
        }

        d->lastRttUpdate = now;
        sequence = d->nextSequenceNumberLocked();
        d->rttRequests.insert(sequence, now);
    }

    std::lock_guard apiLock(d->apiMutex);
    if (!d->rdpAutodetect || !d->rdpAutodetect->RTTMeasureRequest) {
        std::lock_guard lock(d->mutex);
        d->rttRequests.remove(sequence);
        return;
    }
    d->rdpAutodetect->RTTMeasureRequest(d->rdpAutodetect, RDP_TRANSPORT_TCP, sequence);
}

bool NetworkDetection::onRttMeasureResponse(uint16_t sequence)
{
    {
        std::lock_guard lock(d->mutex);
        auto request = d->rttRequests.find(sequence);
        if (request == d->rttRequests.end()) {
            return true;
        }

        RTTMeasurement rtt;
        rtt.measurementTime = clk::steady_clock::now();
        rtt.roundTripTime = rtt.measurementTime - request.value();
        d->rttRequests.erase(request);

        if (rtt.roundTripTime.count() <= 0) {
            return true;
        }

        d->rttMeasurements.push_back(std::move(rtt));
    }

    updateAverageRtt();

    return true;
}

bool NetworkDetection::onBandwidthMeasureResults()
{
    uint32_t bandwidth = 0;
    {
        std::lock_guard apiLock(d->apiMutex);
        if (d->rdpAutodetect && d->rdpAutodetect->netCharBandwidth > 0) {
            bandwidth = d->rdpAutodetect->netCharBandwidth;
        }
    }

    {
        std::lock_guard lock(d->mutex);
        if (d->state != State::PendingResults) {
            return true;
        }
        d->state = State::None;
        if (bandwidth == 0) {
            return true;
        }
        d->lastBandwithMeasurement = bandwidth;
    }

    updateAverageRtt();

    return true;
}

void NetworkDetection::updateAverageRtt()
{
    const auto now = clk::steady_clock::now();
    bool sendResult = false;
    rdpNetworkCharacteristicsResult result{};
    uint16_t sequence = 0;

    {
        std::lock_guard lock(d->mutex);
        d->rttMeasurements.erase(std::remove_if(d->rttMeasurements.begin(),
                                                d->rttMeasurements.end(),
                                                [now](const auto &measurement) {
                                                    return (now - measurement.measurementTime) > rttAverageInterval;
                                                }),
                                 d->rttMeasurements.end());
        if (d->rttMeasurements.empty()) {
            return;
        }

        auto minRtt = std::numeric_limits<clk::steady_clock::duration>::max();
        auto sum = clk::steady_clock::duration(0);
        for (const auto &measurement : d->rttMeasurements) {
            minRtt = std::min(minRtt, measurement.roundTripTime);
            sum += measurement.roundTripTime;
        }
        const auto avgRtt = sum / static_cast<clk::steady_clock::duration::rep>(d->rttMeasurements.size());
        d->minimumRtt = minRtt;
        d->averageRtt = avgRtt;

        if (d->lastBandwithMeasurement.has_value()
            && (d->lastNetworkResult.time_since_epoch().count() == 0 || (now - d->lastNetworkResult) >= networkResultInterval)) {
            d->lastNetworkResult = now;
            result.type = RDP_NETCHAR_RESULT_TYPE_BASE_RTT_BW_AVG_RTT;
            result.baseRTT = clk::duration_cast<clk::milliseconds>(minRtt).count();
            result.averageRTT = clk::duration_cast<clk::milliseconds>(avgRtt).count();
            result.bandwidth = *d->lastBandwithMeasurement;
            sequence = d->nextSequenceNumberLocked();
            sendResult = true;
        }
    }

    Q_EMIT rttChanged();

    if (sendResult) {
        std::lock_guard apiLock(d->apiMutex);
        if (d->rdpAutodetect && d->rdpAutodetect->NetworkCharacteristicsResult) {
            d->rdpAutodetect->NetworkCharacteristicsResult(d->rdpAutodetect, RDP_TRANSPORT_TCP, sequence, &result);
        }
    }
}

void NetworkDetection::Private::expireStaleStateLocked(clk::steady_clock::time_point now)
{
    for (auto it = rttRequests.begin(); it != rttRequests.end();) {
        if ((now - it.value()) > rttRequestTimeout) {
            it = rttRequests.erase(it);
        } else {
            ++it;
        }
    }

    if (state == State::PendingResults && (now - stateTimestamp) > pendingResultsTimeout) {
        state = State::None;
    }
}

uint16_t NetworkDetection::Private::nextSequenceNumberLocked()
{
    uint16_t sequence = sequenceNumber;
    for (uint32_t tries = 0; tries < 65536u; ++tries) {
        if (sequence != 0 && !rttRequests.contains(sequence)) {
            break;
        }
        ++sequence;
    }
    sequenceNumber = static_cast<uint16_t>(sequence + 1);
    return sequence;
}

} // namespace KRdp

#include "moc_NetworkDetection.cpp"
