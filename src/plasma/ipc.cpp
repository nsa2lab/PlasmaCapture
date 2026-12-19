#include "plasma/ipc.hpp"
#include "shared/trusted_path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace hyprcapture::plasma {
namespace {

bool ensurePrivateDir(const std::string& path) {
    if (path.empty() || path[0] != '/')
        return false;
    if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
        return false;
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return false;
    if ((st.st_mode & 0777) != 0700 && chmod(path.c_str(), 0700) != 0)
        return false;
    return true;
}

int connectControlSocket(const std::string& path) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un{}.sun_path))
        return -1;
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) != 0)
        return -1;

    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return -1;
        }
        pollfd pfd {fd, POLLOUT, 0};
        if (poll(&pfd, 1, 1000) <= 0) {
            close(fd);
            return -1;
        }
        int err = 0;
        socklen_t errLen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errLen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }

    ucred peer {};
    socklen_t peerLen = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peerLen) != 0 || peer.uid != geteuid()) {
        close(fd);
        return -1;
    }
    return fd;
}

std::optional<std::filesystem::path> selfExecutableDir() {
    std::array<char, PATH_MAX> buf {};
    const ssize_t n = readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0)
        return std::nullopt;
    buf[static_cast<std::size_t>(n)] = '\0';
    return std::filesystem::path(buf.data()).parent_path();
}

bool spawnDetachedDaemon(const std::string& exePath) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

    std::string arg0 = exePath;
    std::string arg1 = "daemon";
    std::array<char*, 3> argv {arg0.data(), arg1.data(), nullptr};

    pid_t pid = -1;
    const int rc = posix_spawn(&pid, exePath.c_str(), &actions, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return rc == 0;
}

} // namespace

std::string daemonRuntimeDir() {
    if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] == '/') {
        const std::string candidate = std::string(xdg) + "/plasmacapture";
        if (ensurePrivateDir(candidate))
            return candidate;
    }
    const std::string uid = std::to_string(static_cast<unsigned long long>(geteuid()));
    for (const char* base : {"/dev/shm", "/tmp"}) {
        const std::string candidate = std::string(base) + "/plasmacapture-" + uid;
        if (ensurePrivateDir(candidate))
            return candidate;
    }
    return {};
}

std::string controlSocketPath() {
    const auto dir = daemonRuntimeDir();
    return dir.empty() ? std::string{} : dir + "/control.sock";
}

std::string lockSocketPath() {
    const auto dir = daemonRuntimeDir();
    return dir.empty() ? std::string{} : dir + "/lock.sock";
}

std::string recordingSocketPath() {
    const auto dir = daemonRuntimeDir();
    return dir.empty() ? std::string{} : dir + "/recording.sock";
}

std::optional<std::string> findProgramExecutable(std::string_view name, std::string_view configuredOverride) {
    std::vector<std::string> candidates;
    if (!configuredOverride.empty())
        candidates.emplace_back(configuredOverride);

    if (name == "plasmacapture-ui" || name == "hyprcapture-ui") {
        if (const char* env = std::getenv("PLASMACAPTURE_HELPER"); env && *env)
            candidates.emplace_back(env);
        if (const char* env = std::getenv("HYPRCAPTURE_HELPER"); env && *env)
            candidates.emplace_back(env);
    }

    if (const auto selfDir = selfExecutableDir())
        candidates.push_back((*selfDir / std::string(name)).string());

    if (const char* home = std::getenv("HOME"); home && *home)
        candidates.push_back((std::filesystem::path(home) / ".local/bin" / std::string(name)).string());

    candidates.push_back("/usr/local/bin/" + std::string(name));
    candidates.push_back("/usr/bin/" + std::string(name));

    for (const auto& candidate : candidates) {
        if (const auto trusted = security::trustedExecutablePath(candidate))
            return trusted;
        // Also allow executable in the current build directory during development if owned by user
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0 &&
            (st.st_uid == geteuid() || st.st_uid == 0) && (st.st_mode & 0022) == 0) {
            std::error_code ec;
            const auto canon = std::filesystem::canonical(candidate, ec);
            if (!ec)
                return canon.string();
        }
    }
    return std::nullopt;
}

bool isDaemonRunning() {
    const int fd = connectControlSocket(controlSocketPath());
    if (fd < 0)
        return false;
    close(fd);
    return true;
}

bool ensureDaemonRunning(int waitMs, std::string* errorOut) {
    if (isDaemonRunning())
        return true;

    const auto exe = findProgramExecutable("plasmacapture");
    if (!exe) {
        if (errorOut)
            *errorOut = "plasmacapture executable not found";
        return false;
    }

    if (!spawnDetachedDaemon(*exe)) {
        if (errorOut)
            *errorOut = "failed to spawn plasmacapture daemon";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, waitMs));
    while (std::chrono::steady_clock::now() < deadline) {
        if (isDaemonRunning())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    if (errorOut)
        *errorOut = "timed out waiting for plasmacapture daemon";
    return false;
}

RpcReply sendDaemonRequest(const std::string& jsonLine, int timeoutMs, bool autoStart) {
    const auto path = controlSocketPath();
    if (path.empty())
        return {.ok = false, .error = "private runtime directory unavailable"};

    int fd = connectControlSocket(path);
    if (fd < 0 && autoStart) {
        std::string startErr;
        if (!ensureDaemonRunning(3000, &startErr))
            return {.ok = false, .error = startErr};
        fd = connectControlSocket(path);
    }
    if (fd < 0)
        return {.ok = false, .error = "plasmacapture daemon is not running"};

    struct FdGuard {
        int fd;
        ~FdGuard() {
            if (fd >= 0)
                close(fd);
        }
    } guard {fd};

    std::string wire = jsonLine;
    if (wire.empty() || wire.back() != '\n')
        wire.push_back('\n');

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(500, timeoutMs));
    std::size_t written = 0;
    while (written < wire.size()) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0)
            return {.ok = false, .error = "daemon write timed out"};
        pollfd pfd {fd, POLLOUT, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(remaining));
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return {.ok = false, .error = "daemon write timed out"};
        const ssize_t n = send(fd, wire.data() + written, wire.size() - written, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return {.ok = false, .error = "daemon write failed"};
        }
        written += static_cast<std::size_t>(n);
    }

    std::string response;
    constexpr std::size_t kMaxResponseBytes = 8 * 1024 * 1024;
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0)
            return {.ok = false, .error = "daemon response timed out"};
        pollfd pfd {fd, POLLIN, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(remaining));
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return {.ok = false, .error = "daemon response timed out"};
        std::array<char, 4096> buf {};
        const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return {.ok = false, .error = "daemon read failed"};
        }
        if (n == 0)
            break;
        if (response.size() + static_cast<std::size_t>(n) > kMaxResponseBytes)
            return {.ok = false, .error = "daemon response too large"};
        response.append(buf.data(), static_cast<std::size_t>(n));
        if (const auto nl = response.find('\n'); nl != std::string::npos) {
            response.resize(nl);
            break;
        }
    }

    if (response.empty())
        return {.ok = false, .error = "empty daemon response"};

    try {
        const auto parsed = nlohmann::json::parse(response);
        const bool ok = parsed.value("ok", false);
        const std::string err = parsed.value("error", std::string{});
        return {.ok = ok, .error = err, .payload = std::move(response)};
    } catch (...) {
        return {.ok = false, .error = "invalid daemon JSON response", .payload = std::move(response)};
    }
}

} // namespace hyprcapture::plasma
