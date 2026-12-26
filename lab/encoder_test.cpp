// SPDX-License-Identifier: GPL-2.0-or-later
#include "DesktopEncoder.h"
#include "DesktopMap.h"
#include <chrono>
#include <cstring>
#include <thread>
#include <iostream>
#include <vector>

static void inspectNals(const QByteArray &data, bool &hasSps, bool &hasPps, bool &hasIdr) {
    const auto *p = reinterpret_cast<const uint8_t *>(data.constData());
    const int n = data.size();
    for (int i = 0; i + 4 < n; ++i) {
        int off = 0;
        if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 1) off = 3;
        else if (p[i] == 0 && p[i+1] == 0 && p[i+2] == 0 && p[i+3] == 1) off = 4;
        if (off && i + off < n) {
            int nal = p[i + off] & 0x1F;
            if (nal == 7) hasSps = true;
            if (nal == 8) hasPps = true;
            if (nal == 5) hasIdr = true;
            i += off;
        }
    }
}

static bool verifyDecodeColors(const QByteArray &annexB, int w, int h) {
    const AVCodec *dec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!dec) return false;
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (!ctx) return false;
    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return false;
    }
    std::vector<uint8_t> padded(size_t(annexB.size()) + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    std::memcpy(padded.data(), annexB.constData(), size_t(annexB.size()));
    AVPacket *pkt = av_packet_alloc();
    pkt->data = padded.data();
    pkt->size = annexB.size();
    AVFrame *frm = av_frame_alloc();
    bool ok = false;
    if (avcodec_send_packet(ctx, pkt) == 0 && avcodec_receive_frame(ctx, frm) == 0) {
        SwsContext *sws = sws_getContext(frm->width, frm->height, AVPixelFormat(frm->format),
                                         w, h, AV_PIX_FMT_RGB24, SWS_POINT, nullptr, nullptr, nullptr);
        if (sws) {
            std::vector<uint8_t> rgb(size_t(w) * h * 3);
            uint8_t *dst[4] = {rgb.data(), nullptr, nullptr, nullptr};
            int stride[4] = {w * 3, 0, 0, 0};
            sws_scale(sws, frm->data, frm->linesize, 0, frm->height, dst, stride);
            sws_freeContext(sws);
            // Left monitor (DP-1) is red (200,30,30), right monitor (DP-2) is blue (30,30,200)
            const uint8_t *l = &rgb[(size_t(500) * w + 500) * 3];
            const uint8_t *r = &rgb[(size_t(500) * w + 2500) * 3];
            std::cout << "DECODE_COLOR left=(" << int(l[0]) << "," << int(l[1]) << "," << int(l[2])
                      << ") right=(" << int(r[0]) << "," << int(r[1]) << "," << int(r[2]) << ")\n";
            ok = (l[0] > 160 && l[2] < 70 && r[0] < 70 && r[2] > 160);
        }
    }
    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return ok;
}

int main(int argc, char **argv) {
    const bool hw = argc > 1 && std::string(argv[1]) == "nvenc";
    const auto map = KRdp::DesktopMap::make({{0, 0, 1970, 1108}, {1970, 0, 1920, 1080}},
                                            {{0, 0, 1920, 1080}, {1920, 0, 1920, 1080}}, 0);
    DesktopEncoder encoder;
    if (!encoder.open({map.canvas.size()}, hw)) {
        std::cerr << encoder.error().toStdString() << "\n";
        return 2;
    }
    QImage frame(3890, 1108, QImage::Format_RGB32);
    frame.fill(QColor(200, 30, 30)); // Left DP-1 red
    {
        QPainter paint(&frame);
        paint.fillRect(map.source[1], QColor(30, 30, 200)); // Right DP-2 blue
    }
    KRdp::DesktopMap::RenderCache cache;
    using namespace std::chrono;
    std::vector<double> tCompose, tEncode, tTotal;
    int keys = 0, total = 0;
    for (int i = 0; i < 60; ++i) {
        const auto t0 = steady_clock::now();
        if (i > 0 && i < 30) {
            QPainter paint(&frame);
            paint.fillRect(QRect(i * 40, 42, 128, 100), QColor::fromHsv(i * 6, 220, 220));
        }
        const auto &img = map.renderInto(frame, cache);
        const auto t1 = steady_clock::now();
        auto packet = encoder.encode(img, i % 30 == 0);
        const auto t2 = steady_clock::now();
        if (!packet || packet->annexB.isEmpty() || (i % 30 == 0 && !packet->keyFrame)) {
            std::cerr << "frame failed " << i << " " << encoder.error().toStdString() << "\n";
            return 3;
        }
        if (i % 30 == 0) {
            bool sps = false, pps = false, idr = false;
            inspectNals(packet->annexB, sps, pps, idr);
            std::cout << "KEYFRAME " << i << " size=" << packet->annexB.size()
                      << " sps=" << sps << " pps=" << pps << " idr=" << idr << "\n";
            if (!sps || !pps || !idr) {
                std::cerr << "MISSING SPS/PPS/IDR on keyframe " << i << "\n";
                return 4;
            }
            if (i == 0 && !verifyDecodeColors(packet->annexB, 3840, 1080)) {
                std::cerr << "COLOR MISMATCH on decoded frame 0!\n";
                return 5;
            }
        }
        total += packet->annexB.size();
        keys += packet->keyFrame;
        if (i > 2) {
            tCompose.push_back(duration<double, std::milli>(t1 - t0).count());
            tEncode.push_back(duration<double, std::milli>(t2 - t1).count());
            tTotal.push_back(duration<double, std::milli>(t2 - t0).count());
        }
        if (hw) std::this_thread::sleep_until(t0 + milliseconds(17));
    }
    auto med = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    auto p95 = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() * 95 / 100]; };
    std::cout << "PASS " << (hw ? "NVENC" : "x264") << " 3840x1080 60 frames, keys=" << keys
              << " bytes=" << total << " (" << (total * 8.0 / 1e6) << " Mbps)"
              << " compose p50=" << med(tCompose) << "ms"
              << " encode p50=" << med(tEncode) << "ms"
              << " total p50=" << med(tTotal) << "ms p95=" << p95(tTotal) << "ms\n";
}
