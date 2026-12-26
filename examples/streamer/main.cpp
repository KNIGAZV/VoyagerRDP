// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

#include <QCommandLineParser>
#include <QDebug>
#include <QFile>
#include <QGuiApplication>
#include <QSocketNotifier>
#include <QTimer>
#include <QUrl>

#include "PortalSession.h"
#include "VideoStream.h"

using namespace Qt::StringLiterals;

namespace
{
int s_sigFd[2] = {-1, -1};

void signalHandler(int)
{
    char b = 1;
    const auto ignored = ::write(s_sigFd[0], &b, sizeof(b));
    Q_UNUSED(ignored);
}
}

int main(int argc, char **argv)
{
    QGuiApplication application{argc, argv};

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOptions({
        {u"quit-after"_s, u"Quit after running for this amount of seconds"_s, u"seconds"_s},
        {u"monitor"_s, u"Index of the monitor to display."_s, u"monitor"_s, u"-1"_s},
        {u"quality"_s, u"Encoding quality of the stream, from 0 (lowest) to 100 (highest)"_s, u"quality"_s},
    });
    parser.process(application);

    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, s_sigFd) != 0) {
        qWarning() << "Failed creating signal socketpair";
        return 1;
    }

    QSocketNotifier sigNotifier(s_sigFd[1], QSocketNotifier::Read, &application);
    QObject::connect(&sigNotifier, &QSocketNotifier::activated, &application, [&sigNotifier, &application]() {
        sigNotifier.setEnabled(false);
        char tmp = 0;
        const auto ignored = ::read(s_sigFd[1], &tmp, sizeof(tmp));
        Q_UNUSED(ignored);
        application.quit();
        sigNotifier.setEnabled(true);
    });

    struct sigaction sa{};
    sa.sa_handler = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGUSR1, &sa, nullptr);

    KRdp::PortalSession session;
    session.requestStreamingEnable(&application);
    session.setActiveStream(parser.value(u"monitor"_s).toInt());
    if (parser.isSet(u"quality"_s)) {
        bool ok = false;
        const int q = parser.value(u"quality"_s).toInt(&ok);
        if (!ok || q < 0 || q > 100) {
            qCritical() << "Invalid --quality value (expected integer 0..100):" << parser.value(u"quality"_s);
            ::close(s_sigFd[0]);
            ::close(s_sigFd[1]);
            return 2;
        }
        session.setVideoQuality(static_cast<ushort>(q));
    }

    int quitAfterSec = -1;
    if (parser.isSet(u"quit-after"_s)) {
        bool ok = false;
        quitAfterSec = parser.value(u"quit-after"_s).toInt(&ok);
        if (!ok || quitAfterSec <= 0) {
            qCritical() << "Invalid --quit-after value (expected positive integer seconds):" << parser.value(u"quit-after"_s);
            ::close(s_sigFd[0]);
            ::close(s_sigFd[1]);
            return 2;
        }
    }

    QFile file{u"stream.raw"_s};
    if (!file.open(QFile::WriteOnly)) {
        qDebug() << "Failed opening stream.raw";
        ::close(s_sigFd[0]);
        ::close(s_sigFd[1]);
        return -1;
    }

    QObject::connect(&session, &KRdp::PortalSession::frameReceived, &session, [&file](const KRdp::VideoFrame &frame) {
        file.write(frame.data);
    });

    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, &application, &QCoreApplication::quit);
    if (quitAfterSec > 0) {
        QObject::connect(&session, &KRdp::PortalSession::started, &timer, qOverload<>(&QTimer::start));
        timer.setInterval(quitAfterSec * 1000);
    }

    session.start();
    auto result = application.exec();

    file.close();
    ::close(s_sigFd[0]);
    ::close(s_sigFd[1]);

    return result;
}
