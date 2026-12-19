#include "plasma/daemon.hpp"
#include "plasma/ipc.hpp"
#include "shared/process_environment.hpp"
#include "shared/shot_channel.hpp"
#include "shared/shot_options.hpp"
#include "shared/thumbnail_config.hpp"
#include "shared/translate_engine.hpp"

#include <nlohmann/json.hpp>

#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
#include <KSystemClipboard>
#endif

#include <QBuffer>
#include <QClipboard>
#include <QColor>
#include <QColorSpace>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QCursor>
#include <QDBusConnection>
#include <QEventLoop>
#include <QGuiApplication>
#include <QImageWriter>
#include <QMimeData>
#include <QPainter>
#include <QScreen>
#include <QUrl>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace hyprcapture::plasma {
namespace {

std::string boolArg(bool v) { return v ? "1" : "0"; }

bool rectsIntersect(const Rect& a, const Rect& b) {
    return a.x < b.x + b.width && a.x + a.width > b.x &&
           a.y < b.y + b.height && a.y + a.height > b.y;
}

std::vector<std::string> buildUiEnvironment(const std::string& lockGen) {
    std::vector<std::string> env;
    env.push_back("PATH=/usr/local/bin:/usr/bin:/bin");
    env.push_back("HYPRCAPTURE_LOCK_GENERATION=" + lockGen);
    for (char** item = environ; item && *item; ++item) {
        const std::string entry(*item);
        const auto sep = entry.find('=');
        if (sep == std::string::npos)
            continue;
        const auto name = std::string_view(entry).substr(0, sep);
        if (name != "HYPRCAPTURE_LOCK_GENERATION" && desktopEnvironmentNameAllowed(name))
            env.push_back(entry);
    }
    return env;
}

bool writePrivateFile(const std::filesystem::path& path, std::string_view content) {
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        mkdir(parent.c_str(), 0700);
        chmod(parent.c_str(), 0700);
    }
    const auto tmp = path.string() + ".tmp";
    unlink(tmp.c_str());
    const int fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;

    std::size_t off = 0;
    bool ok = true;
    while (off < content.size()) {
        const ssize_t n = write(fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    close(fd);
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

void removeDirRecursiveSafe(const std::string& dirPath) {
    if (dirPath.empty())
        return;
    const std::string root = ScreenShot2Client::artifactRuntimeRoot();
    if (root.empty() || !dirPath.starts_with(root + "/"))
        return;
    std::error_code ec;
    std::filesystem::remove_all(dirPath, ec);
}

constexpr std::size_t kMaxDaemonClipboardBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxDaemonClipboardTextBytes = 4ULL * 1024ULL * 1024ULL;

bool isInsideArtifactRoot(const std::filesystem::path& canonicalPath) {
    const std::string root = ScreenShot2Client::artifactRuntimeRoot();
    if (root.empty())
        return false;
    std::error_code ec;
    const auto canonRoot = std::filesystem::canonical(root, ec);
    if (ec)
        return false;
    const std::string p = canonicalPath.string();
    const std::string r = canonRoot.string();
    return p.starts_with(r + "/");
}

std::optional<QByteArray> readTrustedClipboardFile(const std::string& path, bool requirePrivateRoot, std::string* errorOut) {
    if (path.empty()) {
        if (errorOut) *errorOut = "empty clipboard file path";
        return std::nullopt;
    }
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    if (ec) {
        if (errorOut) *errorOut = "clipboard file not found";
        return std::nullopt;
    }
    if (requirePrivateRoot && !isInsideArtifactRoot(canon)) {
        if (errorOut) *errorOut = "clipboard file outside private runtime directory";
        return std::nullopt;
    }
    struct stat st {};
    if (lstat(canon.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        if (errorOut) *errorOut = "untrusted clipboard file";
        return std::nullopt;
    }
    if (requirePrivateRoot && (st.st_mode & 0077) != 0) {
        if (errorOut) *errorOut = "clipboard temp file permissions too broad";
        return std::nullopt;
    }
    if (st.st_size < 0 || static_cast<std::size_t>(st.st_size) > kMaxDaemonClipboardBytes) {
        if (errorOut) *errorOut = "clipboard file exceeds size limit";
        return std::nullopt;
    }
    std::ifstream in(canon, std::ios::binary);
    if (!in.is_open()) {
        if (errorOut) *errorOut = "could not open clipboard file";
        return std::nullopt;
    }
    QByteArray data;
    data.resize(static_cast<qsizetype>(st.st_size));
    if (st.st_size > 0 && !in.read(data.data(), st.st_size)) {
        if (errorOut) *errorOut = "could not read clipboard file";
        return std::nullopt;
    }
    return data;
}

std::optional<std::string> writePrivateClipboardTemp(const QByteArray& bytes, const std::string& suffix) {
    static std::atomic_uint64_t counter {0};
    const std::string root = ScreenShot2Client::artifactRuntimeRoot();
    if (root.empty())
        return std::nullopt;
    const std::string path = root + "/daemon-clip-" + std::to_string(getpid()) + "-" +
                             std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + suffix;
    if (!writePrivateFile(path, std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size()))))
        return std::nullopt;
    return path;
}

QByteArray encodePngBytes(const QImage& image) {
    if (image.isNull())
        return {};
    QByteArray out;
    QBuffer buf(&out);
    if (!buf.open(QIODevice::WriteOnly))
        return {};
    QImageWriter writer(&buf, "PNG");
    writer.setQuality(75);
    if (!writer.write(image))
        return {};
    return out;
}

CapturedImage buildCursorArtifact(const CapturedImage& withoutCursor, const CapturedImage& withCursor) {
    if (withoutCursor.image.isNull() || withCursor.image.isNull() ||
        withoutCursor.image.size() != withCursor.image.size() ||
        withoutCursor.isHdr != withCursor.isHdr)
        return {};

    const int w = withCursor.image.width();
    const int h = withCursor.image.height();
    const int bpp = withCursor.isHdr ? 8 : 4;

    int minX = w, minY = h, maxX = -1, maxY = -1;
    for (int y = 0; y < h; ++y) {
        const auto* a = withoutCursor.image.constScanLine(y);
        const auto* b = withCursor.image.constScanLine(y);
        if (std::memcmp(a, b, static_cast<std::size_t>(w) * static_cast<std::size_t>(bpp)) == 0)
            continue;
        for (int x = 0; x < w; ++x) {
            if (std::memcmp(a + x * bpp, b + x * bpp, static_cast<std::size_t>(bpp)) != 0) {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
        }
    }
    if (maxX < minX || maxY < minY)
        return {};

    // A hardware/software pointer (even at 4x HiDPI) fits well within 256x256.
    // If a larger area changed between the two ScreenShot2 calls (e.g. active video),
    // return the full withCursor frame so desktop captures still get the pointer, while
    // windowResultRenderer detects opaque cursor layers and avoids overwriting windows.
    constexpr int kMaxCursorBox = 256;
    if ((maxX - minX + 1) > kMaxCursorBox || (maxY - minY + 1) > kMaxCursorBox)
        return withCursor;

    QImage delta(w, h, withCursor.image.format());
    delta.fill(Qt::transparent);
    delta.setColorSpace(withCursor.image.colorSpace());
    for (int y = minY; y <= maxY; ++y) {
        const auto* a = withoutCursor.image.constScanLine(y);
        const auto* b = withCursor.image.constScanLine(y);
        auto* d = delta.scanLine(y);
        for (int x = minX; x <= maxX; ++x) {
            if (std::memcmp(a + x * bpp, b + x * bpp, static_cast<std::size_t>(bpp)) != 0)
                std::memcpy(d + x * bpp, b + x * bpp, static_cast<std::size_t>(bpp));
        }
    }
    return CapturedImage{
        .image = std::move(delta),
        .isHdr = withCursor.isHdr,
        .scale = withCursor.scale,
        .error = {},
    };
}

std::vector<std::string> buildUiArgs(const std::string&     helperPath,
                                     const CaptureDefaults& d,
                                     bool                   quick,
                                     bool                   recordMode,
                                     bool                   recordActive,
                                     bool                   shotMode,
                                     bool                   ocrCapture,
                                     bool                   ocrLiveText,
                                     bool                   ocrTranslate) {
    const auto thumb = normalizedThumbnailDefaults(d);
    std::vector<std::string> args = {
        helperPath,
        "--session-json-stdin",
        "--mode", toString(d.mode),
        "--fullscreen-scope", toString(d.fullscreenScope),
        "--overlay-scope", toString(d.overlayScope),
        "--window-background", toString(d.windowBackground),
        "--window-border", toString(d.windowBorder),
        "--window-shadow", toString(d.windowShadow),
        "--notification-backend", "system",
        "--save", boolArg(d.save),
        "--clipboard", boolArg(d.clipboard),
        "--thumbnail", boolArg(d.showThumbnail),
        "--screenshot-notification", boolArg(d.screenshotNotification),
        "--include-cursor", boolArg(d.includeCursor),
        "--remember-settings", boolArg(d.rememberSettings),
        "--confirm-before-capture", boolArg(d.confirmBeforeCapture),
        "--in-place-edit-toolbar", boolArg(d.inPlaceEditToolbar),
        "--language", d.language,
        "--fushion-mode", boolArg(d.fushionMode),
        "--capture-fullscreen-clients-as-monitor", boolArg(d.captureFullscreenClientsAsMonitor),
        "--dynamic-window-metadata", boolArg(d.dynamicWindowMetadata),
        "--window-wheel-scroll", boolArg(d.windowWheelScroll),
        "--window-wheel-scope", toString(d.windowWheelScope),
        "--fullscreen-preview-rounding", d.fullscreenPreviewRounding,
        "--save-dir", d.saveDir,
        "--screenshot-format", d.screenshotFormat,
        "--show-hdr-control", boolArg(d.showHdrControl),
        "--hdr-save-sdr", boolArg(d.hdrSaveSdr),
        "--hdr-drag-format", d.hdrDragFormat,
        "--hdr-clipboard-format", d.hdrClipboardFormat,
        "--filename-template", d.filenameTemplate,
        "--notification-title-template", d.notificationTitleTemplate,
        "--notification-body-template", d.notificationBodyTemplate,
        "--record-save-dir", d.recordSaveDir,
        "--record-filename-template", d.recordFilenameTemplate,
        "--record-format", d.recordFormat,
        "--record-transparent-format", d.recordTransparentFormat,
        "--record-audio", toString(d.recordAudio),
        "--record-audio-echo-cancellation", std::to_string(d.recordAudioEchoCancellation),
        "--record-audio-echo-backend", d.recordAudioEchoBackend,
        "--record-audio-mix", d.recordAudioMix,
        "--record-audio-system-gain", std::to_string(d.recordAudioSystemGain),
        "--record-audio-mic-gain", std::to_string(d.recordAudioMicGain),
        "--record-audio-output", d.recordAudioOutput,
        "--record-audio-input", d.recordAudioInput,
        "--record-codec", d.recordCodec,
        "--record-transparent-codec", d.recordTransparentCodec,
        "--record-solid-alpha", boolArg(d.recordSolidAlpha),
        "--record-preset", d.recordPreset,
        "--record-gsr-flags", d.recordGsrFlags,
        "--record-window-backend", toString(d.recordWindowBackend),
        "--record-fps", std::to_string(d.recordFps),
        "--record-fps-options", d.recordFpsOptions,
        "--record-window-fps-limit", std::to_string(d.recordWindowFpsLimit),
        "--record-window-real-bg-fps-limit", std::to_string(d.recordWindowRealBgFpsLimit),
        "--record-max-seconds", std::to_string(d.recordMaxSeconds),
        "--record-countdown-seconds", std::to_string(d.recordCountdownSeconds),
        "--thumbnail-timeout-ms", std::to_string(thumb.thumbnailTimeoutMs),
        "--thumbnail-monitor", thumb.thumbnailMonitor,
        "--thumbnail-max-width", std::to_string(thumb.thumbnailMaxWidth),
        "--thumbnail-max-height", std::to_string(thumb.thumbnailMaxHeight),
        "--thumbnail-margin", std::to_string(thumb.thumbnailMargin),
        "--thumbnail-rounding", std::to_string(thumb.thumbnailRounding),
        "--thumbnail-opacity", std::to_string(thumb.thumbnailOpacity),
        "--thumbnail-border-size", std::to_string(thumb.thumbnailBorderSize),
        "--thumbnail-position", thumb.thumbnailPosition,
        "--thumbnail-border-color", thumb.thumbnailBorderColor,
        "--thumbnail-animation", boolArg(thumb.thumbnailAnimation),
        "--watermark", d.watermark,
        "--watermark-position", toString(d.watermarkPosition),
        "--watermark-width", d.watermarkWidth,
        "--watermark-offset", d.watermarkOffset,
        "--ocr-mode", d.ocr.mode,
        "--ocr-engine", d.ocr.engine,
        "--ocr-languages", d.ocr.languages,
        "--ocr-command", d.ocr.command,
        "--ocr-output", d.ocr.output,
        "--ocr-timeout", std::to_string(d.ocr.timeout),
        "--ocr-api-url", d.ocr.apiUrl,
        "--ocr-api-key", d.ocr.apiKey,
        "--translate-mode", d.translate.mode,
        "--translate-engine", d.translate.engine,
        "--translate-source-language", d.translate.sourceLanguage,
        "--translate-target-language", d.translate.targetLanguage,
        "--translate-model", d.translate.model,
        "--translate-model-dir", d.translate.modelDir,
        "--translate-ollama-url", d.translate.ollamaUrl,
        "--translate-command", d.translate.command,
        "--translate-timeout", std::to_string(d.translate.timeout),
    };
    if (quick) args.push_back("--quick");
    if (recordMode) args.push_back("--record");
    if (recordActive) args.push_back("--record-active");
    if (shotMode) args.push_back("--shot-result-stdout");
    if (ocrCapture) args.push_back("--ocr-capture");
    if (ocrLiveText) args.push_back("--ocr-live-text");
    if (ocrTranslate) args.push_back("--ocr-translate");
    return args;
}

} // namespace

PlasmaDaemon::PlasmaDaemon(QObject* parent)
    : QObject(parent),
      m_wayland(this),
      m_lockServer(this),
      m_recorder(m_wayland, this),
      m_scrollSession(m_wayland, this) {}

PlasmaDaemon::~PlasmaDaemon() {
    stop();
}

bool PlasmaDaemon::start(std::string* errorOut) {
    ensureDefaultConfigFile();

    if (!m_wayland.connectToDisplay(errorOut))
        return false;

    if (!m_lockServer.start(errorOut))
        return false;

    connect(&m_lockServer, &SessionLockServer::lockStateChanged, this, [this](bool locked) {
        if (!locked)
            return;
        m_scrollSession.stop("session locked");
        for (auto& s : m_activeSessions) {
            if (s.channel)
                s.channel->cancel();
        }
    });

    std::string recErr;
    (void)m_recorder.startStateServer(&recErr);

#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
    if (auto* sysClip = KSystemClipboard::instance()) {
        connect(sysClip, &KSystemClipboard::changed, this, [this, sysClip](QClipboard::Mode mode) {
            if (mode == QClipboard::Clipboard && !sysClip->ownsClipboard()) {
                m_hostedClipboard.active = false;
                m_hostedClipboard.entries.clear();
            }
        });
        // Roundtrip Qt's Wayland connection before exposing control.sock so
        // ext_data_control_manager_v1 / ext_data_control_device_v1 are bound for the very first RPC.
        QGuiApplication::sync();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 50);
        QGuiApplication::sync();
    }
#else
    if (auto* qtClip = QGuiApplication::clipboard()) {
        connect(qtClip, &QClipboard::changed, this, [this, qtClip](QClipboard::Mode mode) {
            if (mode == QClipboard::Clipboard && !qtClip->ownsClipboard()) {
                m_hostedClipboard.active = false;
                m_hostedClipboard.entries.clear();
            }
        });
    }
#endif

    m_controlSocketPath = controlSocketPath();
    if (m_controlSocketPath.empty() || m_controlSocketPath.size() >= sizeof(sockaddr_un{}.sun_path)) {
        if (errorOut) *errorOut = "invalid control socket path";
        return false;
    }

    unlink(m_controlSocketPath.c_str());
    m_controlListenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (m_controlListenFd < 0) {
        if (errorOut) *errorOut = "could not create control socket";
        return false;
    }

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, m_controlSocketPath.c_str(), m_controlSocketPath.size() + 1);
    if (bind(m_controlListenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        chmod(m_controlSocketPath.c_str(), 0600) != 0 ||
        listen(m_controlListenFd, 32) != 0) {
        if (errorOut) *errorOut = "could not bind control socket";
        close(m_controlListenFd);
        m_controlListenFd = -1;
        unlink(m_controlSocketPath.c_str());
        return false;
    }

    m_controlNotifier = std::make_unique<QSocketNotifier>(m_controlListenFd, QSocketNotifier::Read, this);
    connect(m_controlNotifier.get(), &QSocketNotifier::activated, this, &PlasmaDaemon::onAcceptControlClient);

    m_cleanupTimer = std::make_unique<QTimer>(this);
    m_cleanupTimer->setInterval(1000);
    connect(m_cleanupTimer.get(), &QTimer::timeout, this, &PlasmaDaemon::pruneFinishedSessions);
    m_cleanupTimer->start();

    auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        bus.registerService(QStringLiteral("org.plasmacapture.Daemon"));
        bus.registerObject(QStringLiteral("/Daemon"), this, QDBusConnection::ExportScriptableSlots);
    }

    return true;
}

void PlasmaDaemon::stop() {
    m_cleanupTimer.reset();
    m_controlNotifier.reset();
    m_scrollSession.stop();
    (void)m_recorder.stopRecording();
    m_recorder.stopStateServer();

    for (auto& s : m_activeSessions) {
        if (s.channel)
            s.channel->cancel();
        removeDirRecursiveSafe(s.sessionDir);
    }
    m_activeSessions.clear();

    if (m_controlListenFd >= 0) {
        close(m_controlListenFd);
        m_controlListenFd = -1;
    }
    if (!m_controlSocketPath.empty()) {
        unlink(m_controlSocketPath.c_str());
        m_controlSocketPath.clear();
    }
    m_lockServer.stop();
    m_wayland.disconnectFromDisplay();
}

void PlasmaDaemon::pruneFinishedSessions() {
    std::erase_if(m_activeSessions, [](const ActiveOverlaySession& s) {
        if (!s.channel || !s.channel->peerClosed())
            return false;
        removeDirRecursiveSafe(s.sessionDir);
        return true;
    });
    std::erase_if(m_trackedChildPids, [](pid_t pid) {
        if (pid <= 0)
            return true;
        int status = 0;
        const pid_t rc = waitpid(pid, &status, WNOHANG);
        return rc == pid || (rc < 0 && errno == ECHILD);
    });
}

void PlasmaDaemon::onAcceptControlClient() {
    for (;;) {
        const int fd = accept4(m_controlListenFd, nullptr, nullptr, SOCK_CLOEXEC);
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

        // Read one bounded JSON command line (with 2s timeout).
        std::string line;
        char buf[4096];
        bool complete = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!complete && line.size() < 8 * 1024 * 1024) {
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
            if (rem <= 0) break;
            pollfd pfd {fd, POLLIN, 0};
            if (poll(&pfd, 1, static_cast<int>(rem)) <= 0) break;
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            line.append(buf, static_cast<std::size_t>(n));
            if (const auto nl = line.find('\n'); nl != std::string::npos) {
                line.resize(nl);
                complete = true;
            }
        }

        const std::string reply = handleControlRequest(line) + "\n";
        std::size_t written = 0;
        while (written < reply.size()) {
            const ssize_t n = send(fd, reply.data() + written, reply.size() - written, MSG_NOSIGNAL);
            if (n <= 0) break;
            written += static_cast<std::size_t>(n);
        }
        close(fd);
    }
}

std::string PlasmaDaemon::handleControlRequest(const std::string& jsonLine) {
    pruneFinishedSessions();

    nlohmann::json req;
    try {
        req = nlohmann::json::parse(jsonLine);
    } catch (...) {
        return nlohmann::json{{"ok", false}, {"error", "invalid JSON request"}}.dump();
    }

    const std::string cmd = req.value("command", std::string{});
    std::string err;

    if (cmd == "ping") {
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "status") {
        nlohmann::json recObj = nlohmann::json::parse(m_recorder.statusJson(), nullptr, false);
        const auto ocr = detectOcrDefaults();
        const auto cfg = loadDaemonConfig();
        const auto trStatus = queryTranslateStatus(cfg.defaults.translate);
        return nlohmann::json{
            {"ok", true},
            {"recording", recObj.is_object() ? recObj : nlohmann::json::object()},
            {"locked", m_lockServer.isLocked()},
            {"monitors", m_wayland.monitors().size()},
            {"windows", m_wayland.visibleWindows().size()},
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
            {"clipboard_host", "ksystemclipboard"},
#else
            {"clipboard_host", "qclipboard"},
#endif
            {"clipboard_hosted", m_hostedClipboard.active},
            {"ocr_available", ocr.available},
            {"ocr_engine", ocr.engine},
            {"ocr_resolved_engine", ocr.resolvedEngine},
            {"ocr_languages", ocr.languages},
            {"scene_ocr", nlohmann::json{
                {"model_installed", ocr.sceneModelInstalled},
                {"resolved_engine", ocr.resolvedEngine},
                {"configured_engine", cfg.defaults.ocr.engine},
                {"model", "pp-ocrv5-mobile-latin"},
                {"model_path", ocr.sceneModelPath},
            }},
            {"translate", nlohmann::json{
                {"available", trStatus.available},
                {"model_installed", trStatus.modelInstalled},
                {"can_install_model", trStatus.canInstallModel},
                {"engine", trStatus.resolvedEngine},
                {"configured_engine", cfg.defaults.translate.engine},
                {"mode", cfg.defaults.translate.mode},
                {"model", trStatus.activeModel},
                {"model_path", trStatus.modelPath},
                {"download_bytes", trStatus.downloadBytes},
                {"source_language", cfg.defaults.translate.sourceLanguage},
                {"target_language", cfg.defaults.translate.targetLanguage},
                {"detail", trStatus.detail},
            }},
        }.dump();
    }
    if (cmd == "list_windows") {
        return buildWindowsListJson();
    }
    if (cmd == "open" || cmd == "open_editor" || cmd == "quick" || cmd == "record") {
        const std::string mode = req.value("mode", std::string{});
        const bool editor = (cmd == "open_editor") || req.value("editor", false);
        const bool quick = (cmd == "quick");
        const bool recordMode = (cmd == "record");
        if (!launchCaptureSession(mode, editor, quick, recordMode, {}, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "ocr") {
        const std::string mode = req.value("mode", std::string{});
        const bool directCopy = req.value("copy", false) || req.value("direct", false);
        const bool interactive = !directCopy;
        if (!launchCaptureSession(mode, interactive, false, false, {}, &err, directCopy, interactive, false))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "translate") {
        const std::string mode = req.value("mode", std::string{});
        if (!launchCaptureSession(mode, true, false, false, {}, &err, false, true, true))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "pin") {
        const std::string path = req.value("path", std::string{});
        if (!launchPinWindow(path, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "clipboard_set") {
        std::vector<std::pair<QString, QByteArray>> items;
        std::vector<std::filesystem::path> filesToRemove;
        const auto ingestItem = [&](const nlohmann::json& item) -> bool {
            const std::string mime = item.value("mime", std::string{});
            if (mime.empty() || mime.size() > 256) {
                err = "invalid clipboard MIME type";
                return false;
            }
            if (item.contains("path") && item["path"].is_string()) {
                const std::string path = item["path"].get<std::string>();
                const bool removeAfter = item.value("remove", false);
                auto bytes = readTrustedClipboardFile(path, removeAfter, &err);
                if (!bytes)
                    return false;
                if (removeAfter) {
                    std::error_code ec;
                    const auto canon = std::filesystem::canonical(path, ec);
                    if (!ec && isInsideArtifactRoot(canon))
                        filesToRemove.push_back(canon);
                }
                items.emplace_back(QString::fromUtf8(mime.c_str(), static_cast<qsizetype>(mime.size())), std::move(*bytes));
                return true;
            }
            if (item.contains("data_b64") && item["data_b64"].is_string()) {
                const std::string& b64 = item["data_b64"].get_ref<const std::string&>();
                const QByteArray decoded = QByteArray::fromBase64(QByteArray::fromRawData(b64.data(), static_cast<qsizetype>(b64.size())));
                if (static_cast<std::size_t>(decoded.size()) > kMaxDaemonClipboardTextBytes) {
                    err = "inline clipboard payload too large";
                    return false;
                }
                items.emplace_back(QString::fromUtf8(mime.c_str(), static_cast<qsizetype>(mime.size())), decoded);
                return true;
            }
            err = "clipboard item missing path or data_b64";
            return false;
        };

        bool parsed = false;
        if (req.contains("items") && req["items"].is_array()) {
            parsed = !req["items"].empty();
            for (const auto& item : req["items"]) {
                if (!item.is_object() || !ingestItem(item)) {
                    parsed = false;
                    break;
                }
            }
        } else if (req.contains("mime")) {
            parsed = ingestItem(req);
        } else {
            err = "clipboard_set requires items or mime";
        }
        if (!parsed)
            return nlohmann::json{{"ok", false}, {"error", err.empty() ? "invalid clipboard_set payload" : err}}.dump();

        const bool ok = setClipboardItems(items, &err);
        if (ok) {
            for (const auto& f : filesToRemove)
                unlink(f.c_str());
        }
        if (!ok)
            return nlohmann::json{{"ok", false}, {"error", err.empty() ? "clipboard_set failed" : err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "clipboard_clear") {
        (void)clearClipboard();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "clipboard_digest") {
        const std::string mime = req.value("mime", std::string{});
        return getClipboardDigestJson(mime);
    }
    if (cmd == "clipboard_get") {
        const std::string mime = req.value("mime", std::string{});
        const bool snapshot = req.value("snapshot", mime.empty());
        const bool toFile = req.value("to_file", false);
        return getClipboardJson(mime, snapshot, toFile);
    }
    if (cmd == "record_toggle") {
        if (m_recorder.isRecording()) {
            if (!m_recorder.stopRecording(&err))
                return nlohmann::json{{"ok", false}, {"error", err}}.dump();
            return nlohmann::json{{"ok", true}, {"stopped", true}}.dump();
        }
        const std::string mode = req.value("mode", std::string{});
        if (!launchCaptureSession(mode, false, false, true, {}, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}, {"stopped", false}}.dump();
    }
    if (cmd == "record_start") {
        const std::string path = req.value("path", std::string{});
        const auto cfg = loadDaemonConfig();
        const auto helper = findProgramExecutable("plasmacapture-ui", cfg.defaults.helper).value_or("");
        if (!m_recorder.startFromRequestFile(path, helper, m_lockServer.generation(), &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "record_stop") {
        if (!m_recorder.stopRecording(&err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "window_capture") {
        const std::string path = req.value("path", std::string{});
        if (!handleWindowCaptureRequest(path, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "scroll_session_start") {
        const std::string path = req.value("path", std::string{});
        if (!m_scrollSession.startFromRequestFile(path, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "scroll_session_stop") {
        m_scrollSession.stop();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "shot") {
        const std::string socketPath = req.value("socketPath", std::string{});
        const std::string mode = req.value("mode", std::string{"region"});
        const bool editor = req.value("editor", false);
        if (!launchCaptureSession(mode, editor, false, false, socketPath, &err))
            return nlohmann::json{{"ok", false}, {"error", err}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }
    if (cmd == "shot_cancel") {
        const std::string socketPath = req.value("socketPath", std::string{});
        (void)cancelShotSession(socketPath);
        return nlohmann::json{{"ok", true}}.dump();
    }

    return nlohmann::json{{"ok", false}, {"error", "unknown command: " + cmd}}.dump();
}

bool PlasmaDaemon::launchCaptureSession(const std::string& modeOverride,
                                        bool               editor,
                                        bool               quick,
                                        bool               recordMode,
                                        const std::string& shotSocketPath,
                                        std::string*       errorOut,
                                        bool               ocrCapture,
                                        bool               ocrLiveText,
                                        bool               ocrTranslate) {
    if (m_lockServer.isLocked()) {
        if (errorOut) *errorOut = "session is locked";
        return false;
    }

    auto cfg = loadDaemonConfig();
    auto& d = cfg.defaults;
    if (quick && !d.allowQuick) {
        if (errorOut) *errorOut = "quick capture is disabled in config";
        return false;
    }
    if (!modeOverride.empty())
        d.mode = parseCaptureMode(modeOverride, d.mode);
    d.inPlaceEditToolbar = editor;
    if (ocrCapture || ocrLiveText || ocrTranslate) {
        if (d.ocr.mode == "off") {
            const auto detected = detectOcrDefaults();
            if (detected.available) {
                d.ocr.mode = detected.mode;
                d.ocr.engine = detected.engine;
                d.ocr.languages = detected.languages;
            }
        }
        if ((ocrLiveText || ocrTranslate) && d.ocr.mode == "capture") {
            // Interactive on-image Live Text selection/translation requires text_layer/both mode.
            d.ocr.mode = "both";
        }
    }
    if (ocrTranslate && d.translate.mode == "off") {
        d.translate.mode = "on";
    }
    if (!shotSocketPath.empty()) {
        hyprcapture::shot::applyOverrides(d);
    }

    const auto helper = findProgramExecutable("plasmacapture-ui", d.helper);
    if (!helper) {
        if (errorOut) *errorOut = "plasmacapture-ui helper executable not found";
        return false;
    }

    // Connect shot result socket synchronously before spawning helper (matching HyprCapture contract).
    int shotFd = -1;
    if (!shotSocketPath.empty()) {
        shotFd = hyprcapture::shot::connectResult(shotSocketPath);
        if (shotFd < 0) {
            if (errorOut) *errorOut = "could not connect to shot result socket";
            return false;
        }
    }

    auto startup = std::make_unique<SessionStartupChannel>();
    if (!startup->valid()) {
        if (shotFd >= 0) close(shotFd);
        if (errorOut) *errorOut = "could not create startup channel";
        return false;
    }

    // Refresh latest Wayland state (monitors, windows, virtual desktops, stacking order).
    m_wayland.roundtrip();
    const auto monitors = m_wayland.monitors();
    const auto windows = m_wayland.visibleWindows();

    // Pre-spawn plasmacapture-ui immediately while capturing frozen monitor images via ScreenShot2!
    auto args = buildUiArgs(*helper, d, quick, recordMode, m_recorder.isRecording(), shotFd >= 0, ocrCapture, ocrLiveText, ocrTranslate);
    auto envVec = buildUiEnvironment(m_lockServer.generation());

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<char*> envp;
    envp.reserve(envVec.size() + 1);
    for (auto& e : envVec) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, startup->childFd(), STDIN_FILENO);
    if (shotFd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, shotFd, STDOUT_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

    pid_t childPid = -1;
    const int spawnRc = posix_spawn(&childPid, helper->c_str(), &actions, &attr, argv.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    startup->closeChild();
    if (shotFd >= 0)
        close(shotFd);

    if (spawnRc != 0) {
        if (errorOut) *errorOut = "failed to launch plasmacapture-ui";
        return false;
    }
    if (childPid > 0)
        m_trackedChildPids.push_back(childPid);

    // Build CaptureSession and freeze every connected monitor via KWin ScreenShot2.
    CaptureSession session;
    session.id = makeSessionId();
    session.regionCaptureAvailable = true;
    session.scrollSessionVersion = 1;
    session.defaults = d;

    // Omit cursorPosition from windowless Wayland daemon so CaptureOverlay selects
    // the exact active monitor reported by KWin (org.kde.KWin.activeOutputName()).

    const std::string subdir = "session-" + session.id;
    const std::string sessionDir = ScreenShot2Client::artifactRuntimeRoot() + "/" + subdir;
    m_lastMonitorSnapshots.clear();

    for (std::size_t i = 0; i < monitors.size(); ++i) {
        const auto& mon = monitors[i];
        auto captured = ScreenShot2Client::captureScreen(QString::fromStdString(mon.name), true, false, true);
        if (captured.image.isNull())
            continue;

        const auto raw = ScreenShot2Client::writeRawArtifact(captured, subdir, "monitor-" + std::to_string(i));
        if (!raw)
            continue;

        MonitorInfo mi;
        mi.name = mon.name;
        mi.logicalGeometry = mon.logicalGeometry;
        mi.scale = captured.scale > 0.0 ? captured.scale : mon.scale;
        mi.transform = 0; // KWin ScreenShot2 already applies display transform to the captured buffer.
        mi.focused = mon.focused;
        mi.hdrCapable = mon.hdrCapable;
        mi.hdrActive = mon.hdrEnabled && captured.isHdr;
        mi.artifactFormat = raw->format;
        mi.artifactReferenceNits = mon.sdrBrightnessNits > 0.0 ? mon.sdrBrightnessNits : 203.0;
        mi.artifactPath = raw->path;
        mi.artifactWidth = raw->width;
        mi.artifactHeight = raw->height;
        mi.artifactTopDown = raw->topDown;

        // Capture cursor-only delta for focused monitor (or all monitors when cursor is enabled)
        // so cursor toggle works cleanly without overwriting transparent window captures.
        if (mon.focused || d.includeCursor) {
            auto withCursor = ScreenShot2Client::captureScreen(QString::fromStdString(mon.name), true, true, true);
            auto cursorOverlay = buildCursorArtifact(captured, withCursor);
            if (!cursorOverlay.image.isNull()) {
                if (const auto rawCur = ScreenShot2Client::writeRawArtifact(cursorOverlay, subdir, "monitor-cursor-" + std::to_string(i))) {
                    mi.cursorArtifactPath = rawCur->path;
                    mi.cursorArtifactWidth = rawCur->width;
                    mi.cursorArtifactHeight = rawCur->height;
                    mi.cursorArtifactTopDown = rawCur->topDown;
                }
            }
        }

        // Count visible windows on this monitor for smart filename templates.
        int winCount = 0;
        std::string singleClass, singleTitle;
        for (const auto& w : windows) {
            if (rectsIntersect(w.geometry, mon.logicalGeometry)) {
                ++winCount;
                singleClass = w.appId.empty() ? w.resourceName : w.appId;
                singleTitle = w.title;
            }
        }
        mi.workspaceWindowCount = winCount;
        if (winCount == 1) {
            mi.singleWorkspaceWindowClass = singleClass;
            mi.singleWorkspaceWindowTitle = singleTitle;
        }

        m_lastMonitorSnapshots.push_back(CachedMonitorSnapshot{
            .name = mon.name,
            .logicalGeometry = QRect(static_cast<int>(std::lround(mon.logicalGeometry.x)),
                                     static_cast<int>(std::lround(mon.logicalGeometry.y)),
                                     static_cast<int>(std::lround(mon.logicalGeometry.width)),
                                     static_cast<int>(std::lround(mon.logicalGeometry.height))),
            .image = std::move(captured.image),
            .isHdr = captured.isHdr,
        });

        session.monitors.push_back(std::move(mi));
    }

    if (session.monitors.empty()) {
        // Fallback: try CaptureWorkspace if individual screen names failed.
        auto ws = ScreenShot2Client::captureWorkspace(true, d.includeCursor, true);
        if (!ws.image.isNull()) {
            if (const auto raw = ScreenShot2Client::writeRawArtifact(ws, subdir, "workspace")) {
                QRect desktop;
                for (const auto* s : QGuiApplication::screens())
                    desktop = desktop.united(s->geometry());
                if (!desktop.isValid())
                    desktop = QRect(0, 0, raw->width, raw->height);
                MonitorInfo mi;
                mi.name = "workspace";
                mi.logicalGeometry = {static_cast<double>(desktop.x()), static_cast<double>(desktop.y()),
                                      static_cast<double>(desktop.width()), static_cast<double>(desktop.height())};
                mi.scale = ws.scale;
                mi.focused = true;
                mi.artifactFormat = raw->format;
                mi.artifactPath = raw->path;
                mi.artifactWidth = raw->width;
                mi.artifactHeight = raw->height;
                mi.artifactTopDown = true;
                session.monitors.push_back(std::move(mi));
            }
        }
    }

    if (session.monitors.empty()) {
        startup->cancel();
        removeDirRecursiveSafe(sessionDir);
        if (errorOut) *errorOut = "KWin ScreenShot2 returned no monitor image";
        return false;
    }

    // Populate window metadata (actual per-window alpha artifacts hydrate lazily on click via window_capture!).
    for (const auto& w : windows) {
        WindowInfo wi;
        wi.address = w.uuid;
        wi.title = w.title;
        wi.appClass = w.appId.empty() ? w.resourceName : w.appId;
        wi.focused = w.isActive();
        wi.fullscreen = w.isFullscreen();
        wi.visibleGeometry = w.geometry;
        wi.fullGeometry = w.geometry;
        wi.borderSize = w.hasClientGeometry ? std::max(0.0, w.clientGeometry.x - w.geometry.x) : 0.0;
        wi.zIndex = w.zIndex;
        wi.selectable = true;
        session.windows.push_back(std::move(wi));
    }

    const std::string encoded = encodeSessionJson(session);
    const std::filesystem::path jsonPath = std::filesystem::path(sessionDir) / "session.json";
    if (!writePrivateFile(jsonPath, encoded)) {
        startup->cancel();
        removeDirRecursiveSafe(sessionDir);
        if (errorOut) *errorOut = "could not write session manifest";
        return false;
    }

    if (!startup->publish(jsonPath.string())) {
        startup->cancel();
        removeDirRecursiveSafe(sessionDir);
        if (errorOut) *errorOut = "could not deliver session manifest to helper";
        return false;
    }

    m_activeSessions.push_back(ActiveOverlaySession{
        .channel = std::move(startup),
        .sessionDir = sessionDir,
        .shotSocketPath = shotSocketPath,
    });
    return true;
}

bool PlasmaDaemon::handleWindowCaptureRequest(const std::string& requestPath, std::string* errorOut) {
    struct stat st {};
    if (lstat(requestPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0 || st.st_size > 64 * 1024) {
        if (errorOut) *errorOut = "untrusted window capture request";
        return false;
    }

    std::ifstream in(requestPath);
    if (!in.is_open()) {
        if (errorOut) *errorOut = "could not open window capture request";
        return false;
    }
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    const auto decoded = decodeRecordingRequestJson(body);
    if (!decoded || decoded->windowAddress.empty()) {
        if (errorOut) *errorOut = "invalid window capture request";
        return false;
    }

    const bool includeDeco = decoded->defaults.windowBorder == DecorationPolicy::Keep;
    const bool includeShadow = decoded->defaults.windowShadow == DecorationPolicy::Keep;
    const bool includeCursor = decoded->defaults.includeCursor;

    auto captured = ScreenShot2Client::captureWindow(
        QString::fromStdString(decoded->windowAddress),
        includeDeco,
        includeShadow,
        true,
        includeCursor);

    if (captured.image.isNull()) {
        if (errorOut) *errorOut = captured.error.empty() ? "KWin CaptureWindow failed" : captured.error;
        return false;
    }

    const std::string subdir = "win-" + makeSessionId();
    const auto raw = ScreenShot2Client::writeRawArtifact(captured, subdir, "window");
    if (!raw) {
        if (errorOut) *errorOut = "could not write window RGBA artifact";
        return false;
    }

    const auto winOpt = m_wayland.findWindow(decoded->windowAddress);

    WindowInfo wi;
    wi.address = decoded->windowAddress;
    if (winOpt) {
        wi.title = winOpt->title;
        wi.appClass = winOpt->appId.empty() ? winOpt->resourceName : winOpt->appId;
        wi.focused = winOpt->isActive();
        wi.fullscreen = winOpt->isFullscreen();
        wi.visibleGeometry = (!includeDeco && winOpt->hasClientGeometry) ? winOpt->clientGeometry : winOpt->geometry;
        wi.fullGeometry = wi.visibleGeometry;
        const double invScale = captured.scale > 0.0 ? (1.0 / captured.scale) : 1.0;
        const double artW = static_cast<double>(raw->width) * invScale;
        const double artH = static_cast<double>(raw->height) * invScale;
        if (includeShadow && (artW > wi.visibleGeometry.width + 1.0 || artH > wi.visibleGeometry.height + 1.0)) {
            const double padX = std::max(0.0, (artW - wi.visibleGeometry.width) * 0.5);
            const double padY = std::max(0.0, (artH - wi.visibleGeometry.height) * 0.5);
            wi.fullGeometry = {
                .x = wi.visibleGeometry.x - padX,
                .y = wi.visibleGeometry.y - padY,
                .width = artW,
                .height = artH,
            };
        }
        wi.borderSize = winOpt->hasClientGeometry ? std::max(0.0, winOpt->clientGeometry.x - winOpt->geometry.x) : 0.0;
        wi.zIndex = winOpt->zIndex;
    } else {
        wi.visibleGeometry = decoded->targetGeometry;
        wi.fullGeometry = decoded->targetGeometry;
    }
    wi.artifactFormat = raw->format;
    wi.artifactPath = raw->path;
    wi.artifactWidth = raw->width;
    wi.artifactHeight = raw->height;
    wi.artifactTopDown = true;
    wi.selectable = true;

    // If Real background was requested, compose from all intersecting cached monitor snapshots
    // without stretching across shadow overhang or multi-monitor boundaries.
    if (decoded->defaults.windowBackground == WindowBackground::Real) {
        const QRect winRect(static_cast<int>(std::lround(wi.fullGeometry.x)),
                            static_cast<int>(std::lround(wi.fullGeometry.y)),
                            std::max(1, static_cast<int>(std::lround(wi.fullGeometry.width))),
                            std::max(1, static_cast<int>(std::lround(wi.fullGeometry.height))));
        const QImage::Format bgFmt = captured.isHdr ? QImage::Format_RGBA16FPx4 : QImage::Format_RGBA8888;
        QImage bgImage(raw->width, raw->height, bgFmt);
        bgImage.fill(Qt::transparent);
        bgImage.setColorSpace(captured.isHdr ? QColorSpace::SRgbLinear : QColorSpace::SRgb);
        bool paintedAny = false;
        {
            QPainter bgPainter(&bgImage);
            bgPainter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            const double dstSx = static_cast<double>(raw->width) / std::max(1, winRect.width());
            const double dstSy = static_cast<double>(raw->height) / std::max(1, winRect.height());
            for (const auto& snap : m_lastMonitorSnapshots) {
                if (snap.image.isNull() || !snap.logicalGeometry.intersects(winRect))
                    continue;
                const QRect inter = snap.logicalGeometry.intersected(winRect);
                const double srcSx = static_cast<double>(snap.image.width()) / std::max(1, snap.logicalGeometry.width());
                const double srcSy = static_cast<double>(snap.image.height()) / std::max(1, snap.logicalGeometry.height());
                const QRect srcPx(
                    std::clamp(static_cast<int>(std::floor((inter.x() - snap.logicalGeometry.x()) * srcSx)), 0, snap.image.width() - 1),
                    std::clamp(static_cast<int>(std::floor((inter.y() - snap.logicalGeometry.y()) * srcSy)), 0, snap.image.height() - 1),
                    std::max(1, static_cast<int>(std::ceil(inter.width() * srcSx))),
                    std::max(1, static_cast<int>(std::ceil(inter.height() * srcSy))));
                const QRect dstPx(
                    static_cast<int>(std::floor((inter.x() - winRect.x()) * dstSx)),
                    static_cast<int>(std::floor((inter.y() - winRect.y()) * dstSy)),
                    std::max(1, static_cast<int>(std::ceil(inter.width() * dstSx))),
                    std::max(1, static_cast<int>(std::ceil(inter.height() * dstSy))));
                const QImage srcImg = (snap.image.format() == bgFmt) ? snap.image : snap.image.convertToFormat(bgFmt);
                bgPainter.drawImage(dstPx.intersected(bgImage.rect()), srcImg, srcPx.intersected(srcImg.rect()));
                paintedAny = true;
            }
        }
        if (paintedAny) {
            CapturedImage bgCap{.image = std::move(bgImage), .isHdr = captured.isHdr, .scale = captured.scale};
            if (const auto rawBg = ScreenShot2Client::writeRawArtifact(bgCap, subdir, "real-bg")) {
                wi.realBackgroundPath = rawBg->path;
                wi.realBackgroundWidth = rawBg->width;
                wi.realBackgroundHeight = rawBg->height;
                wi.realBackgroundTopDown = true;
            }
        }
    }

    CaptureSession resp;
    resp.id = decoded->id;
    resp.defaults = decoded->defaults;
    resp.windows.push_back(std::move(wi));

    const std::string encoded = encodeSessionJson(resp);
    if (!writePrivateFile(requestPath, encoded)) {
        if (errorOut) *errorOut = "could not write window capture response";
        return false;
    }
    return true;
}

bool PlasmaDaemon::launchPinWindow(const std::string& imagePath, std::string* errorOut) {
    if (m_lockServer.isLocked()) {
        if (errorOut) *errorOut = "session is locked";
        return false;
    }
    if (imagePath.empty()) {
        if (errorOut) *errorOut = "pin image path is required";
        return false;
    }
    std::error_code ec;
    const auto canon = std::filesystem::canonical(imagePath, ec);
    if (ec || !std::filesystem::is_regular_file(canon, ec)) {
        if (errorOut) *errorOut = "pin image file not found";
        return false;
    }

    const auto cfg = loadDaemonConfig();
    const auto helper = findProgramExecutable("plasmacapture-ui", cfg.defaults.helper);
    if (!helper) {
        if (errorOut) *errorOut = "plasmacapture-ui helper executable not found";
        return false;
    }

    std::vector<std::string> args = {
        *helper,
        "--pin-image", canon.string(),
        "--language", cfg.defaults.language,
    };
    const std::string activeOut = m_wayland.activeOutputName();
    if (!activeOut.empty()) {
        args.push_back("--pin-monitor");
        args.push_back(activeOut);
    }

    auto envVec = buildUiEnvironment(m_lockServer.generation());
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<char*> envp;
    envp.reserve(envVec.size() + 1);
    for (auto& e : envVec) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

    pid_t childPid = -1;
    const int rc = posix_spawn(&childPid, helper->c_str(), &actions, &attr, argv.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        if (errorOut) *errorOut = "failed to spawn pinned image window";
        return false;
    }
    if (childPid > 0)
        m_trackedChildPids.push_back(childPid);
    return true;
}

bool PlasmaDaemon::setClipboardItems(const std::vector<std::pair<QString, QByteArray>>& items, std::string* errorOut) {
    if (items.empty()) {
        if (errorOut) *errorOut = "no clipboard items provided";
        return false;
    }

    auto* mime = new QMimeData();
    std::vector<std::pair<QString, QByteArray>> hosted;
    const auto recordEntry = [&](const QString& type, const QByteArray& bytes) {
        for (auto& [k, v] : hosted) {
            if (k == type) {
                v = bytes;
                return;
            }
        }
        hosted.emplace_back(type, bytes);
    };

    for (const auto& [mimeType, bytes] : items) {
        if (mimeType == QLatin1String("text/plain;charset=utf-8") || mimeType == QLatin1String("text/plain")) {
            mime->setText(QString::fromUtf8(bytes));
            mime->setData(QStringLiteral("text/plain;charset=utf-8"), bytes);
            mime->setData(QStringLiteral("text/plain"), bytes);
            recordEntry(QStringLiteral("text/plain;charset=utf-8"), bytes);
            recordEntry(QStringLiteral("text/plain"), bytes);
        } else if (mimeType == QLatin1String("text/html")) {
            mime->setHtml(QString::fromUtf8(bytes));
            mime->setData(QStringLiteral("text/html"), bytes);
            recordEntry(QStringLiteral("text/html"), bytes);
        } else if (mimeType == QLatin1String("text/uri-list")) {
            QList<QUrl> urls;
            const auto lines = QString::fromUtf8(bytes).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            for (QString line : lines) {
                line = line.trimmed();
                if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
                    continue;
                const QUrl url(line);
                if (url.isValid())
                    urls.append(url);
            }
            if (!urls.isEmpty())
                mime->setUrls(urls);
            mime->setData(QStringLiteral("text/uri-list"), bytes);
            recordEntry(QStringLiteral("text/uri-list"), bytes);
        } else if (mimeType == QLatin1String("application/x-color")) {
            const QColor color(QString::fromUtf8(bytes).trimmed());
            if (color.isValid()) {
                mime->setColorData(color);
                recordEntry(QStringLiteral("application/x-color"), bytes);
            }
        } else {
            mime->setData(mimeType, bytes);
            recordEntry(mimeType, bytes);
        }
    }

    m_hostedClipboard.entries = std::move(hosted);
    m_hostedClipboard.active = true;

#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
    if (auto* sysClip = KSystemClipboard::instance()) {
        sysClip->setMimeData(mime, QClipboard::Clipboard);
        QGuiApplication::sync();
        return true;
    }
#endif
    if (auto* qtClip = QGuiApplication::clipboard()) {
        qtClip->setMimeData(mime, QClipboard::Clipboard);
        QGuiApplication::sync();
        return true;
    }

    delete mime;
    m_hostedClipboard.active = false;
    m_hostedClipboard.entries.clear();
    if (errorOut) *errorOut = "system clipboard unavailable";
    return false;
}

bool PlasmaDaemon::clearClipboard() {
    m_hostedClipboard.active = false;
    m_hostedClipboard.entries.clear();
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
    if (auto* sysClip = KSystemClipboard::instance()) {
        sysClip->clear(QClipboard::Clipboard);
        QGuiApplication::sync();
        return true;
    }
#endif
    if (auto* qtClip = QGuiApplication::clipboard()) {
        qtClip->clear(QClipboard::Clipboard);
        QGuiApplication::sync();
        return true;
    }
    return false;
}

std::string PlasmaDaemon::getClipboardDigestJson(const std::string& mimeType) const {
    if (mimeType.empty())
        return nlohmann::json{{"ok", false}, {"error", "mime type required"}}.dump();

    const QString target = QString::fromUtf8(mimeType.c_str(), static_cast<qsizetype>(mimeType.size()));
    const auto lookupHosted = [&](const QString& key) -> std::optional<QByteArray> {
        for (const auto& [k, v] : m_hostedClipboard.entries) {
            if (k == key)
                return v;
        }
        return std::nullopt;
    };

    QByteArray payload;
    bool found = false;

#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
    const auto* sysClip = KSystemClipboard::instance();
    const bool owns = sysClip ? sysClip->ownsClipboard() : false;
#else
    const auto* qtClip = QGuiApplication::clipboard();
    const bool owns = qtClip ? qtClip->ownsClipboard() : false;
#endif

    if (m_hostedClipboard.active && owns) {
        if (auto v = lookupHosted(target)) {
            payload = *v;
            found = true;
        } else if (target == QLatin1String("text/plain;charset=utf-8")) {
            if (auto v2 = lookupHosted(QStringLiteral("text/plain"))) { payload = *v2; found = true; }
        } else if (target == QLatin1String("text/plain")) {
            if (auto v2 = lookupHosted(QStringLiteral("text/plain;charset=utf-8"))) { payload = *v2; found = true; }
        }
    } else {
        const QMimeData* mime = nullptr;
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
        if (sysClip) mime = sysClip->mimeData(QClipboard::Clipboard);
#else
        if (qtClip) mime = qtClip->mimeData(QClipboard::Clipboard);
#endif
        if (mime) {
            if (mime->hasFormat(target)) {
                payload = mime->data(target);
                found = true;
            } else if (target == QLatin1String("text/plain;charset=utf-8") && mime->hasFormat(QStringLiteral("text/plain"))) {
                payload = mime->data(QStringLiteral("text/plain"));
                found = true;
            } else if (target == QLatin1String("text/plain") && mime->hasFormat(QStringLiteral("text/plain;charset=utf-8"))) {
                payload = mime->data(QStringLiteral("text/plain;charset=utf-8"));
                found = true;
            } else if ((target == QLatin1String("text/plain") || target == QLatin1String("text/plain;charset=utf-8")) && mime->hasText()) {
                payload = mime->text().toUtf8();
                found = true;
            }
        }
    }

    if (!found || payload.isEmpty() || static_cast<std::size_t>(payload.size()) > kMaxDaemonClipboardBytes)
        return nlohmann::json{{"ok", true}, {"present", false}}.dump();

    const QByteArray digest = QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
    return nlohmann::json{
        {"ok", true},
        {"present", true},
        {"size", payload.size()},
        {"sha256", std::string(digest.constData(), static_cast<std::size_t>(digest.size()))},
    }.dump();
}

std::string PlasmaDaemon::getClipboardJson(const std::string& mimeType, bool snapshot, bool toFile) const {
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
    const auto* sysClip = KSystemClipboard::instance();
    const bool owns = sysClip ? sysClip->ownsClipboard() : false;
#else
    const auto* qtClip = QGuiApplication::clipboard();
    const bool owns = qtClip ? qtClip->ownsClipboard() : false;
#endif

    const auto lookupHosted = [&](const QString& key) -> std::optional<QByteArray> {
        for (const auto& [k, v] : m_hostedClipboard.entries) {
            if (k == key)
                return v;
        }
        return std::nullopt;
    };

    if (!snapshot && !mimeType.empty()) {
        const QString target = QString::fromUtf8(mimeType.c_str(), static_cast<qsizetype>(mimeType.size()));
        nlohmann::json formats = nlohmann::json::array();
        QByteArray payload;
        bool found = false;

        if (m_hostedClipboard.active && owns) {
            for (const auto& [k, _] : m_hostedClipboard.entries)
                formats.push_back(k.toStdString());
            if (auto v = lookupHosted(target)) {
                payload = *v;
                found = true;
            } else if (target == QLatin1String("text/plain;charset=utf-8")) {
                if (auto v2 = lookupHosted(QStringLiteral("text/plain"))) { payload = *v2; found = true; }
            } else if (target == QLatin1String("text/plain")) {
                if (auto v2 = lookupHosted(QStringLiteral("text/plain;charset=utf-8"))) { payload = *v2; found = true; }
            }
        } else {
            const QMimeData* mime = nullptr;
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
            if (sysClip) mime = sysClip->mimeData(QClipboard::Clipboard);
#else
            if (qtClip) mime = qtClip->mimeData(QClipboard::Clipboard);
#endif
            if (mime) {
                for (const QString& fmt : mime->formats())
                    formats.push_back(fmt.toStdString());
                if (mime->hasFormat(target)) {
                    payload = mime->data(target);
                    found = true;
                } else if (target == QLatin1String("text/plain;charset=utf-8") && mime->hasFormat(QStringLiteral("text/plain"))) {
                    payload = mime->data(QStringLiteral("text/plain"));
                    found = true;
                } else if (target == QLatin1String("text/plain") && mime->hasFormat(QStringLiteral("text/plain;charset=utf-8"))) {
                    payload = mime->data(QStringLiteral("text/plain;charset=utf-8"));
                    found = true;
                } else if ((target == QLatin1String("text/plain") || target == QLatin1String("text/plain;charset=utf-8")) && mime->hasText()) {
                    payload = mime->text().toUtf8();
                    found = true;
                }
            }
        }

        if (!found) {
            return nlohmann::json{{"ok", true}, {"present", false}, {"formats", std::move(formats)}}.dump();
        }
        const QByteArray digest = QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
        nlohmann::json resp{
            {"ok", true},
            {"present", true},
            {"mime", mimeType},
            {"formats", std::move(formats)},
            {"size", payload.size()},
            {"sha256", std::string(digest.constData(), static_cast<std::size_t>(digest.size()))},
        };
        if (toFile || payload.size() > 65536) {
            const auto tmp = writePrivateClipboardTemp(payload, ".bin");
            if (!tmp)
                return nlohmann::json{{"ok", false}, {"error", "could not stage clipboard payload"}}.dump();
            resp["path"] = *tmp;
        } else {
            const QByteArray b64 = payload.toBase64();
            resp["data_b64"] = std::string(b64.constData(), static_cast<std::size_t>(b64.size()));
        }
        return resp.dump();
    }

    // Full snapshot mode for captureClipboardSnapshotData().
    nlohmann::json resp{{"ok", true}, {"valid", true}, {"empty", true}, {"formats", nlohmann::json::array()}};
    bool capturedContent = false;
    bool sawContent = false;

    if (m_hostedClipboard.active && owns) {
        for (const auto& [k, _] : m_hostedClipboard.entries)
            resp["formats"].push_back(k.toStdString());
        if (auto txt = lookupHosted(QStringLiteral("text/plain;charset=utf-8")); txt || (txt = lookupHosted(QStringLiteral("text/plain")))) {
            sawContent = true;
            if (static_cast<std::size_t>(txt->size()) <= kMaxDaemonClipboardTextBytes) {
                resp["text"] = std::string(txt->constData(), static_cast<std::size_t>(txt->size()));
                capturedContent = true;
            }
        }
        if (auto html = lookupHosted(QStringLiteral("text/html"))) {
            sawContent = true;
            if (static_cast<std::size_t>(html->size()) <= kMaxDaemonClipboardTextBytes) {
                resp["html"] = std::string(html->constData(), static_cast<std::size_t>(html->size()));
                capturedContent = true;
            }
        }
        if (auto uri = lookupHosted(QStringLiteral("text/uri-list"))) {
            sawContent = true;
            nlohmann::json urls = nlohmann::json::array();
            for (QString line : QString::fromUtf8(*uri).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                line = line.trimmed();
                if (!line.isEmpty() && !line.startsWith(QLatin1Char('#')))
                    urls.push_back(line.toStdString());
            }
            if (!urls.empty()) {
                resp["urls"] = std::move(urls);
                capturedContent = true;
            }
        }
        if (auto col = lookupHosted(QStringLiteral("application/x-color"))) {
            sawContent = true;
            const QColor c(QString::fromUtf8(*col).trimmed());
            if (c.isValid()) {
                resp["color"] = c.name(QColor::HexArgb).toStdString();
                capturedContent = true;
            }
        }
        if (auto png = lookupHosted(QStringLiteral("image/png"))) {
            sawContent = true;
            if (static_cast<std::size_t>(png->size()) <= kMaxDaemonClipboardBytes) {
                if (const auto tmp = writePrivateClipboardTemp(*png, ".png")) {
                    resp["image_path"] = *tmp;
                    capturedContent = true;
                }
            }
        }
    } else {
        const QMimeData* mime = nullptr;
#ifdef PLASMACAPTURE_HAVE_KGUIADDONS
        if (sysClip) mime = sysClip->mimeData(QClipboard::Clipboard);
#else
        if (qtClip) mime = qtClip->mimeData(QClipboard::Clipboard);
#endif
        if (mime) {
            for (const QString& fmt : mime->formats())
                resp["formats"].push_back(fmt.toStdString());
            if (mime->hasText()) {
                sawContent = true;
                const QByteArray bytes = mime->text().toUtf8();
                if (static_cast<std::size_t>(bytes.size()) <= kMaxDaemonClipboardTextBytes) {
                    resp["text"] = std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
                    capturedContent = true;
                }
            }
            if (mime->hasHtml()) {
                sawContent = true;
                const QByteArray bytes = mime->html().toUtf8();
                if (static_cast<std::size_t>(bytes.size()) <= kMaxDaemonClipboardTextBytes) {
                    resp["html"] = std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
                    capturedContent = true;
                }
            }
            if (mime->hasUrls()) {
                sawContent = true;
                nlohmann::json urls = nlohmann::json::array();
                for (const QUrl& u : mime->urls()) {
                    if (urls.size() >= 128) break;
                    urls.push_back(u.toString().toStdString());
                }
                if (!urls.empty()) {
                    resp["urls"] = std::move(urls);
                    capturedContent = true;
                }
            }
            if (mime->hasColor()) {
                sawContent = true;
                const QColor c = qvariant_cast<QColor>(mime->colorData());
                if (c.isValid()) {
                    resp["color"] = c.name(QColor::HexArgb).toStdString();
                    capturedContent = true;
                }
            }
            if (mime->hasFormat(QStringLiteral("image/png"))) {
                sawContent = true;
                const QByteArray png = mime->data(QStringLiteral("image/png"));
                if (!png.isEmpty() && static_cast<std::size_t>(png.size()) <= kMaxDaemonClipboardBytes) {
                    if (const auto tmp = writePrivateClipboardTemp(png, ".png")) {
                        resp["image_path"] = *tmp;
                        capturedContent = true;
                    }
                }
            } else if (mime->hasImage()) {
                sawContent = true;
                const QImage img = qvariant_cast<QImage>(mime->imageData());
                const QByteArray png = encodePngBytes(img);
                if (!png.isEmpty() && static_cast<std::size_t>(png.size()) <= kMaxDaemonClipboardBytes) {
                    if (const auto tmp = writePrivateClipboardTemp(png, ".png")) {
                        resp["image_path"] = *tmp;
                        capturedContent = true;
                    }
                }
            }
        }
    }

    if (!capturedContent && sawContent) {
        resp["valid"] = false;
    }
    resp["empty"] = !capturedContent;
    return resp.dump();
}

bool PlasmaDaemon::cancelShotSession(const std::string& socketPath) {
    bool cancelled = false;
    for (auto& s : m_activeSessions) {
        if (!socketPath.empty() && s.shotSocketPath == socketPath && s.channel) {
            s.channel->cancel();
            cancelled = true;
        }
    }
    return cancelled;
}

std::string PlasmaDaemon::buildWindowsListJson() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& w : m_wayland.allWindows()) {
        if (w.uuid.empty() || w.pid == 0)
            continue;
        arr.push_back(nlohmann::json{
            {"address", w.uuid},
            {"title", w.title},
            {"class", w.appId.empty() ? w.resourceName : w.appId},
            {"pid", w.pid},
        });
    }
    return nlohmann::json{{"ok", true}, {"windows", std::move(arr)}}.dump();
}

// --- D-Bus scriptable slots ---
QString PlasmaDaemon::Open(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), false, false, false, {}, &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::OpenEditor(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), true, false, false, {}, &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::Ocr(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), true, false, false, {}, &err, false, true)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::OcrCopy(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), false, false, false, {}, &err, true, false)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::OcrEditor(const QString& mode) {
    return Ocr(mode);
}

QString PlasmaDaemon::Translate(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), true, false, false, {}, &err, false, true, true)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::Quick(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), false, true, false, {}, &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::Pin(const QString& imagePath) {
    std::string err;
    return launchPinWindow(imagePath.toStdString(), &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::Record(const QString& mode) {
    std::string err;
    return launchCaptureSession(mode.toStdString(), false, false, true, {}, &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::RecordToggle(const QString& mode) {
    std::string err;
    if (m_recorder.isRecording())
        return m_recorder.stopRecording(&err) ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
    return launchCaptureSession(mode.toStdString(), false, false, true, {}, &err)
        ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

QString PlasmaDaemon::RecordStop() {
    std::string err;
    return m_recorder.stopRecording(&err) ? QStringLiteral("ok") : QStringLiteral("error: ") + QString::fromStdString(err);
}

} // namespace hyprcapture::plasma
