// SPDX-License-Identifier: GPL-2.0-or-later
#include "AudioStream.h"
#include "RdpConnection.h"
#include "Server.h"
#include "VideoStream.h"

#include <QFile>
#include <QGuiApplication>
#include <QPainter>
#include <QTimer>

#include <cmath>
#include <cstdint>
#include <vector>

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    KRdp::Server server;
    server.setAddress(QHostAddress::LocalHost);
    server.setPort(39390);
    server.setTlsCertificate("/probe/test.crt");
    server.setTlsCertificateKey("/probe/test.key");
    QFile pw("/probe/token");
    if (!pw.open(QIODevice::ReadOnly)) {
        return 2;
    }
    server.addUser({"test", QString::fromLatin1(pw.readAll().trimmed())});

    KRdp::VideoFrame f{};
    f.size = QSize(800, 600);
    f.screens = {QRect(0, 0, 800, 600)};
    f.raw = QImage(f.size, QImage::Format_RGB32);
    f.raw.fill(Qt::darkBlue);

    QObject::connect(&server, &KRdp::Server::newConnectionCreated, &app, [f](KRdp::RdpConnection *c) {
        auto *timer = new QTimer(c);
        auto phase = std::make_shared<double>(0.0);
        auto logged = std::make_shared<bool>(false);
        QObject::connect(timer, &QTimer::timeout, c, [c, f, phase, logged]() {
            if (c->state() != KRdp::RdpConnection::State::Streaming) {
                return;
            }
            c->videoStream()->queueFrame(f);
            auto *audio = c->audioStream();
            if (!audio || !audio->isActive()) {
                return;
            }
            const auto fmt = audio->selectedFormat();
            const size_t nframes = fmt.nSamplesPerSec / 50; // 20 ms
            std::vector<int16_t> pcm(nframes * fmt.nChannels);
            const double step = 2.0 * M_PI * 440.0 / double(fmt.nSamplesPerSec);
            for (size_t i = 0; i < nframes; ++i) {
                const auto sample = static_cast<int16_t>(std::sin(*phase) * 12000.0);
                *phase += step;
                for (UINT16 ch = 0; ch < fmt.nChannels; ++ch) {
                    pcm[i * fmt.nChannels + ch] = sample;
                }
            }
            static uint16_t ts = 0;
            ts = static_cast<uint16_t>(ts + 20);
            audio->enqueuePcmFrames(pcm.data(), nframes);
            if (!*logged && audio->bytesSent() >= 16000) {
                *logged = true;
                qInfo("AUDIO_PROBE_OK rate=%u ch=%u bytes=%llu",
                      fmt.nSamplesPerSec,
                      fmt.nChannels,
                      static_cast<unsigned long long>(audio->bytesSent()));
            }
        });
        timer->start(20);
    });

    if (!server.start()) {
        return 4;
    }
    QTimer::singleShot(30000, &app, &QCoreApplication::quit);
    return app.exec();
}
