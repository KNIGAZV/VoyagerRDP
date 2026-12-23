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

BOOL rttMeasureResponse(rdpAutoDetect *rdpAutodetect, RDP_TRANSPORT_TYPE, uint16_t sequence)
{
    auto context = reinterpret_cast<PeerContext *>(rdpAutodetect->context);
    if (context->networkDetection->onRttMeasureResponse(sequence)) {
        return TRUE;
    }
    return FALSE;
}

BOOL bwMeasureResults(rdpAutoDetect *rdpAutodetect, RDP_TRANSPORT_TYPE, uint16_t, uint16_t, uint32_t, uint32_t)
{
    auto context = reinterpret_cast<PeerContext *>(rdpAutodetect->context);
    if (context->networkDetection->onBandwidthMeasureResults()) {
        return TRUE;
    }
    return FALSE;
}

struct RTTMeasurement {
    clk::system_clock::time_point measurementTime;
    clk::system_clock::duration roundTripTime;
};

class NetworkDetection::Private
{
public:
    uint16_t nextSequenceNumber();

    RdpConnection *session = nullptr;
    rdpAutoDetect *rdpAutodetect = nullptr;

    std::mutex mutex;
    std::atomic<State> state = State::None;

    uint16_t sequenceNumber = 0;

    std::optional<uint32_t> lastBandwithMeasurement;

    bool rttEnabled = false;
    clk::system_clock::time_point lastRttUpdate{};
    QHash<uint16_t, clk::system_clock::time_point> rttRequests;
    std::vector<RTTMeasurement> rttMeasurements;

    clk::system_clock::duration minimumRtt{};
    clk::system_clock::duration averageRtt{};

    clk::system_clock::time_point lastNetworkResult;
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
    return d->minimumRtt;
}

std::chrono::system_clock::duration NetworkDetection::averageRTT() const
{
    std::lock_guard lock(d->mutex);
    return d->averageRtt;
}

void NetworkDetection::initialize()
{
    auto *context = d->session ? d->session->rdpPeerContext() : nullptr;
    if (!context || !context->autodetect) {
        qCWarning(KRDP) << "Network autodetection is not available";
        return;
    }

    d->rdpAutodetect = context->autodetect;
    d->rdpAutodetect->RTTMeasureResponse = rttMeasureResponse;
    d->rdpAutodetect->BandwidthMeasureResults = bwMeasureResults;
}

void NetworkDetection::startBandwidthMeasure()
{
    State expected = State::None;
    if (!d->rdpAutodetect || !d->state.compare_exchange_strong(expected, State::PendingStop)) {
        return;
    }

    d->rdpAutodetect->BandwidthMeasureStart(d->rdpAutodetect, RDP_TRANSPORT_TCP, 0);
}

void NetworkDetection::stopBandwidthMeasure()
{
    State expected = State::PendingStop;
    if (!d->rdpAutodetect || !d->state.compare_exchange_strong(expected, State::PendingResults)) {
        return;
    }

    d->rdpAutodetect->BandwidthMeasureStop(d->rdpAutodetect, RDP_TRANSPORT_TCP, 0, 0);
}

void NetworkDetection::update()
{
    if (!d->rdpAutodetect || d->session->state() != RdpConnection::State::Streaming) {
        return;
    }

    auto now = clk::system_clock::now();
    if ((now - d->lastRttUpdate) < rttUpdateInterval) {
        return;
    }

    d->lastRttUpdate = now;

    auto sequence = d->nextSequenceNumber();
    d->rttRequests.insert(sequence, now);
    d->rdpAutodetect->RTTMeasureRequest(d->rdpAutodetect, RDP_TRANSPORT_TCP, sequence);
}

bool NetworkDetection::onRttMeasureResponse(uint16_t sequence)
{
    auto request = d->rttRequests.find(sequence);
    if (request == d->rttRequests.end()) {
        return true;
    }

    RTTMeasurement rtt;
    rtt.measurementTime = clk::system_clock::now();
    rtt.roundTripTime = rtt.measurementTime - request.value();
    d->rttRequests.erase(request);

    if (rtt.roundTripTime.count() <= 0) {
        return true;
    }

    d->rttMeasurements.push_back(std::move(rtt));

    updateAverageRtt();

    return true;
}

bool NetworkDetection::onBandwidthMeasureResults()
{
    State expected = State::PendingResults;
    if (!d->state.compare_exchange_strong(expected, State::None)) {
        return true;
    }

    if (!d->rdpAutodetect || d->rdpAutodetect->netCharBandwidth <= 0) {
        return true;
    }

    d->lastBandwithMeasurement = d->rdpAutodetect->netCharBandwidth;

    updateAverageRtt();

    return true;
}

void NetworkDetection::updateAverageRtt()
{
    auto now = clk::system_clock::now();
    d->rttMeasurements.erase(std::remove_if(d->rttMeasurements.begin(),
                                            d->rttMeasurements.end(),
                                            [now](const auto &measurement) {
                                                return (now - measurement.measurementTime) > rttAverageInterval;
                                            }),
                             d->rttMeasurements.end());
    if (d->rttMeasurements.empty()) {
        return;
    }

    auto minRtt = std::numeric_limits<clk::system_clock::duration>::max();
    auto sum = clk::system_clock::duration(0);
    for (const auto &measurement : d->rttMeasurements) {
        minRtt = std::min(minRtt, measurement.roundTripTime);
        sum += measurement.roundTripTime;
    }
    const auto avgRtt = sum / static_cast<clk::system_clock::duration::rep>(d->rttMeasurements.size());
    {
        std::lock_guard lock(d->mutex);
        d->minimumRtt = minRtt;
        d->averageRtt = avgRtt;
    }

    Q_EMIT rttChanged();

    if (!d->lastBandwithMeasurement.has_value()) {
        return;
    }

    if ((now - d->lastNetworkResult) < networkResultInterval) {
        return;
    }

    d->lastNetworkResult = now;

    rdpNetworkCharacteristicsResult result;
    result.type = RDP_NETCHAR_RESULT_TYPE_BASE_RTT_BW_AVG_RTT;
    result.baseRTT = clk::duration_cast<clk::milliseconds>(minRtt).count();
    result.averageRTT = clk::duration_cast<clk::milliseconds>(avgRtt).count();
    result.bandwidth = *d->lastBandwithMeasurement;
    d->rdpAutodetect->NetworkCharacteristicsResult(d->rdpAutodetect, RDP_TRANSPORT_TCP, d->nextSequenceNumber(), &result);
}

uint16_t NetworkDetection::Private::nextSequenceNumber()
{
    auto sequence = sequenceNumber;
    while (sequence == 0 || rttRequests.contains(sequence)) {
        ++sequence;
    }
    sequenceNumber = static_cast<uint16_t>(sequence + 1);
    return sequence;
}

} // namespace KRdp

#include "moc_NetworkDetection.cpp"
