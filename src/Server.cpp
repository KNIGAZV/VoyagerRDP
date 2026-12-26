// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "Server.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <system_error>
#include <vector>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QPointer>

#include <freerdp/channels/channels.h>
#include <freerdp/freerdp.h>
#include <winpr/ssl.h>

#include "RdpConnection.h"

#include "krdp_logging.h"

using namespace KRdp;

class KRDP_NO_EXPORT Server::Private
{
public:
    mutable std::mutex sessionsMutex;
    std::vector<std::unique_ptr<RdpConnection>> sessions;
    rdp_settings *settings = nullptr;

    QHostAddress address = QHostAddress::LocalHost;
    quint16 port = 3389;

    mutable std::mutex usersMutex;
    QList<User> users;
    std::atomic<bool> usePamAuthentication{false};

    std::filesystem::path tlsCertificate;
    std::filesystem::path tlsCertificateKey;
};

Server::Server(QObject *parent)
    : QTcpServer(parent)
    , d(std::make_unique<Private>())
{
    winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT);
    WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi());
}

Server::~Server()
{
    stop();
}

bool Server::start()
{
    std::error_code certEc;
    std::error_code keyEc;
    if (!std::filesystem::exists(d->tlsCertificate, certEc) || certEc || !std::filesystem::exists(d->tlsCertificateKey, keyEc) || keyEc) {
        qCCritical(KRDP).nospace() << "A valid TLS certificate (" << QString::fromStdString(d->tlsCertificate.filename().string()) << ") and key ("
                                   << QString::fromStdString(d->tlsCertificateKey.filename().string()) << ") is required for the server to run!";
        return false;
    }

    if (!listen(d->address, d->port)) {
        // NOTE: We cannot use QTcpServer methods to get the server address and port because it won't initialize them if listen fails.
        qCCritical(KRDP) << "Unable to listen for connections on" << d->address << d->port;
        return false;
    }

    // FreeRDP3 tries to use a global instance of the settings object when
    // initializing a new peer. However, it seems to fail at actually creating a
    // global default instance. So create one here and use that.
    d->settings = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
    if (!d->settings) {
        qCCritical(KRDP) << "Failed to create FreeRDP settings";
        close();
        return false;
    }

    qCDebug(KRDP) << "Listening for connections on" << serverAddress() << serverPort();
    return true;
}

void Server::stop()
{
    close();

    std::vector<std::unique_ptr<RdpConnection>> sessionsToClose;
    {
        std::lock_guard lock(d->sessionsMutex);
        sessionsToClose.swap(d->sessions);
    }
    for (auto &session : sessionsToClose) {
        if (session) {
            session->close();
        }
    }
    sessionsToClose.clear();

    if (d->settings) {
        freerdp_settings_free(d->settings);
        d->settings = nullptr;
    }
}

QHostAddress Server::address() const
{
    return d->address;
}

void Server::setAddress(const QHostAddress &newAddress)
{
    if (newAddress == d->address) {
        return;
    }

    d->address = newAddress;
}

quint16 Server::port() const
{
    return d->port;
}

void Server::setPort(quint16 newPort)
{
    if (newPort == d->port) {
        return;
    }

    d->port = newPort;
}

QList<User> KRdp::Server::users() const
{
    std::lock_guard lock(d->usersMutex);
    return d->users;
}

void KRdp::Server::setUsers(const QList<User> &users)
{
    std::lock_guard lock(d->usersMutex);
    d->users = users;
}

void KRdp::Server::addUser(const User &user)
{
    std::lock_guard lock(d->usersMutex);
    d->users.append(user);
}

bool Server::usePAMAuthentication() const
{
    return d->usePamAuthentication.load();
}

void Server::setUsePAMAuthentication(bool usePAM)
{
    d->usePamAuthentication.store(usePAM);
}

std::filesystem::path Server::tlsCertificate() const
{
    return d->tlsCertificate;
}

void Server::setTlsCertificate(const std::filesystem::path &newTlsCertificate)
{
    if (newTlsCertificate == d->tlsCertificate) {
        return;
    }

    d->tlsCertificate = newTlsCertificate;
}

std::filesystem::path Server::tlsCertificateKey() const
{
    return d->tlsCertificateKey;
}

void Server::setTlsCertificateKey(const std::filesystem::path &newTlsCertificateKey)
{
    if (newTlsCertificateKey == d->tlsCertificateKey) {
        return;
    }

    d->tlsCertificateKey = newTlsCertificateKey;
}

void Server::incomingConnection(qintptr handle)
{
    int maxConnections = 16;
    bool ok = false;
    const int envMax = qEnvironmentVariableIntValue("KRDP_MAX_CONNECTIONS", &ok);
    if (ok && envMax > 0) {
        maxConnections = envMax;
    }
    {
        std::lock_guard lock(d->sessionsMutex);
        if (static_cast<int>(d->sessions.size()) >= maxConnections) {
            qCWarning(KRDP) << "Connection limit reached (" << maxConnections << "), rejecting incoming socket";
            ::close(int(handle));
            return;
        }
    }

    int one = 1;
    int keepIdle = 15, keepIntvl = 5, keepCnt = 3;
    setsockopt(int(handle), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(int(handle), SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(int(handle), IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(keepIdle));
    setsockopt(int(handle), IPPROTO_TCP, TCP_KEEPINTVL, &keepIntvl, sizeof(keepIntvl));
    setsockopt(int(handle), IPPROTO_TCP, TCP_KEEPCNT, &keepCnt, sizeof(keepCnt));

    auto session = std::make_unique<RdpConnection>(this, handle);
    auto sessionPtr = session.get();
    // Queue the cleanup so a session that reports Closed from inside its own
    // signal emission (for example during initialize()) is not destroyed
    // while it is still on the stack.
    connect(sessionPtr, &RdpConnection::stateChanged, this, [this, sessionPtr](RdpConnection::State state) {
        if (state == RdpConnection::State::Closed) {
            std::unique_ptr<RdpConnection> removed;
            {
                std::lock_guard lock(d->sessionsMutex);
                auto itr = std::find_if(d->sessions.begin(), d->sessions.end(), [sessionPtr](auto &session) {
                    return session.get() == sessionPtr;
                });
                if (itr != d->sessions.end()) {
                    removed = std::move(*itr);
                    d->sessions.erase(itr);
                }
            }
            if (removed) {
                removed->close();
            }
        }
    }, Qt::QueuedConnection);
    {
        std::lock_guard lock(d->sessionsMutex);
        d->sessions.push_back(std::move(session));
    }
    Q_EMIT newConnectionCreated(sessionPtr);
}

bool Server::hasActiveSession(const RdpConnection *exclude) const
{
    std::lock_guard lock(d->sessionsMutex);
    for (const auto &session : d->sessions) {
        if (session && session.get() != exclude && session->isAuthenticated() && session->state() != RdpConnection::State::Closed) {
            return true;
        }
    }
    return false;
}

void Server::disconnectOtherSessions(RdpConnection *keep)
{
    std::vector<QPointer<RdpConnection>> targets;
    {
        std::lock_guard lock(d->sessionsMutex);
        for (auto &session : d->sessions) {
            if (session && session.get() != keep && session->state() != RdpConnection::State::Closed) {
                targets.emplace_back(session.get());
            }
        }
    }
    int kicked = 0;
    for (const auto &session : targets) {
        if (session && session->state() != RdpConnection::State::Closed) {
            session->close(RdpConnection::CloseReason::ReplacedByNewConnection);
            ++kicked;
        }
    }
    if (kicked > 0) {
        qCInfo(KRDP) << "KRDP_SINGLE_CLIENT_VIRTUAL: disconnected" << kicked << "previous session(s) on new client login";
    }
}

rdp_settings *Server::rdpSettings() const
{
    return d->settings;
}

#include "moc_Server.cpp"
