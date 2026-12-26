// SPDX-License-Identifier: GPL-2.0-or-later
#include "Server.h"
#include "RdpConnection.h"
#include "VideoStream.h"
#include <QGuiApplication>
#include <QFile>
#include <QFont>
#include <QPainter>
#include <QTimer>

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    const QString dir = qEnvironmentVariable("KRDP_PROBE_DIR", QStringLiteral("/probe"));
    KRdp::Server server;
    server.setAddress(QHostAddress::LocalHost);
    server.setPort(39389);
    server.setTlsCertificate((dir + QStringLiteral("/test.crt")).toStdString());
    server.setTlsCertificateKey((dir + QStringLiteral("/test.key")).toStdString());
    QFile pw(dir + QStringLiteral("/token"));
    if (!pw.open(QIODevice::ReadOnly)) return 2;
    server.addUser({"test", QString::fromLatin1(pw.readAll().trimmed())});

    QImage canvas(3890, 1108, QImage::Format_RGBA8888_Premultiplied);
    QFont font(QStringLiteral("Sans"), 13);

    QObject::connect(&server, &KRdp::Server::newConnectionCreated, &app, [&canvas, font](KRdp::RdpConnection *c) {
        auto *timer = new QTimer(c);
        int tick = 0;
        QObject::connect(timer, &QTimer::timeout, c, [c, &canvas, font, tick]() mutable {
            if (c->state() != KRdp::RdpConnection::State::Streaming) return;
            canvas.fill(QColor(28, 32, 38));
            QPainter p(&canvas);
            // Left DP-1 (0,0 1970x1108): RED header + moving window + text
            p.fillRect(0, 0, 1970, 120, QColor(200, 30, 30));
            const int wx = 80 + (tick * 24) % 1200;
            p.fillRect(wx, 180, 620, 420, QColor(245, 245, 248));
            p.setPen(QColor(20, 20, 25));
            p.setFont(font);
            p.drawText(wx + 20, 240, QStringLiteral("DP-1 130% KDE Wayland - Test #%1").arg(tick));
            // Right DP-2 (1970,0 1920x1080): BLUE header + scrolling panel
            p.fillRect(1970, 0, 1920, 120, QColor(30, 50, 210));
            const int wy = 160 + (tick * 16) % 450;
            p.fillRect(2050, wy, 700, 380, QColor(22, 26, 30));
            p.setPen(QColor(220, 235, 245));
            p.drawText(2070, wy + 50, QStringLiteral("DP-2 100% Primary - Scroll #%1").arg(tick));
            p.end();

            KRdp::VideoFrame f{};
            f.size = canvas.size();
            f.screens = {QRect(0, 0, 1970, 1108), QRect(1970, 0, 1920, 1080)};
            f.raw = canvas.copy();
            c->videoStream()->queueFrame(f);
            ++tick;
        });
        timer->start(17);
    });

    if (!server.start()) return 4;
    QTimer::singleShot(90000, &app, &QCoreApplication::quit);
    return app.exec();
}
