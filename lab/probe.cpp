// SPDX-License-Identifier: GPL-2.0-or-later
#include "Server.h"
#include "RdpConnection.h"
#include "VideoStream.h"
#include <QGuiApplication>
#include <QFile>
#include <QTimer>
#include <QPainter>
int main(int argc, char **argv) {
    QGuiApplication app(argc,argv);
    KRdp::Server server;
    server.setAddress(QHostAddress::LocalHost);
    server.setPort(39389);
    server.setTlsCertificate("/probe/test.crt");
    server.setTlsCertificateKey("/probe/test.key");
    QFile pw("/probe/token");
    if (!pw.open(QIODevice::ReadOnly)) return 2;
    server.addUser({"test",QString::fromLatin1(pw.readAll().trimmed())});
    KRdp::VideoFrame f{};
    f.size = QSize(3890,1108);
    f.screens = {QRect(0,0,1970,1108),QRect(1970,0,1920,1080)};
    f.raw = QImage(f.size,QImage::Format_RGB32);
    f.raw.fill(Qt::black);
    {
        QPainter paint(&f.raw);
        paint.fillRect(f.screens[0],Qt::red);
        paint.fillRect(f.screens[1],Qt::blue);
    }
    QObject::connect(&server,&KRdp::Server::newConnectionCreated,&app,[f](KRdp::RdpConnection *c){
        auto timer = new QTimer(c);
        QObject::connect(timer,&QTimer::timeout,c,[c,f]{
            if (c->state()==KRdp::RdpConnection::State::Streaming && c->videoStream()) c->videoStream()->queueFrame(f);
        });
        timer->start(100);
    });
    if (!server.start()) return 4;
    QTimer::singleShot(90000,&app,&QCoreApplication::quit);
    return app.exec();
}
