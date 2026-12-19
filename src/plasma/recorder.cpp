#include "plasma/recorder.hpp"
#include "plasma/ipc.hpp"
#include "plasma/wayland_state.hpp"
#include "plugin/recording_codec.hpp"
#include "plugin/timestamped_rgba.hpp"
#include "shared/audio_timeline.hpp"
#include "shared/process_environment.hpp"
#include "shared/sdr_video.hpp"
#include "shared/supervised_process.hpp"
#include "shared/thumbnail_config.hpp"
#include "shared/trusted_path.hpp"

#include <QFile>
#include <QGuiApplication>
#include <QPalette>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace hyprcapture::plasma {
namespace {

std::optional<std::string> findSystemProgram(std::string_view name) {
    for (const char* dir : {"/usr/local/bin", "/usr/bin", "/bin"}) {
        const auto candidate = (std::filesystem::path(dir) / std::string(name)).string();
        if (const auto trusted = security::trustedExecutablePath(candidate))
            return trusted;
    }
    return std::nullopt;
}

std::optional<std::string> findVaapiRenderDevice() {
    for (int minor = 128; minor <= 143; ++minor) {
        const std::string candidate = "/dev/dri/renderD" + std::to_string(minor);
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISCHR(st.st_mode) && access(candidate.c_str(), R_OK | W_OK) == 0)
            return candidate;
    }
    return std::nullopt;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool isVaapiCodec(std::string_view codec) {
    return endsWith(codec, "_vaapi");
}

bool isNvencCodec(std::string_view codec) {
    return endsWith(codec, "_nvenc");
}

bool isHardwareCodec(std::string_view codec) {
    return isVaapiCodec(codec) || isNvencCodec(codec);
}

std::string normalizedCodecToken(std::string_view value) {
    std::string out(value);
    std::ranges::transform(out, out.begin(), [](unsigned char ch) {
        return ch == '_' || ch == '.' ? '-' : static_cast<char>(std::tolower(ch));
    });
    return out;
}

bool formatSupportsAlpha(std::string_view format) {
    return format == "webm" || format == "mkv" || format == "apng" || format == "webp" || format == "gif";
}

int normalizedAnimationDuration(std::int64_t seconds) {
    switch (seconds) {
        case 3: case 5: case 10: case 15: case 30: return static_cast<int>(seconds);
        default: return 5;
    }
}

std::vector<std::string> buildChildEnvironment() {
    std::vector<std::string> env;
    env.push_back("PATH=/usr/local/bin:/usr/bin:/bin");
    for (char** item = environ; item && *item; ++item) {
        const std::string entry(*item);
        const auto sep = entry.find('=');
        if (sep == std::string::npos)
            continue;
        const auto name = std::string_view(entry).substr(0, sep);
        if (desktopEnvironmentNameAllowed(name) || name == "PULSE_SERVER" || name == "PULSE_COOKIE")
            env.push_back(entry);
    }
    return env;
}

bool probeFfmpegCodec(const std::string& ffmpegPath, const std::string& codec, int width, int height) {
    if (codec.empty() || width < 2 || height < 2)
        return false;
    const int pw = width & ~1;
    const int ph = height & ~1;
    if (pw < 2 || ph < 2)
        return false;

    std::vector<std::string> args = {ffmpegPath, "-hide_banner", "-loglevel", "error"};
    const bool vaapi = isVaapiCodec(codec);
    if (vaapi) {
        const auto dev = findVaapiRenderDevice();
        if (!dev)
            return false;
        args.insert(args.end(), {"-vaapi_device", *dev});
    }
    args.insert(args.end(), {"-f", "lavfi", "-i",
                             "color=c=black:s=" + std::to_string(pw) + "x" + std::to_string(ph) + ":r=1",
                             "-frames:v", "1"});
    if (vaapi) {
        args.insert(args.end(), {"-vf", sdrVaapiFilter});
        args.insert(args.end(), {"-c:v", codec, "-qp", "23"});
    } else if (isNvencCodec(codec)) {
        args.insert(args.end(), {"-vf", sdrVideoFilter, "-c:v", codec, "-pix_fmt", "yuv420p", "-preset", "p1", "-cq", "23"});
    } else {
        args.insert(args.end(), {"-pix_fmt", "yuv420p", "-c:v", codec});
    }
    args.insert(args.end(), {"-f", "null", "-"});

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc = posix_spawn(&pid, ffmpegPath.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0)
        return false;

    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    for (;;) {
        const pid_t wr = waitpid(pid, &status, WNOHANG);
        if (wr == pid)
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (wr < 0 && errno != EINTR)
            return false;
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

std::filesystem::path chooseOutputPath(const CaptureDefaults& defaults, const std::string& format,
                                       const std::string& windowClass, const std::string& windowTitle) {
    const auto dir = expandUserPath(defaults.recordSaveDir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    std::string filename = makeTimestampedFilename(defaults.recordFilenameTemplate, windowClass, windowTitle);
    const std::string desiredExt = "." + format;
    const auto dot = filename.rfind('.');
    if (dot != std::string::npos)
        filename.replace(dot, filename.size() - dot, desiredExt);
    else
        filename += desiredExt;

    std::filesystem::path candidate = dir / filename;
    for (int suffix = 1; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
        const auto stem = std::filesystem::path(filename).stem().string();
        candidate = dir / (stem + "-" + std::to_string(suffix) + desiredExt);
    }
    return candidate;
}

void compositeSolidBackground(std::vector<unsigned char>& rgba, unsigned char bgR, unsigned char bgG, unsigned char bgB) {
    const std::size_t pixels = rgba.size() / 4;
    for (std::size_t i = 0; i < pixels; ++i) {
        unsigned char* p = rgba.data() + i * 4;
        const unsigned int a = p[3];
        if (a == 255) continue;
        const unsigned int inv = 255u - a;
        // PipeWire BGRA from KWin is premultiplied; clamp safely.
        p[0] = static_cast<unsigned char>(std::min(255u, p[0] + (bgR * inv + 127u) / 255u));
        p[1] = static_cast<unsigned char>(std::min(255u, p[1] + (bgG * inv + 127u) / 255u));
        p[2] = static_cast<unsigned char>(std::min(255u, p[2] + (bgB * inv + 127u) / 255u));
        p[3] = 255;
    }
}

void unpremultiplyRgba(std::vector<unsigned char>& rgba) {
    // KWin PipeWire window buffers are premultiplied; FFmpeg encoders (libvpx-vp9 yuva420p,
    // libwebp_anim yuva420p, ffv1 rgba, apng rgba) expect straight alpha.
    const std::size_t pixels = rgba.size() / 4;
    for (std::size_t i = 0; i < pixels; ++i) {
        unsigned char* p = rgba.data() + i * 4;
        const unsigned int a = p[3];
        if (a == 255)
            continue;
        if (a == 0) {
            p[0] = p[1] = p[2] = 0;
            continue;
        }
        const unsigned int half = a / 2u;
        p[0] = static_cast<unsigned char>(std::min(255u, (static_cast<unsigned int>(p[0]) * 255u + half) / a));
        p[1] = static_cast<unsigned char>(std::min(255u, (static_cast<unsigned int>(p[1]) * 255u + half) / a));
        p[2] = static_cast<unsigned char>(std::min(255u, (static_cast<unsigned int>(p[2]) * 255u + half) / a));
    }
}

std::vector<unsigned char> fitRgbaCanvas(const std::vector<unsigned char>& src,
                                         int srcW, int srcH,
                                         int dstW, int dstH,
                                         bool needsAlpha,
                                         unsigned char bgR, unsigned char bgG, unsigned char bgB) {
    if (srcW == dstW && srcH == dstH)
        return src;
    std::vector<unsigned char> out(static_cast<std::size_t>(dstW) * static_cast<std::size_t>(dstH) * 4);
    if (!needsAlpha) {
        const std::size_t total = static_cast<std::size_t>(dstW) * static_cast<std::size_t>(dstH);
        for (std::size_t i = 0; i < total; ++i) {
            out[i * 4 + 0] = bgR;
            out[i * 4 + 1] = bgG;
            out[i * 4 + 2] = bgB;
            out[i * 4 + 3] = 255;
        }
    }
    const int copyW = std::min(srcW, dstW);
    const int copyH = std::min(srcH, dstH);
    const std::size_t rowBytes = static_cast<std::size_t>(copyW) * 4;
    for (int y = 0; y < copyH; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstW) * 4,
                    src.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(srcW) * 4,
                    rowBytes);
    }
    return out;
}

std::string softwareFallbackCodec(std::string_view codec, std::string_view format) {
    const auto tok = normalizedCodecToken(codec);
    if (format == "webm" || tok.find("vp9") != std::string::npos)
        return "libvpx-vp9";
    if (tok.find("hevc") != std::string::npos || tok.find("h265") != std::string::npos)
        return "libx265";
    if (tok.find("av1") != std::string::npos)
        return "libsvtav1";
    return "libx264";
}

std::string resolveCodec(const std::string& ffmpegPath, const CaptureDefaults& defaults,
                         const std::string& format, bool isApng, bool needsAlpha, int width, int height) {
    if (isApng)
        return "ffv1";
    if (format == "gif")
        return "gif";
    if (format == "webp")
        return "libwebp_anim";
    const auto req = normalizedCodecToken(defaults.recordCodec);
    if (format == "webm") {
        if (needsAlpha)
            return "libvpx-vp9";
        if (req.empty() || req == "auto" || req == "vp9")
            return selectRecordingCodec("vp9", width, height, [&](const std::string& c, int w, int h) {
                return probeFfmpegCodec(ffmpegPath, c, w, h);
            });
    }
    if (format == "mkv" && needsAlpha) {
        if (req == "vp9" || req == "libvpx-vp9")
            return "libvpx-vp9";
        return "ffv1";
    }
    if (req == "ffv1")
        return "ffv1";
    return selectRecordingCodec(defaults.recordCodec, width, height, [&](const std::string& c, int w, int h) {
        return probeFfmpegCodec(ffmpegPath, c, w, h);
    });
}

std::vector<std::string> buildFfmpegArgs(const std::string& ffmpegPath,
                                         const CaptureDefaults& defaults,
                                         const std::string& format,
                                         const std::string& encodeFormat,
                                         const std::string& codec,
                                         bool isAnimation,
                                         bool isApng,
                                         bool needsAlpha,
                                         int width,
                                         int height,
                                         int fps,
                                         const std::filesystem::path& outputPath) {
    std::vector<std::string> args = {ffmpegPath, "-y", "-hide_banner", "-loglevel", "error"};
    const bool vaapi = isVaapiCodec(codec);
    const bool nvenc = isNvencCodec(codec);
    if (vaapi) {
        if (const auto dev = findVaapiRenderDevice())
            args.insert(args.end(), {"-vaapi_device", *dev});
    }

    if (isAnimation) {
        args.insert(args.end(), {
            "-f", "rawvideo",
            "-pix_fmt", "rgba",
            "-video_size", std::to_string(width) + "x" + std::to_string(height),
            "-framerate", std::to_string(fps),
            "-i", "pipe:0",
            "-an",
        });
    } else {
        const auto inArgs = timestampedRgbaInputArgs();
        args.insert(args.end(), inArgs.begin(), inArgs.end());
    }

    if (format == "gif") {
        const std::string filter = needsAlpha
            ? "split[s0][s1];[s0]palettegen=stats_mode=diff:reserve_transparent=1[p];[s1][p]paletteuse=dither=bayer"
            : "split[s0][s1];[s0]palettegen=stats_mode=diff:reserve_transparent=0[p];[s1][p]paletteuse=dither=bayer";
        args.insert(args.end(), {"-vf", filter, "-loop", "0", "-r", std::to_string(fps)});
    } else if (format == "webp") {
        args.insert(args.end(), {
            "-vf", sdrVideoFilter,
            "-c:v", "libwebp_anim",
            "-pix_fmt", needsAlpha ? "yuva420p" : "yuv420p",
            "-lossless", "0",
            "-quality", "75",
            "-loop", "0",
            "-r", std::to_string(fps),
        });
    } else if (codec == "ffv1") {
        args.insert(args.end(), {
            "-c:v", "ffv1",
            "-level", "3",
            "-pix_fmt", needsAlpha ? "rgba" : "rgb24",
        });
        if (isApng)
            args.insert(args.end(), {"-r", std::to_string(fps)});
    } else if (vaapi) {
        args.insert(args.end(), {
            "-vf", sdrVaapiFilter,
            "-c:v", codec,
            "-qp", "23",
            "-color_primaries", "bt709",
            "-color_trc", "iec61966-2-1",
            "-colorspace", "bt709",
            "-color_range", "tv",
        });
    } else if (codec == "libvpx-vp9") {
        args.insert(args.end(), {
            "-vf", sdrVideoFilter,
            "-c:v", "libvpx-vp9",
            "-pix_fmt", needsAlpha ? "yuva420p" : "yuv420p",
            "-b:v", "0",
            "-crf", "30",
            "-deadline", "realtime",
            "-cpu-used", "5",
        });
        if (needsAlpha)
            args.insert(args.end(), {"-auto-alt-ref", "0"});
        args.insert(args.end(), {
            "-color_primaries", "bt709",
            "-color_trc", "iec61966-2-1",
            "-colorspace", "bt709",
            "-color_range", "tv",
        });
    } else if (nvenc) {
        args.insert(args.end(), {
            "-vf", sdrVideoFilter,
            "-c:v", codec,
            "-pix_fmt", "yuv420p",
            "-preset", "p1",
            "-cq", "23",
            "-color_primaries", "bt709",
            "-color_trc", "iec61966-2-1",
            "-colorspace", "bt709",
            "-color_range", "tv",
        });
    } else if (codec == "libsvtav1") {
        args.insert(args.end(), {
            "-vf", sdrVideoFilter,
            "-c:v", "libsvtav1",
            "-pix_fmt", "yuv420p",
            "-preset", "8",
            "-crf", "32",
            "-color_primaries", "bt709",
            "-color_trc", "iec61966-2-1",
            "-colorspace", "bt709",
            "-color_range", "tv",
        });
    } else {
        args.insert(args.end(), {
            "-vf", sdrVideoFilter,
            "-c:v", codec,
            "-pix_fmt", "yuv420p",
            "-preset", defaults.recordPreset.empty() ? "veryfast" : defaults.recordPreset,
            "-crf", "22",
            "-color_primaries", "bt709",
            "-color_trc", "iec61966-2-1",
            "-colorspace", "bt709",
            "-color_range", "tv",
        });
    }

    if (!isAnimation) {
        const auto outArgs = timestampedRgbaOutputArgs();
        args.insert(args.end(), outArgs.begin(), outArgs.end());
        if (encodeFormat == "mp4" || encodeFormat == "mov")
            args.insert(args.end(), {"-movflags", "+faststart"});
    }
    args.push_back(outputPath.string());
    return args;
}

struct SpawnedEncoder {
    pid_t pid = -1;
    int   stdinFd = -1;
    int   stderrFd = -1;
};

std::optional<SpawnedEncoder> spawnFfmpegEncoder(const std::string& ffmpegPath, std::vector<std::string> args) {
    int inPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (pipe2(inPipe, O_CLOEXEC) != 0)
        return std::nullopt;
    if (pipe2(errPipe, O_CLOEXEC) != 0) {
        close(inPipe[0]);
        close(inPipe[1]);
        return std::nullopt;
    }
    fcntl(inPipe[1], F_SETFL, fcntl(inPipe[1], F_GETFL) | O_NONBLOCK);
    fcntl(errPipe[0], F_SETFL, fcntl(errPipe[0], F_GETFL) | O_NONBLOCK);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, inPipe[0], STDIN_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO);

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc = posix_spawn(&pid, ffmpegPath.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(inPipe[0]);
    close(errPipe[1]);
    if (rc != 0) {
        close(inPipe[1]);
        close(errPipe[0]);
        return std::nullopt;
    }
    return SpawnedEncoder{.pid = pid, .stdinFd = inPipe[1], .stderrFd = errPipe[0]};
}

std::string drainStderrPipe(int fd) {
    if (fd < 0)
        return {};
    std::string out;
    char buf[1024];
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
            if (out.size() > 8192)
                out.erase(0, out.size() - 8192);
        } else {
            break;
        }
    }
    return out;
}

} // namespace

PlasmaRecorder::PlasmaRecorder(WaylandState& wayland, QObject* parent)
    : QObject(parent), m_wayland(wayland) {}

PlasmaRecorder::~PlasmaRecorder() {
    stopRecording();
    stopStateServer();
}

bool PlasmaRecorder::startStateServer(std::string* errorOut) {
    const auto sock = recordingSocketPath();
    if (sock.empty()) {
        if (errorOut) *errorOut = "recording socket path unavailable";
        return false;
    }
    return m_stateServer.start(sock, errorOut);
}

void PlasmaRecorder::stopStateServer() {
    m_stateServer.stop();
}

bool PlasmaRecorder::startFromRequestFile(const std::string& requestPath,
                                          const std::string& helperPath,
                                          const std::string& lockGeneration,
                                          std::string*       errorOut) {
    if (m_active.load() || m_finalizing.load()) {
        if (errorOut) *errorOut = "a recording is already active";
        return false;
    }

    struct stat st {};
    if (lstat(requestPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0 || st.st_size > 64 * 1024) {
        if (errorOut) *errorOut = "untrusted recording request file";
        return false;
    }

    std::ifstream in(requestPath);
    if (!in.is_open()) {
        if (errorOut) *errorOut = "could not open recording request";
        return false;
    }
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    unlink(requestPath.c_str());

    const auto decoded = decodeRecordingRequestJson(body);
    if (!decoded) {
        if (errorOut) *errorOut = "invalid recording request JSON";
        return false;
    }

    if (!findSystemProgram("ffmpeg")) {
        if (errorOut) *errorOut = "ffmpeg not found in system PATH";
        return false;
    }

    m_request = *decoded;
    m_helperPath = helperPath;
    m_lockGeneration = lockGeneration;

    const bool wantsWindowAlpha = (m_request.mode == CaptureMode::Window &&
                                   m_request.defaults.windowBackground == WindowBackground::Transparent);
    const std::string requestedFmt = m_request.defaults.recordFormat.empty()
        ? (wantsWindowAlpha ? m_request.defaults.recordTransparentFormat : std::string("mp4"))
        : m_request.defaults.recordFormat;
    m_format = normalizeRecordFormat(requestedFmt);
    m_needsAlpha = wantsWindowAlpha && formatSupportsAlpha(m_format);
    m_isAnimation = recordFormatIsImageAnimation(m_format);
    m_isApng = (m_format == "apng");

    // Pre-compute solid compositing background on the main thread (never touch QGuiApplication::palette off-thread!).
    m_compositeSolidBg = false;
    m_bgR = 24; m_bgG = 24; m_bgB = 28;
    if (m_request.mode == CaptureMode::Window && !m_needsAlpha) {
        const auto bg = m_request.defaults.windowBackground;
        if (bg == WindowBackground::White) {
            m_compositeSolidBg = true;
            m_bgR = 255; m_bgG = 255; m_bgB = 255;
        } else if (bg == WindowBackground::Black) {
            m_compositeSolidBg = true;
            m_bgR = 0; m_bgG = 0; m_bgB = 0;
        } else if (bg == WindowBackground::FollowSystem) {
            m_compositeSolidBg = true;
            const bool dark = QGuiApplication::palette().color(QPalette::Window).lightness() < 128;
            m_bgR = dark ? 24 : 245;
            m_bgG = dark ? 24 : 245;
            m_bgB = dark ? 28 : 247;
        } else if (bg == WindowBackground::Transparent) {
            // Non-alpha format fallback (e.g. mp4 with Transparent background): composite cleanly onto dark canvas.
            m_compositeSolidBg = true;
            m_bgR = 24; m_bgG = 24; m_bgB = 28;
        }
    }

    m_targetFps = static_cast<int>(std::clamp<std::int64_t>(m_request.defaults.recordFps, 1, 240));
    if (m_isAnimation && !m_isApng)
        m_targetFps = std::min(m_targetFps, 20);
    if (m_isApng)
        m_targetFps = 60;

    m_maxSeconds = m_isAnimation
        ? normalizedAnimationDuration(m_request.defaults.recordMaxSeconds)
        : static_cast<int>(std::max<std::int64_t>(0, m_request.defaults.recordMaxSeconds));

    std::string winClass, winTitle;
    std::optional<PlasmaWindow> targetWin;
    if (m_request.mode == CaptureMode::Window && !m_request.windowAddress.empty()) {
        targetWin = m_wayland.findWindow(m_request.windowAddress);
        if (targetWin) {
            winClass = targetWin->appId;
            winTitle = targetWin->title;
        }
    }

    m_finalOutputPath = chooseOutputPath(m_request.defaults, m_format, winClass, winTitle);
    if (m_isApng) {
        m_encodeOutputPath = m_finalOutputPath.parent_path() /
            (".plasmacapture-apng-" + makeSessionId() + ".mkv");
    } else {
        m_encodeOutputPath = m_finalOutputPath;
    }

    // Start optional audio capture via HyprCapture's AudioSession (never block daemon main thread!).
    m_audio.reset();
    if (!m_isAnimation && m_request.defaults.recordAudio != RecordAudio::Off && !m_helperPath.empty()) {
        const auto sh = findSystemProgram("sh").value_or("/bin/sh");
        auto audio = std::make_unique<AudioSession>();
        std::string audioErr;
        if (audio->start(m_request.defaults, m_encodeOutputPath, m_helperPath, sh, buildChildEnvironment(), audioErr)) {
            m_audio = std::move(audio);
        } else {
            std::fprintf(stderr, "plasmacapture: audio capture failed to start: %s\n", audioErr.c_str());
        }
    }

    {
        std::lock_guard lock(m_queueMutex);
        m_queue.clear();
    }
    m_firstFrameUs = -1;
    m_lastFrameUs = -1;
    m_stopping.store(false);
    m_finalizing.store(false);
    m_active.store(true);

    m_capture = std::make_unique<PipeWireCapture>();
    auto onFrame = [this](const unsigned char* rgba, int w, int h, std::int64_t tsUs) {
        onCapturedFrame(rgba, w, h, tsUs);
    };
    auto onClosed = [this](const std::string&) {
        QMetaObject::invokeMethod(this, [this] { stopRecording(); }, Qt::QueuedConnection);
    };

    std::string capErr;
    bool started = false;
    const bool includeCursor = m_request.defaults.includeCursor;

    if (m_request.mode == CaptureMode::Window && !m_request.windowAddress.empty()) {
        if (m_request.defaults.windowBackground == WindowBackground::Real) {
            Rect winGeom = targetWin ? targetWin->geometry : m_request.targetGeometry;
            if (winGeom.width > 0.0 && winGeom.height > 0.0)
                started = m_capture->startRegion(m_wayland, winGeom, 0.0, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
            if (!started) {
                m_compositeSolidBg = true;
                started = m_capture->startWindow(m_wayland, m_request.windowAddress, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
            }
        } else {
            started = m_capture->startWindow(m_wayland, m_request.windowAddress, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
        }
    } else if (m_request.mode == CaptureMode::Fullscreen) {
        const auto mons = m_wayland.monitors();
        // If fullscreen covers one output, stream that output directly; otherwise stream the combined region!
        wl_output* matchedOutput = nullptr;
        for (const auto& mon : mons) {
            if (std::abs(mon.logicalGeometry.x - m_request.targetGeometry.x) < 2.0 &&
                std::abs(mon.logicalGeometry.y - m_request.targetGeometry.y) < 2.0 &&
                std::abs(mon.logicalGeometry.width - m_request.targetGeometry.width) < 2.0 &&
                std::abs(mon.logicalGeometry.height - m_request.targetGeometry.height) < 2.0) {
                matchedOutput = mon.wlOutput;
                break;
            }
        }
        if (matchedOutput) {
            started = m_capture->startOutput(m_wayland, matchedOutput, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
        } else {
            Rect target = m_request.targetGeometry;
            if ((target.width <= 0 || target.height <= 0) && !mons.empty()) {
                double minX = mons.front().logicalGeometry.x;
                double minY = mons.front().logicalGeometry.y;
                double maxX = minX + mons.front().logicalGeometry.width;
                double maxY = minY + mons.front().logicalGeometry.height;
                for (const auto& mon : mons) {
                    minX = std::min(minX, mon.logicalGeometry.x);
                    minY = std::min(minY, mon.logicalGeometry.y);
                    maxX = std::max(maxX, mon.logicalGeometry.x + mon.logicalGeometry.width);
                    maxY = std::max(maxY, mon.logicalGeometry.y + mon.logicalGeometry.height);
                }
                target = {minX, minY, maxX - minX, maxY - minY};
            }
            if (mons.size() == 1 && mons.front().wlOutput &&
                std::abs(mons.front().logicalGeometry.width - target.width) < 2.0 &&
                std::abs(mons.front().logicalGeometry.height - target.height) < 2.0) {
                started = m_capture->startOutput(m_wayland, mons.front().wlOutput, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
            } else {
                started = m_capture->startRegion(m_wayland, target, 0.0, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
            }
        }
    } else {
        started = m_capture->startRegion(m_wayland, m_request.targetGeometry, 0.0, includeCursor, m_targetFps, onFrame, onClosed, &capErr);
    }

    if (!started) {
        m_active.store(false);
        if (m_audio) {
            m_audio->abandon();
            m_audio.reset();
        }
        m_capture.reset();
        if (errorOut) *errorOut = capErr.empty() ? "failed to start PipeWire screencast" : capErr;
        return false;
    }

    m_stateServer.begin("kwin-pipewire", m_finalOutputPath, toString(m_request.mode), m_format);
    m_encoderThread = std::jthread([this](std::stop_token st) { encoderThreadMain(st); });

    if (m_maxSeconds > 0) {
        m_maxDurationTimer = std::make_unique<QTimer>(this);
        m_maxDurationTimer->setSingleShot(true);
        connect(m_maxDurationTimer.get(), &QTimer::timeout, this, [this] { stopRecording(); });
        m_maxDurationTimer->start(m_maxSeconds * 1000);
    }

    return true;
}

void PlasmaRecorder::onCapturedFrame(const unsigned char* rgba, int width, int height, std::int64_t monotonicUs) {
    if (!m_active.load() || m_stopping.load() || !rgba || width <= 0 || height <= 0)
        return;

    std::vector<unsigned char> copy(rgba, rgba + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    if (m_needsAlpha) {
        unpremultiplyRgba(copy);
    } else if (m_compositeSolidBg) {
        compositeSolidBackground(copy, m_bgR, m_bgG, m_bgB);
    }

    {
        std::lock_guard lock(m_queueMutex);
        if (m_queue.size() >= 3)
            m_queue.pop_front();
        m_queue.push_back(QueuedFrame{
            .rgba = std::move(copy),
            .width = width,
            .height = height,
            .monotonicUs = monotonicUs,
        });
    }
    m_queueCv.notify_one();
}

void PlasmaRecorder::drainAudioMessages() {
    if (!m_audio)
        return;
    for (const auto& msg : m_audio->messages())
        std::fprintf(stderr, "plasmacapture: audio: %s\n", msg.c_str());
}

void PlasmaRecorder::encoderThreadMain(std::stop_token stopToken) {
    // Convert broken encoder pipe writes to EPIPE instead of killing the daemon with SIGPIPE.
    sigset_t sigpipe;
    sigemptyset(&sigpipe);
    sigaddset(&sigpipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &sigpipe, nullptr);

    const auto ffmpegPath = findSystemProgram("ffmpeg");
    if (!ffmpegPath) {
        QMetaObject::invokeMethod(this, [this] { finishSessionOnMainThread(false, "ffmpeg unavailable"); }, Qt::QueuedConnection);
        return;
    }

    // Wait for first frame to learn exact physical canvas dimensions.
    QueuedFrame first;
    {
        std::unique_lock lock(m_queueMutex);
        m_queueCv.wait(lock, stopToken, [this] { return !m_queue.empty() || m_stopping.load(); });
        if (m_queue.empty()) {
            QMetaObject::invokeMethod(this, [this] { finishSessionOnMainThread(false, "no frames captured"); }, Qt::QueuedConnection);
            return;
        }
        first = std::move(m_queue.front());
        m_queue.pop_front();
    }

    const int evenW = first.width & ~1;
    const int evenH = first.height & ~1;
    if (evenW < 2 || evenH < 2) {
        QMetaObject::invokeMethod(this, [this] { finishSessionOnMainThread(false, "recording dimensions too small"); }, Qt::QueuedConnection);
        return;
    }

    const std::string encodeFormat = m_isApng ? "mkv" : m_format;
    std::string codec = resolveCodec(*ffmpegPath, m_request.defaults, encodeFormat, m_isApng, m_needsAlpha, evenW, evenH);
    const std::vector<unsigned char> firstPixels = fitRgbaCanvas(first.rgba, first.width, first.height, evenW, evenH,
                                                                 m_needsAlpha, m_bgR, m_bgG, m_bgB);

    auto startEncoder = [&](const std::string& activeCodec) -> std::optional<SpawnedEncoder> {
        auto args = buildFfmpegArgs(*ffmpegPath, m_request.defaults, m_format, encodeFormat, activeCodec,
                                    m_isAnimation, m_isApng, m_needsAlpha, evenW, evenH, m_targetFps, m_encodeOutputPath);
        return spawnFfmpegEncoder(*ffmpegPath, std::move(args));
    };

    auto proc = startEncoder(codec);
    if (!proc && isHardwareCodec(codec)) {
        const std::string fallback = softwareFallbackCodec(codec, encodeFormat);
        std::fprintf(stderr, "plasmacapture: hardware encoder %s failed to spawn; falling back to %s\n",
                     codec.c_str(), fallback.c_str());
        codec = fallback;
        proc = startEncoder(codec);
    }
    if (!proc) {
        QMetaObject::invokeMethod(this, [this] { finishSessionOnMainThread(false, "failed to launch ffmpeg"); }, Qt::QueuedConnection);
        return;
    }

    bool writeOk = true;
    std::string writerErr;
    std::string ffStderr;
    bool ffOk = false;

    auto finishProcess = [&](SpawnedEncoder& p, bool okSoFar) -> bool {
        if (p.stdinFd >= 0) {
            close(p.stdinFd);
            p.stdinFd = -1;
        }
        int status = 0;
        if (p.pid > 0) {
            while (waitpid(p.pid, &status, 0) < 0 && errno == EINTR) {}
            p.pid = -1;
        }
        if (p.stderrFd >= 0) {
            ffStderr = drainStderrPipe(p.stderrFd);
            close(p.stderrFd);
            p.stderrFd = -1;
        }
        return okSoFar && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };

    m_firstFrameUs = first.monotonicUs;
    m_lastFrameUs = first.monotonicUs;
    std::vector<unsigned char> lastPixels = firstPixels;

    if (m_isAnimation) {
        // CFR rawvideo pacing for GIF, WebP (libwebp_anim), and 60fps APNG intermediate MKV.
        const std::int64_t intervalUs = std::max<std::int64_t>(1, 1'000'000 / std::max(1, m_targetFps));
        std::int64_t framesWritten = 0;
        std::int64_t nextTickUs = m_firstFrameUs + intervalUs;

        writeOk = (writeRecordingBytes(proc->stdinFd, lastPixels, stopToken) == 0);
        if (writeOk)
            ++framesWritten;

        while (writeOk) {
            {
                std::unique_lock lock(m_queueMutex);
                const std::int64_t nowUs = hyprcapture::audio::monotonicUs();
                const std::int64_t waitUs = std::max<std::int64_t>(1000, nextTickUs - nowUs);
                m_queueCv.wait_for(lock, stopToken, std::chrono::microseconds(waitUs), [this] {
                    return !m_queue.empty() || m_stopping.load();
                });
                while (!m_queue.empty()) {
                    QueuedFrame frame = std::move(m_queue.front());
                    m_queue.pop_front();
                    lastPixels = fitRgbaCanvas(frame.rgba, frame.width, frame.height, evenW, evenH,
                                               m_needsAlpha, m_bgR, m_bgG, m_bgB);
                }
                if (m_stopping.load() || stopToken.stop_requested())
                    break;
            }

            const std::int64_t nowUs = hyprcapture::audio::monotonicUs();
            int emitted = 0;
            while (writeOk && nowUs >= nextTickUs && emitted < 5) {
                writeOk = (writeRecordingBytes(proc->stdinFd, lastPixels, stopToken) == 0);
                if (writeOk)
                    ++framesWritten;
                nextTickUs += intervalUs;
                ++emitted;
            }
            if (nowUs > nextTickUs + intervalUs * 5)
                nextTickUs = nowUs + intervalUs;
        }

        // Guarantee at least 2 frames so animation containers carry valid non-zero duration.
        if (writeOk && framesWritten < 2 && !stopToken.stop_requested()) {
            writeOk = (writeRecordingBytes(proc->stdinFd, lastPixels, stopToken) == 0);
            if (writeOk)
                ++framesWritten;
        }
        m_lastFrameUs = m_firstFrameUs + framesWritten * intervalUs;
        ffOk = finishProcess(*proc, writeOk);
    } else {
        // Variable-frame-rate NUT/RGBA video stream with idle keepalives + terminal tail frame
        // so damage-driven KWin PipeWire recordings always match real wall-clock duration.
        auto runVideoLoop = [&](SpawnedEncoder& enc, const std::string& activeCodec, bool allowRetry) -> bool {
            TimestampedRgbaWriter writer;
            bool ok = writer.open(enc.stdinFd, evenW, evenH, m_targetFps, stopToken);
            if (ok)
                ok = writer.write(firstPixels, 0);
            if (!ok) {
                writerErr = writer.error();
                if (allowRetry)
                    return false;
            }

            std::int64_t lastPtsUs = 0;
            std::int64_t framesWritten = ok ? 1 : 0;

            while (ok) {
                std::optional<QueuedFrame> frame;
                {
                    std::unique_lock lock(m_queueMutex);
                    m_queueCv.wait_for(lock, stopToken, std::chrono::milliseconds(250), [this] {
                        return !m_queue.empty() || m_stopping.load();
                    });
                    if (!m_queue.empty()) {
                        frame = std::move(m_queue.front());
                        m_queue.pop_front();
                    } else if (m_stopping.load() || stopToken.stop_requested()) {
                        break;
                    }
                }

                drainAudioMessages();

                if (frame) {
                    lastPixels = fitRgbaCanvas(frame->rgba, frame->width, frame->height, evenW, evenH,
                                               m_needsAlpha, m_bgR, m_bgG, m_bgB);
                    const std::int64_t ptsUs = std::max<std::int64_t>(lastPtsUs + 1, frame->monotonicUs - m_firstFrameUs);
                    ok = writer.write(lastPixels, ptsUs);
                    if (ok) {
                        lastPtsUs = ptsUs;
                        m_lastFrameUs = m_firstFrameUs + lastPtsUs;
                        ++framesWritten;
                    }
                } else {
                    // Periodic keepalive frame during static screen periods so codecs & players
                    // have smooth keyframe/duration progress.
                    const std::int64_t nowUs = hyprcapture::audio::monotonicUs();
                    const std::int64_t ptsUs = nowUs - m_firstFrameUs;
                    if (ptsUs > lastPtsUs + 1000) {
                        ok = writer.write(lastPixels, ptsUs);
                        if (ok) {
                            lastPtsUs = ptsUs;
                            m_lastFrameUs = m_firstFrameUs + lastPtsUs;
                            ++framesWritten;
                        }
                    }
                }
                if (!ok) {
                    writerErr = writer.error();
                    if (allowRetry && framesWritten <= 2)
                        return false;
                }
            }

            // Emit terminal frame at stop wall-clock time so final held picture and container
            // duration accurately reflect the entire recording length (vital for audio muxing).
            if (ok && !stopToken.stop_requested()) {
                const std::int64_t stopElapsedUs = std::max<std::int64_t>(0, hyprcapture::audio::monotonicUs() - m_firstFrameUs);
                std::int64_t tailPts = recordingTailPts(lastPtsUs, stopElapsedUs, m_targetFps);
                if (framesWritten < 2)
                    tailPts = std::max<std::int64_t>(tailPts, lastPtsUs + std::max<std::int64_t>(1, 1'000'000 / std::max(1, m_targetFps)));
                if (tailPts > lastPtsUs) {
                    ok = writer.write(lastPixels, tailPts);
                    if (ok) {
                        lastPtsUs = tailPts;
                        m_lastFrameUs = m_firstFrameUs + lastPtsUs;
                    } else {
                        writerErr = writer.error();
                    }
                }
            }

            if (ok)
                (void)writer.finish();
            writeOk = ok;
            (void)activeCodec;
            return true;
        };

        const bool canFallback = isHardwareCodec(codec);
        const bool completed = runVideoLoop(*proc, codec, canFallback);
        ffOk = finishProcess(*proc, writeOk);

        if ((!completed || !ffOk) && canFallback && !m_stopping.load() && !stopToken.stop_requested()) {
            const std::string fallback = softwareFallbackCodec(codec, encodeFormat);
            std::fprintf(stderr, "plasmacapture: hardware encoder %s failed at runtime (%s); retrying with %s\n",
                         codec.c_str(), ffStderr.empty() ? writerErr.c_str() : ffStderr.c_str(), fallback.c_str());
            std::error_code rmEc;
            std::filesystem::remove(m_encodeOutputPath, rmEc);
            codec = fallback;
            writerErr.clear();
            ffStderr.clear();
            if (auto retryProc = startEncoder(codec)) {
                (void)runVideoLoop(*retryProc, codec, false);
                ffOk = finishProcess(*retryProc, writeOk);
            }
        }
    }

    std::error_code ec;
    const bool nonEmpty = std::filesystem::exists(m_encodeOutputPath, ec) &&
                          std::filesystem::file_size(m_encodeOutputPath, ec) > 0;

    bool finalOk = writeOk && ffOk && nonEmpty;

    if (m_audio) {
        if (finalOk) {
            m_audio->finalize(m_encodeOutputPath, m_firstFrameUs, encodeFormat);
            while (!m_audio->finished() && !stopToken.stop_requested()) {
                drainAudioMessages();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            drainAudioMessages();
            if (!m_audio->succeeded())
                std::fprintf(stderr, "plasmacapture: audio finalize reported failure; video retained at %s\n",
                             m_encodeOutputPath.c_str());
        } else {
            m_audio->abandon();
        }
    }

    if (!finalOk) {
        std::fprintf(stderr, "plasmacapture: recording failed (format=%s, codec=%s, size=%dx%d, writeOk=%d, ffOk=%d, nonEmpty=%d, writerErr=%s, ffmpeg=%s)\n",
                     m_format.c_str(), codec.c_str(), evenW, evenH, writeOk ? 1 : 0, ffOk ? 1 : 0, nonEmpty ? 1 : 0,
                     writerErr.c_str(), ffStderr.c_str());
        std::filesystem::remove(m_encodeOutputPath, ec);
    }

    const std::string err = finalOk ? std::string{} : "recording encoder failed";
    QMetaObject::invokeMethod(this, [this, finalOk, err] {
        finishSessionOnMainThread(finalOk, err);
    }, Qt::QueuedConnection);
}

bool PlasmaRecorder::stopRecording(std::string* errorOut) {
    if (!m_active.load()) {
        if (errorOut) *errorOut = "no active recording";
        return false;
    }
    if (m_stopping.exchange(true))
        return true;

    m_finalizing.store(true);
    if (m_maxDurationTimer) {
        m_maxDurationTimer->stop();
        m_maxDurationTimer.reset();
    }
    m_stateServer.beginFinalizing();
    if (m_capture) {
        m_capture->stop();
        m_capture.reset();
    }
    if (m_audio)
        m_audio->stopCapture();

    m_queueCv.notify_all();

    // Launch pending thumbnail while finalizing (if enabled and not APNG).
    if (!m_isApng && m_request.defaults.showThumbnail && !m_helperPath.empty()) {
        launchHelperPostAction("--recording-pending-socket",
                               {m_stateServer.socketPath().string(),
                                "--recording-result", m_finalOutputPath.string()});
    }
    return true;
}

void PlasmaRecorder::finishSessionOnMainThread(bool ok, const std::string& /*errorText*/) {
    if (m_maxDurationTimer) {
        m_maxDurationTimer->stop();
        m_maxDurationTimer.reset();
    }
    if (m_capture) {
        m_capture->stop();
        m_capture.reset();
    }
    if (m_encoderThread.joinable())
        m_encoderThread.join();
    m_audio.reset();

    m_active.store(false);
    m_stopping.store(false);
    m_finalizing.store(false);
    m_stateServer.clear();

    if (!ok || m_helperPath.empty())
        return;

    if (m_isApng) {
        const std::int64_t durMs = std::max<std::int64_t>(1, (m_lastFrameUs - m_firstFrameUs) / 1000);
        launchHelperPostAction("--recording-transcode-input",
                               {m_encodeOutputPath.string(),
                                "--recording-transcode-output", m_finalOutputPath.string(),
                                "--recording-transcode-alpha", m_needsAlpha ? "1" : "0",
                                "--recording-transcode-duration-ms", std::to_string(durMs)});
    } else {
        launchHelperPostAction("--recording-result", {m_finalOutputPath.string()});
    }
}

void PlasmaRecorder::launchHelperPostAction(const std::string& flag, const std::vector<std::string>& extraArgs) {
    if (m_helperPath.empty())
        return;

    const auto& d = m_request.defaults;
    std::vector<std::string> args = {
        m_helperPath,
        "--clipboard", d.clipboard ? "1" : "0",
        "--thumbnail", d.showThumbnail ? "1" : "0",
        "--thumbnail-timeout-ms", std::to_string(d.thumbnailTimeoutMs),
        "--thumbnail-monitor", d.thumbnailMonitor,
        "--thumbnail-max-width", std::to_string(d.thumbnailMaxWidth),
        "--thumbnail-max-height", std::to_string(d.thumbnailMaxHeight),
        "--thumbnail-margin", std::to_string(d.thumbnailMargin),
        "--thumbnail-rounding", std::to_string(d.thumbnailRounding),
        "--thumbnail-opacity", std::to_string(d.thumbnailOpacity),
        "--thumbnail-border-size", std::to_string(d.thumbnailBorderSize),
        "--thumbnail-position", d.thumbnailPosition,
        "--thumbnail-border-color", d.thumbnailBorderColor,
        "--thumbnail-animation", d.thumbnailAnimation ? "1" : "0",
        "--record-save-dir", d.recordSaveDir,
        "--language", d.language,
        "--notification-backend", "system",
        flag,
    };
    args.insert(args.end(), extraArgs.begin(), extraArgs.end());

    auto envVec = buildChildEnvironment();
    if (!m_lockGeneration.empty())
        envVec.push_back("HYPRCAPTURE_LOCK_GENERATION=" + m_lockGeneration);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::vector<char*> envp;
    envp.reserve(envVec.size() + 1);
    for (auto& e : envVec) envp.push_back(e.data());
    envp.push_back(nullptr);

    // Double-fork so detached UI helpers never linger as zombie processes.
    const pid_t mid = fork();
    if (mid < 0)
        return;
    if (mid == 0) {
        (void)setsid();
        const pid_t grand = fork();
        if (grand == 0) {
            const int nullIn = open("/dev/null", O_RDONLY);
            const int nullOut = open("/dev/null", O_WRONLY);
            if (nullIn >= 0) { dup2(nullIn, STDIN_FILENO); if (nullIn > 2) close(nullIn); }
            if (nullOut >= 0) { dup2(nullOut, STDOUT_FILENO); dup2(nullOut, STDERR_FILENO); if (nullOut > 2) close(nullOut); }
            execve(m_helperPath.c_str(), argv.data(), envp.data());
            _exit(127);
        }
        _exit(0);
    }
    int status = 0;
    while (waitpid(mid, &status, 0) < 0 && errno == EINTR) {}
}

} // namespace hyprcapture::plasma
