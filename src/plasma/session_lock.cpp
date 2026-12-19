#include "plasma/session_lock.hpp"
#include "plasma/ipc.hpp"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace hyprcapture::plasma {
namespace {

std::string randomHexToken() {
    std::random_device rd;
    std::mt19937_64 gen((static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()));
    std::ostringstream oss;
    oss << std::hex << gen() << gen();
    return oss.str();
}

} // namespace

SessionLockServer::SessionLockServer(QObject* parent) : QObject(parent) {
    rotateGeneration();
}

SessionLockServer::~SessionLockServer() {
    stop();
}

void SessionLockServer::rotateGeneration() {
    m_generation = randomHexToken();
}

bool SessionLockServer::start(std::string* errorOut) {
    stop();

    m_socketPath = lockSocketPath();
    if (m_socketPath.empty() || m_socketPath.size() >= sizeof(sockaddr_un{}.sun_path)) {
        if (errorOut) *errorOut = "invalid lock socket path";
        return false;
    }

    unlink(m_socketPath.c_str());

    m_listenFd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (m_listenFd < 0) {
        if (errorOut) *errorOut = "could not create lock socket";
        return false;
    }

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, m_socketPath.c_str(), m_socketPath.size() + 1);

    if (bind(m_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        chmod(m_socketPath.c_str(), 0600) != 0 ||
        listen(m_listenFd, 32) != 0) {
        if (errorOut) *errorOut = "could not bind lock socket";
        close(m_listenFd);
        m_listenFd = -1;
        unlink(m_socketPath.c_str());
        return false;
    }

    m_notifier = std::make_unique<QSocketNotifier>(m_listenFd, QSocketNotifier::Read, this);
    connect(m_notifier.get(), &QSocketNotifier::activated, this, &SessionLockServer::onAcceptClient);

    auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        // Query initial screen-lock state from KDE ScreenSaver service.
        QDBusMessage query = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("GetActive"));
        const QDBusReply<bool> reply = bus.call(query, QDBus::Block, 1000);
        if (reply.isValid())
            m_locked = reply.value();

        bus.connect(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("ActiveChanged"),
            this,
            SLOT(onScreenSaverActiveChanged(bool)));
    }

    return true;
}

void SessionLockServer::stop() {
    m_notifier.reset();
    disconnectAllClients(false);
    if (m_listenFd >= 0) {
        close(m_listenFd);
        m_listenFd = -1;
    }
    if (!m_socketPath.empty()) {
        unlink(m_socketPath.c_str());
        m_socketPath.clear();
    }
}

void SessionLockServer::onScreenSaverActiveChanged(bool active) {
    if (m_locked == active)
        return;
    m_locked = active;
    if (m_locked) {
        disconnectAllClients(true);
        rotateGeneration();
    } else {
        rotateGeneration();
    }
    Q_EMIT lockStateChanged(m_locked);
}

void SessionLockServer::onAcceptClient() {
    for (;;) {
        const int fd = accept4(m_listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        ucred cred {};
        socklen_t len = sizeof(cred);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != geteuid()) {
            close(fd);
            continue;
        }
        if (m_locked) {
            const char msg[] = "locked";
            (void)send(fd, msg, sizeof(msg) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
            close(fd);
            continue;
        }
        const std::string greeting = "unlocked:" + m_generation;
        if (send(fd, greeting.data(), greeting.size(), MSG_NOSIGNAL | MSG_DONTWAIT) != static_cast<ssize_t>(greeting.size())) {
            close(fd);
            continue;
        }
        // Prune any already-closed clients to keep vector bounded.
        std::erase_if(m_clients, [](int clientFd) {
            char probe = 0;
            const ssize_t n = recv(clientFd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                close(clientFd);
                return true;
            }
            return false;
        });
        m_clients.push_back(fd);
    }
}

void SessionLockServer::disconnectAllClients(bool notifyLocked) {
    for (int fd : m_clients) {
        if (notifyLocked) {
            const char msg[] = "locked";
            (void)send(fd, msg, sizeof(msg) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        }
        close(fd);
    }
    m_clients.clear();
}

} // namespace hyprcapture::plasma
