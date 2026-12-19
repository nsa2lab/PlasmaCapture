#include "plasma/scroll_session.hpp"
#include "plasma/wayland_state.hpp"
#include "shared/audio_timeline.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace hyprcapture::plasma {
namespace {

bool rectContains(const Rect& outer, const Rect& inner) {
    return inner.x >= outer.x - 1.0 && inner.y >= outer.y - 1.0 &&
           inner.x + inner.width <= outer.x + outer.width + 1.0 &&
           inner.y + inner.height <= outer.y + outer.height + 1.0;
}

int connectControlClient(const std::string& path) {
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
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    ucred cred {};
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != geteuid()) {
        close(fd);
        return -1;
    }
    return fd;
}

} // namespace

PlasmaScrollSession::PlasmaScrollSession(WaylandState& wayland, QObject* parent)
    : QObject(parent), m_wayland(wayland) {}

PlasmaScrollSession::~PlasmaScrollSession() {
    stop();
}

bool PlasmaScrollSession::startFromRequestFile(const std::string& requestPath, std::string* errorOut) {
    stop();

    struct stat st {};
    if (lstat(requestPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) != 0 || st.st_size > 64 * 1024) {
        if (errorOut) *errorOut = "untrusted scroll request file";
        return false;
    }

    std::ifstream in(requestPath);
    if (!in.is_open()) {
        if (errorOut) *errorOut = "could not open scroll request file";
        return false;
    }

    nlohmann::json req;
    try {
        in >> req;
    } catch (...) {
        if (errorOut) *errorOut = "invalid scroll request JSON";
        return false;
    }

    const std::string socketPath = req.value("socketPath", std::string{});
    const std::string controlPath = req.value("controlPath", std::string{});
    m_windowUuid = req.value("windowAddress", std::string{});
    m_motionMetadata = req.value("motionMetadata", false);

    Rect rect {};
    if (req.contains("rect") && req["rect"].is_array() && req["rect"].size() == 4) {
        rect.x = req["rect"][0].get<double>();
        rect.y = req["rect"][1].get<double>();
        rect.width = req["rect"][2].get<double>();
        rect.height = req["rect"][3].get<double>();
    }
    if (socketPath.empty() || controlPath.empty() || !std::isfinite(rect.x) || !std::isfinite(rect.y) ||
        !std::isfinite(rect.width) || !std::isfinite(rect.height) || rect.width < 16.0 || rect.height < 16.0) {
        if (errorOut) *errorOut = "incomplete scroll request parameters";
        return false;
    }

    m_controlFd = connectControlClient(controlPath);
    if (m_controlFd < 0) {
        if (errorOut) *errorOut = "could not connect to scroll control socket";
        return false;
    }

    m_controlNotifier = std::make_unique<QSocketNotifier>(m_controlFd, QSocketNotifier::Read, this);
    connect(m_controlNotifier.get(), &QSocketNotifier::activated, this, &PlasmaScrollSession::onControlReadable);

    {
        std::lock_guard lock(m_targetMutex);
        m_targetRect = rect;
    }
    {
        std::lock_guard lock(m_motionMutex);
        m_motionTotals = {};
    }
    {
        std::lock_guard lock(m_frameMutex);
        m_lastFrame = {};
    }
    m_pendingAxes.clear();

    WindowStreamSenderConfig senderCfg;
    senderCfg.socketPath = socketPath;
    senderCfg.connectDeadline = std::chrono::milliseconds(1500);
    m_sender = std::make_unique<WindowStreamSender>(senderCfg);

    m_sequence.store(0);
    m_paused.store(false);
    m_scrollingActive.store(false);
    m_baselineSubmitted.store(false);
    m_baselineAcked.store(false);
    m_inputReady.store(false);
    m_inputFallbackElapsed.store(false);
    m_sessionOpen.store(true);
    m_croppingWindow = false;
    m_windowLogicalRect = {};

    m_heartbeatTimer = std::make_unique<QTimer>(this);
    m_heartbeatTimer->setInterval(200);
    connect(m_heartbeatTimer.get(), &QTimer::timeout, this, &PlasmaScrollSession::onHeartbeat);

    m_inputFallbackTimer = std::make_unique<QTimer>(this);
    m_inputFallbackTimer->setSingleShot(true);
    connect(m_inputFallbackTimer.get(), &QTimer::timeout, this, [this] {
        m_inputFallbackElapsed.store(true);
        flushPendingAxes();
    });

    // Warm the fixed window baseline while the editor is idle, matching HyprCapture.
    // Region scrolling starts capture lazily on the first scroll gesture because
    // the user can still resize the region before scrolling.
    if (!m_windowUuid.empty()) {
        std::string capErr;
        if (!ensureCaptureStarted(&capErr)) {
            stop(capErr.empty() ? "could not start KWin screencast" : capErr);
            if (errorOut) *errorOut = capErr.empty() ? "could not start KWin screencast" : capErr;
            return false;
        }
    }

    return true;
}

bool PlasmaScrollSession::ensureCaptureStarted(std::string* errorOut) {
    if (m_capture && m_capture->running())
        return true;

    Rect target {};
    {
        std::lock_guard lock(m_targetMutex);
        target = m_targetRect;
    }

    m_capture = std::make_unique<PipeWireCapture>();
    auto onFrame = [this](const unsigned char* rgba, int w, int h, std::int64_t tsUs) {
        handleCapturedFrame(rgba, w, h, tsUs);
    };
    auto onClosed = [this](const std::string& reason) {
        QMetaObject::invokeMethod(this, [this, reason] { stop(reason); }, Qt::QueuedConnection);
    };

    bool started = false;
    std::string capErr;
    m_croppingWindow = false;
    m_windowLogicalRect = {};

    if (!m_windowUuid.empty()) {
        if (const auto win = m_wayland.findWindow(m_windowUuid))
            m_windowLogicalRect = win->geometry;
        started = m_capture->startWindow(m_wayland, m_windowUuid, false, 30, onFrame, onClosed, &capErr);
    } else {
        // For region scrolling, if the selected region lies inside the topmost visible window,
        // stream that window directly and crop to the region so overlays never contaminate capture.
        const auto visible = m_wayland.visibleWindows();
        std::optional<PlasmaWindow> containing;
        for (auto it = visible.rbegin(); it != visible.rend(); ++it) {
            if (rectContains(it->geometry, target)) {
                containing = *it;
                break;
            }
        }
        if (containing) {
            m_croppingWindow = true;
            m_windowLogicalRect = containing->geometry;
            started = m_capture->startWindow(m_wayland, containing->uuid, false, 30, onFrame, onClosed, &capErr);
        }
        if (!started) {
            m_croppingWindow = false;
            started = m_capture->startRegion(m_wayland, target, 0.0, false, 30, onFrame, onClosed, &capErr);
        }
    }

    if (!started) {
        m_capture.reset();
        if (errorOut) *errorOut = capErr.empty() ? "could not start KWin screencast" : capErr;
        return false;
    }
    return true;
}

void PlasmaScrollSession::stop(const std::string& reason) {
    if (!m_sessionOpen.exchange(false))
        return;

    m_scrollingActive.store(false);

    if (m_heartbeatTimer) {
        m_heartbeatTimer->stop();
        m_heartbeatTimer.reset();
    }
    if (m_inputFallbackTimer) {
        m_inputFallbackTimer->stop();
        m_inputFallbackTimer.reset();
    }

    if (!reason.empty() && m_controlFd >= 0) {
        nlohmann::json ev{{"event", "stopped"}, {"reason", reason}};
        sendControlJson(ev.dump());
    }

    if (m_capture) {
        m_capture->stop();
        m_capture.reset();
    }
    if (m_sender) {
        m_sender->stop();
        m_sender.reset();
    }
    m_controlNotifier.reset();
    if (m_controlFd >= 0) {
        close(m_controlFd);
        m_controlFd = -1;
    }
    m_controlRx.clear();
    m_pendingAxes.clear();
    {
        std::lock_guard lock(m_frameMutex);
        m_lastFrame = {};
    }
}

void PlasmaScrollSession::sendControlJson(const std::string& jsonLine) {
    if (m_controlFd < 0)
        return;
    const std::string wire = jsonLine + "\n";
    (void)send(m_controlFd, wire.data(), wire.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
}

void PlasmaScrollSession::onControlReadable() {
    if (m_controlFd < 0)
        return;
    char buf[4096];
    for (;;) {
        const ssize_t n = recv(m_controlFd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            m_controlRx.append(buf, static_cast<std::size_t>(n));
            if (m_controlRx.size() > 65536) {
                stop("scroll control buffer overflow");
                return;
            }
            for (;;) {
                const auto nl = m_controlRx.find('\n');
                if (nl == std::string::npos)
                    break;
                const std::string line = m_controlRx.substr(0, nl);
                m_controlRx.erase(0, nl + 1);
                handleControlLine(line);
                if (!m_sessionOpen.load())
                    return;
            }
        } else if (n == 0) {
            stop();
            return;
        } else {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                stop();
            return;
        }
    }
}

void PlasmaScrollSession::flushPendingAxes() {
    if (!m_sessionOpen.load() || !m_scrollingActive.load() || m_paused.load())
        return;
    if (!m_baselineSubmitted.load())
        return;
    if (!m_inputReady.load() && !m_inputFallbackElapsed.load())
        return;

    while (!m_pendingAxes.empty()) {
        const auto a = m_pendingAxes.front();
        m_pendingAxes.pop_front();
        if (a.delta == 0.0 && a.discrete == 0)
            continue;

        // Qt on Wayland already applies natural-scrolling inversion to delta;
        // do NOT negate again on `inverted`.
        const double axisDelta = a.delta != 0.0 ? a.delta : (static_cast<double>(a.discrete) / 8.0);
        m_wayland.sendFakeScrollAxis(a.x, a.y, axisDelta, false);

        const std::uint64_t nowNs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, hyprcapture::audio::monotonicUs())) * 1000ULL;
        {
            std::lock_guard lock(m_motionMutex);
            const int source = a.finger ? 1 : (a.discrete != 0 ? 0 : 3);
            const double amount = source == 0 ? (static_cast<double>(a.discrete) / 120.0) : axisDelta;
            m_motionTotals.amount[source] += amount;
            m_motionTotals.travel[source] += std::abs(amount);
            if (amount != 0.0)
                m_motionTotals.lastInputNs = nowNs;
        }

        sendControlJson(nlohmann::json{{"event", "motion"}, {"delta", axisDelta}}.dump());
    }
}

void PlasmaScrollSession::handleControlLine(const std::string& line) {
    if (line.empty())
        return;
    try {
        const auto j = nlohmann::json::parse(line);
        const std::string cmd = j.value("command", std::string{});
        if (cmd == "stop") {
            stop();
        } else if (cmd == "pause") {
            m_paused.store(true);
            m_pendingAxes.clear();
        } else if (cmd == "baseline") {
            m_baselineAcked.store(true);
            flushPendingAxes();
        } else if (cmd == "input_ready") {
            m_inputReady.store(true);
            if (m_inputFallbackTimer)
                m_inputFallbackTimer->stop();
            flushPendingAxes();
        } else if (cmd == "exclude" || cmd == "tracking") {
            // Accepted for protocol compatibility with ScrollCaptureController.
        } else if (cmd == "target" && !m_scrollingActive.load() && m_windowUuid.empty() &&
                   j.contains("rect") && j["rect"].is_array() && j["rect"].size() == 4) {
            const Rect next {
                .x = j["rect"][0].get<double>(),
                .y = j["rect"][1].get<double>(),
                .width = j["rect"][2].get<double>(),
                .height = j["rect"][3].get<double>(),
            };
            if (std::isfinite(next.x) && std::isfinite(next.y) &&
                std::isfinite(next.width) && std::isfinite(next.height) &&
                next.width >= 16.0 && next.height >= 16.0) {
                std::lock_guard lock(m_targetMutex);
                m_targetRect = next;
            }
        } else if (cmd == "axis") {
            if (m_paused.load())
                return;
            const double x = j.value("x", 0.0);
            const double y = j.value("y", 0.0);
            const double delta = j.value("delta", 0.0);
            const int discrete = j.value("discrete", 0);
            const bool finger = j.value("finger", false);
            const bool inverted = j.value("inverted", false);
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(delta) || std::abs(delta) > 10000.0)
                return;

            if (delta != 0.0 || discrete != 0) {
                if (m_pendingAxes.size() >= 64)
                    m_pendingAxes.pop_front();
                m_pendingAxes.push_back(PendingAxis{x, y, delta, discrete, finger, inverted});
            }

            if (!m_scrollingActive.exchange(true)) {
                m_startedAt = std::chrono::steady_clock::now();
                std::string capErr;
                if (!ensureCaptureStarted(&capErr)) {
                    stop(capErr.empty() ? "could not start KWin screencast" : capErr);
                    return;
                }
                sendControlJson(nlohmann::json{{"event", "begin"}}.dump());
                if (m_heartbeatTimer)
                    m_heartbeatTimer->start();
                if (m_inputFallbackTimer && !m_inputReady.load())
                    m_inputFallbackTimer->start(120);
            }

            flushPendingAxes();
        }
    } catch (...) {
    }
}

bool PlasmaScrollSession::submitFramePayload(std::vector<unsigned char> payload,
                                             int                        width,
                                             int                        height,
                                             const Rect&                logicalOut,
                                             std::int64_t               monotonicUs) {
    if (!m_sender || payload.empty() || width <= 0 || height <= 0)
        return false;

    std::uint64_t captureNs = static_cast<std::uint64_t>(std::max<std::int64_t>(1, monotonicUs)) * 1000ULL;

    WindowStreamFrameMetadata meta;
    meta.sequence = ++m_sequence;
    meta.geometryEpoch = 1;
    meta.format = WINDOW_STREAM_FORMAT_STRAIGHT_RGBA_TOP_DOWN;
    meta.pixelWidth = static_cast<std::uint32_t>(width);
    meta.pixelHeight = static_cast<std::uint32_t>(height);
    meta.stride = static_cast<std::uint32_t>(width) * 4u;
    meta.payloadBytes = payload.size();
    meta.logicalX = logicalOut.x;
    meta.logicalY = logicalOut.y;
    meta.logicalWidth = logicalOut.width > 0.0 ? logicalOut.width : static_cast<double>(width);
    meta.logicalHeight = logicalOut.height > 0.0 ? logicalOut.height : static_cast<double>(height);

    if (m_motionMetadata) {
        std::lock_guard lock(m_motionMutex);
        ScrollMotionSnapshot snapshot = m_motionTotals;
        if (snapshot.lastInputNs > captureNs)
            captureNs = snapshot.lastInputNs;
        meta.scrollMotion = snapshot;
    }
    meta.captureMonotonicNs = captureNs;

    return m_sender->submit(meta, std::move(payload));
}

void PlasmaScrollSession::handleCapturedFrame(const unsigned char* rgba, int width, int height, std::int64_t monotonicUs) {
    if (!m_sessionOpen.load() || m_paused.load() || !m_sender || !rgba || width <= 0 || height <= 0)
        return;

    Rect target {};
    {
        std::lock_guard lock(m_targetMutex);
        target = m_targetRect;
    }

    int outW = width;
    int outH = height;
    std::vector<unsigned char> payload;
    Rect logicalOut = target;

    if (m_croppingWindow && m_windowLogicalRect.width > 0.0 && m_windowLogicalRect.height > 0.0) {
        const double sx = static_cast<double>(width) / m_windowLogicalRect.width;
        const double sy = static_cast<double>(height) / m_windowLogicalRect.height;
        const int cx = std::clamp(static_cast<int>(std::lround((target.x - m_windowLogicalRect.x) * sx)), 0, width - 1);
        const int cy = std::clamp(static_cast<int>(std::lround((target.y - m_windowLogicalRect.y) * sy)), 0, height - 1);
        const int cw = std::clamp(static_cast<int>(std::lround(target.width * sx)), 1, width - cx);
        const int ch = std::clamp(static_cast<int>(std::lround(target.height * sy)), 1, height - cy);
        outW = cw;
        outH = ch;
        payload.resize(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH) * 4);
        for (int row = 0; row < outH; ++row) {
            std::memcpy(payload.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(outW) * 4,
                        rgba + (static_cast<std::size_t>(cy + row) * static_cast<std::size_t>(width) + static_cast<std::size_t>(cx)) * 4,
                        static_cast<std::size_t>(outW) * 4);
        }
    } else {
        payload.assign(rgba, rgba + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
        if (!m_windowUuid.empty() && m_windowLogicalRect.width > 0.0 && m_windowLogicalRect.height > 0.0)
            logicalOut = m_windowLogicalRect;
    }

    const bool activeNow = m_scrollingActive.load();
    const bool alreadyHaveBaseline = m_baselineSubmitted.load();

    // Always retain the latest frame for idle heartbeats (KWin screencast is damage-driven).
    {
        std::lock_guard lock(m_frameMutex);
        m_lastFrame.pixels = payload;
        m_lastFrame.width = outW;
        m_lastFrame.height = outH;
        m_lastFrame.logicalRect = logicalOut;
    }

    // While armed (before the user scrolls), submit only ONE warm baseline frame.
    if (!activeNow && alreadyHaveBaseline)
        return;

    if (submitFramePayload(std::move(payload), outW, outH, logicalOut, monotonicUs)) {
        {
            std::lock_guard lock(m_frameMutex);
            m_lastFrame.lastSubmitUs = monotonicUs;
        }
        if (!m_baselineSubmitted.exchange(true)) {
            QMetaObject::invokeMethod(this, [this] {
                flushPendingAxes();
            }, Qt::QueuedConnection);
        }
    }
}

void PlasmaScrollSession::onHeartbeat() {
    if (!m_sessionOpen.load() || !m_scrollingActive.load() || m_paused.load())
        return;

    if (m_sender && m_sender->state() == WindowStreamSenderState::Disconnected) {
        stop();
        return;
    }

    if (std::chrono::steady_clock::now() - m_startedAt > std::chrono::minutes(5)) {
        m_paused.store(true);
        sendControlJson(nlohmann::json{{"event", "stopped"}, {"reason", "Target or display changed; finish or cancel"}}.dump());
        return;
    }

    if (!m_windowUuid.empty() && !m_wayland.findWindow(m_windowUuid)) {
        m_paused.store(true);
        sendControlJson(nlohmann::json{{"event", "stopped"}, {"reason", "Target closed; finish or cancel"}}.dump());
        return;
    }

    // KWin PipeWire screencast is damage-driven: re-submit the latest frame when idle
    // so ScrollStitcher observes consecutive Unchanged frames (restoring annotations)
    // and ScrollCaptureController's watchdog never fires during a reading pause.
    const std::int64_t nowUs = hyprcapture::audio::monotonicUs();
    std::vector<unsigned char> copy;
    int width = 0;
    int height = 0;
    Rect logicalOut {};
    {
        std::lock_guard lock(m_frameMutex);
        if (m_lastFrame.pixels.empty() || (nowUs - m_lastFrame.lastSubmitUs) < 180'000)
            return;
        copy = m_lastFrame.pixels;
        width = m_lastFrame.width;
        height = m_lastFrame.height;
        logicalOut = m_lastFrame.logicalRect;
        m_lastFrame.lastSubmitUs = nowUs;
    }

    if (submitFramePayload(std::move(copy), width, height, logicalOut, nowUs)) {
        if (!m_baselineSubmitted.exchange(true))
            flushPendingAxes();
    }
}

} // namespace hyprcapture::plasma
