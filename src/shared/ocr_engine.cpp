#include "shared/ocr_engine.hpp"
#include "shared/ocr_api.hpp"
#include "shared/ocr_scene.hpp"
#include "shared/process_environment.hpp"
#include "shared/supervised_process.hpp"
#include "shared/trusted_path.hpp"

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ;

namespace hyprcapture {
namespace {
struct Fd {
    int value = -1;
    ~Fd() { reset(); }
    void reset() { if (value >= 0) close(value); value = -1; }
};

bool pipe(Fd& reader, Fd& writer) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
    // The fixed supervisor reserves fd 3. Keep every action source above it.
    reader.value = fcntl(fds[0], F_DUPFD_CLOEXEC, 4);
    writer.value = fcntl(fds[1], F_DUPFD_CLOEXEC, 4);
    close(fds[0]); close(fds[1]);
    return reader.value >= 0 && writer.value >= 0;
}

std::vector<std::string> searchDirectories() {
    std::vector<std::string> dirs;
    const auto add = [&](std::string_view directory) {
        if (directory.empty() || directory.front() != '/') return;
        std::error_code ec;
        const auto canonical = std::filesystem::canonical(directory, ec);
        if (!ec && security::parentChainTrusted(canonical / "program")) dirs.push_back(canonical.string());
    };
    if (const char* path = std::getenv("PATH")) {
        std::string_view remaining(path);
        while (!remaining.empty()) {
            const auto end = remaining.find(':');
            const auto part = remaining.substr(0, end);
            // No cwd search, and no group/other-writable path components.
            add(part);
            if (end == remaining.npos) break;
            remaining.remove_prefix(end + 1);
        }
    }
#ifdef HYPRCAPTURE_TRUSTED_BIN_DIRS
    std::string_view extra(HYPRCAPTURE_TRUSTED_BIN_DIRS);
    while (!extra.empty()) {
        const auto end = extra.find(':');
        add(extra.substr(0, end));
        if (end == extra.npos) break;
        extra.remove_prefix(end + 1);
    }
#endif
    for (const auto* dir : {"/run/current-system/sw/bin", "/nix/var/nix/profiles/default/bin", "/usr/local/bin", "/usr/bin", "/bin"})
        add(dir);
    return dirs;
}

std::string executable(const std::string& program) {
    if (program.find('/') != program.npos) {
        const auto trusted = security::trustedExecutablePath(program);
        return trusted.value_or("");
    }
    for (const auto& dir : searchDirectories())
        if (auto trusted = security::trustedExecutablePath((std::filesystem::path(dir) / program).string())) return *trusted;
    return {};
}

std::vector<std::string> environment() {
    std::vector<std::string> env;
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        const auto eq = value.find('=');
        const auto name = value.substr(0, eq);
        const auto val = eq == std::string_view::npos ? std::string_view{} : value.substr(eq + 1);
        if (desktopEnvironmentNameAllowed(name) || (name == "TESSDATA_PREFIX" && !val.empty() && val.front() == '/'))
            env.emplace_back(value);
    }
    std::string path = "PATH=";
    for (const auto& dir : searchDirectories()) { if (path.size() > 5) path += ':'; path += dir; }
    env.push_back(std::move(path));
    return env;
}

std::string firstDiagnosticLine(std::string_view stderrText) {
    std::string fallback;
    std::size_t pos = 0;
    while (pos < stderrText.size()) {
        const auto end = stderrText.find_first_of("\r\n", pos);
        const auto line = stderrText.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
        if (!line.empty()) {
            if (fallback.empty())
                fallback = std::string(line.substr(0, std::min<std::size_t>(line.size(), 1024)));
            if (!line.starts_with("Estimating resolution") &&
                !line.starts_with("Warning: Invalid resolution") &&
                !line.starts_with("Detected ")) {
                return std::string(line.substr(0, std::min<std::size_t>(line.size(), 1024)));
            }
        }
        if (end == std::string_view::npos)
            break;
        pos = end + 1;
    }
    return fallback;
}

detail::OcrProcessOutput run(std::vector<std::string> args, std::chrono::milliseconds timeout, std::stop_token stop, int inputFd = -1, std::size_t outputLimit = OcrMaxBytes) {
    if (stop.stop_requested()) return {{}, "OCR cancelled"};
    const std::string requestedProgram = args[0];
    args[0] = executable(requestedProgram);
    const auto shell = executable("sh");
    if (shell.empty()) return {{}, "OCR supervisor shell not found or not trusted"};
    if (args[0].empty()) return {{}, "OCR engine not found: " + requestedProgram};
    Fd output, outputWriter, errors, errorWriter;
    if (!pipe(output, outputWriter) || !pipe(errors, errorWriter)) return {{}, "OCR pipe creation failed"};
    if (fcntl(output.value, F_SETFL, O_NONBLOCK) < 0 || fcntl(errors.value, F_SETFL, O_NONBLOCK) < 0)
        return {{}, "OCR nonblocking pipe setup failed"};
    auto env = environment();
    std::vector<char*> envp;
    for (auto& entry : env) envp.push_back(entry.data());
    envp.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error) return {{}, "OCR spawn actions failed: " + std::string(std::strerror(error))};
    error = posix_spawn_file_actions_adddup2(&actions, outputWriter.value, STDOUT_FILENO);
    if (!error) error = posix_spawn_file_actions_adddup2(&actions, errorWriter.value, STDERR_FILENO);
    if (!error) error = inputFd >= 0 ? posix_spawn_file_actions_adddup2(&actions, inputFd, STDIN_FILENO) :
                                     posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    SupervisedProcess process;
    if (!error) process = spawnSupervisedProcess(shell, args, envp.data(), actions, true);
    posix_spawn_file_actions_destroy(&actions);
    if (error || process.spawnError) return {{}, "OCR spawn failed: " + std::string(std::strerror(error ? error : process.spawnError))};
    outputWriter.reset(); errorWriter.reset();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string stdoutText, stderrText, failure;
    bool statusClosed = false;
    while (output.value >= 0 || errors.value >= 0 || !statusClosed) {
        if (stop.stop_requested()) { failure = "OCR cancelled"; break; }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) { failure = "OCR timed out (ocr_timeout=" + (timeout.count() % 1000 == 0 ? std::to_string(timeout.count() / 1000) : std::to_string(timeout.count() / 1000.0)) + "s)"; break; }
        pollfd fds[] = {{output.value, POLLIN, 0}, {errors.value, POLLIN, 0}, {statusClosed ? -1 : process.statusFd, 0, 0}};
        const int ready = poll(fds, 3, static_cast<int>(std::min<std::int64_t>(remaining, 100)));
        if (ready < 0) {
            if (errno == EINTR) continue;
            failure = "OCR poll failed"; break;
        }
        if (fds[2].revents & POLLHUP) statusClosed = true;
        for (int i = 0; i < 2; ++i) {
            auto& fd = i == 0 ? output : errors;
            auto& text = i == 0 ? stdoutText : stderrText;
            if (fd.value < 0 || !fds[i].revents) continue;
            std::array<char, 8192> buffer;
            const auto count = read(fd.value, buffer.data(), buffer.size());
            if (count > 0) {
                const auto limit = i == 0 ? outputLimit : std::size_t(64 * 1024);
                const auto available = limit - text.size();
                text.append(buffer.data(), std::min<std::size_t>(count, available));
                if (static_cast<std::size_t>(count) > available) failure = i == 0 ? "OCR stdout exceeds 8 MiB" : "OCR stderr exceeds 64 KiB";
            } else if (count == 0) fd.reset();
            else if (errno != EAGAIN && errno != EINTR) { failure = "OCR pipe read failed"; fd.reset(); }
        }
        if (!failure.empty()) break;
    }
    // Also remove descendants that closed stdio before the engine returned.
    kill(-process.pid, SIGKILL);
    const auto status = waitSupervisedProcess(process);
    if (failure.empty() && (!status || *status != 0))
        failure = status ? "OCR exited with status " + std::to_string(*status) : "OCR supervisor returned no exit status";
    if (!failure.empty()) {
        const auto first = firstDiagnosticLine(stderrText);
        if (!first.empty()) failure += ": " + first;
        return {{}, std::move(failure), status.value_or(-1)};
    }
    return {std::move(stdoutText), {}};
}

struct PrivateDirectory {
    std::filesystem::path path;
    ~PrivateDirectory() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
    bool create() {
        // Prefer the caller's private runtime directory. /tmp is safe with
        // mkdtemp's atomic 0700 creation, independent of the process umask.
        std::string base = "/tmp";
        if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
            struct stat st{};
            if (*runtime == '/' && lstat(runtime, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0077))
                base = runtime;
        }
        auto pattern = base + "/hyprcapture-ocr-XXXXXX";
        if (!mkdtemp(pattern.data())) return false;
        path = pattern;
        return true;
    }
};

OcrResponse readPaddle(const std::filesystem::path& file) {
    Fd fd{open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid())
        return {{}, "paddleocr result is missing or not a regular owned file: " + file.filename().string()};
    if (st.st_size < 0 || st.st_size > static_cast<off_t>(OcrMaxBytes)) return {{}, "paddleocr JSON exceeds 8 MiB"};
    std::string input;
    std::array<char, 8192> buffer;
    for (;;) {
        const auto count = read(fd.value, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return {{}, "paddleocr result read failed"};
        if (!count) break;
        if (input.size() + count > OcrMaxBytes) return {{}, "paddleocr JSON exceeds 8 MiB"};
        input.append(buffer.data(), count);
    }
    return parsePaddleOcrJson(input);
}

struct Rect2D {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    double area() const { return std::max(0.0, x1 - x0) * std::max(0.0, y1 - y0); }
};

Rect2D boundingRectOf(const std::vector<OcrPoint>& poly) {
    if (poly.empty()) return {};
    Rect2D r{poly[0].x, poly[0].y, poly[0].x, poly[0].y};
    for (const auto& p : poly) {
        r.x0 = std::min(r.x0, p.x); r.y0 = std::min(r.y0, p.y);
        r.x1 = std::max(r.x1, p.x); r.y1 = std::max(r.y1, p.y);
    }
    return r;
}

double boxOverlapRatio(const Rect2D& a, const Rect2D& b, double& minContainment) {
    const double ix0 = std::max(a.x0, b.x0), iy0 = std::max(a.y0, b.y0);
    const double ix1 = std::min(a.x1, b.x1), iy1 = std::min(a.y1, b.y1);
    const double inter = std::max(0.0, ix1 - ix0) * std::max(0.0, iy1 - iy0);
    if (inter <= 0.0) {
        minContainment = 0.0;
        return 0.0;
    }
    const double aa = a.area(), ba = b.area();
    const double minArea = std::min(aa, ba);
    minContainment = minArea > 1e-6 ? inter / minArea : 0.0;
    const double uni = aa + ba - inter;
    return uni > 1e-6 ? inter / uni : 0.0;
}

std::size_t countMeaningfulText(const OcrResponse& resp, double& meanConf) {
    std::size_t chars = 0;
    double confSum = 0.0;
    std::size_t confCount = 0;
    for (const auto& line : resp.results) {
        for (unsigned char c : line.text) {
            if (c >= 0x80 || std::isalnum(c)) ++chars;
        }
        if (line.conf) {
            confSum += *line.conf;
            ++confCount;
        }
    }
    meanConf = confCount ? confSum / static_cast<double>(confCount) : 0.0;
    return chars;
}

bool lineHasAlnum(std::string_view text) {
    for (unsigned char c : text) {
        if (c >= 0x80 || std::isalnum(c)) return true;
    }
    return false;
}

void scaleOcrCoords(OcrResponse& resp, double invScale, int origW, int origH) {
    auto fixPoly = [&](std::vector<OcrPoint>& poly) {
        for (auto& p : poly) {
            p.x = std::clamp(p.x * invScale, 0.0, static_cast<double>(origW));
            p.y = std::clamp(p.y * invScale, 0.0, static_cast<double>(origH));
        }
    };
    for (auto& line : resp.results) {
        fixPoly(line.poly);
        for (auto& word : line.words) fixPoly(word.poly);
    }
}

void mergeTesseractLines(OcrResponse& base, OcrResponse&& extra) {
    for (auto& cand : extra.results) {
        const double candConf = cand.conf.value_or(0.0);
        if (candConf < 0.45 || !lineHasAlnum(cand.text)) continue;
        const Rect2D candBox = boundingRectOf(cand.poly);
        if (candBox.area() < 16.0) continue;

        bool matched = false;
        for (auto& existing : base.results) {
            double containment = 0.0;
            const double iou = boxOverlapRatio(boundingRectOf(existing.poly), candBox, containment);
            if (iou >= 0.35 || containment >= 0.55) {
                matched = true;
                const double exConf = existing.conf.value_or(0.0);
                if (candConf > exConf + 0.12 && cand.text.size() >= existing.text.size()) {
                    existing = std::move(cand);
                }
                break;
            }
        }
        if (!matched && base.results.size() < OcrMaxResults) {
            base.results.push_back(std::move(cand));
        }
    }
}

OcrResponse runTesseractWithSceneFallback(const std::filesystem::path& image,
                                          const OcrConfig& config,
                                          std::stop_token stop) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(config.timeout);
    auto remainingMs = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    };

    auto output = run({"tesseract", image.string(), "stdout", "-l", config.languages, "tsv"},
                      std::chrono::seconds(config.timeout), stop);
    if (!output.error.empty()) return {{}, output.error};
    auto base = parseTesseractTsv(output.out);
    if (!base) return base;

    // If standard document layout analysis (--psm 3) missed sparse / photo / light-on-dark text,
    // run OpenCV CLAHE + inverted-luminance contrast passes with sparse text mode (--psm 11)
    // and merge non-overlapping confident lines.
    double meanConf = 0.0;
    const std::size_t chars = countMeaningfulText(base, meanConf);
    if (!base.results.empty() && chars >= 4 && meanConf >= 0.58)
        return base;
    if (stop.stop_requested() || remainingMs().count() < 1500)
        return base;

    int width = 0, height = 0;
    std::vector<std::uint8_t> bgrData;
    std::string decErr;
    if (!detail::decodePngToBgr(image, width, height, bgrData, decErr))
        return base;

    PrivateDirectory temporary;
    if (!temporary.create())
        return base;

    cv::Mat bgr(height, width, CV_8UC3, bgrData.data());
    cv::Mat lab;
    cv::cvtColor(bgr, lab, cv::COLOR_BGR2Lab);
    std::vector<cv::Mat> labPlanes;
    cv::split(lab, labPlanes);

    cv::Mat enhanced;
    auto clahe = cv::createCLAHE(3.0, cv::Size(8, 8));
    clahe->apply(labPlanes[0], enhanced);

    double scale = 1.0;
    if (std::max(width, height) < 1000) {
        scale = 2.0;
        cv::Mat up;
        cv::resize(enhanced, up, cv::Size(width * 2, height * 2), 0, 0, cv::INTER_CUBIC);
        enhanced = std::move(up);
    }

    cv::Mat inverted;
    cv::bitwise_not(enhanced, inverted);

    const auto runPass = [&](const cv::Mat& grayMat, const char* filename) {
        if (stop.stop_requested()) return;
        const auto rem = remainingMs();
        if (rem.count() < 1000) return;
        const auto pngPath = temporary.path / filename;
        std::string encErr;
        if (!detail::encodePngFile(pngPath, grayMat.cols, grayMat.rows, 1,
                                   grayMat.data, grayMat.step, encErr)) {
            return;
        }
        auto passOut = run({"tesseract", pngPath.string(), "stdout", "-l", config.languages, "--psm", "11", "tsv"},
                           rem, stop);
        if (!passOut.error.empty()) return;
        auto parsed = parseTesseractTsv(passOut.out);
        if (!parsed) return;
        if (scale != 1.0) scaleOcrCoords(parsed, 1.0 / scale, width, height);
        mergeTesseractLines(base, std::move(parsed));
    };

    runPass(enhanced, "clahe.png");
    runPass(inverted, "inv.png");
    return base;
}
} // namespace

detail::OcrProcessOutput detail::ocrReadHyprlandOption(std::string_view name) {
    return run({"hyprctl", "getoption", "-j", std::string(name)}, std::chrono::seconds(5), {});
}

OcrCommand splitOcrCommand(std::string_view command, std::string_view image) {
    if (command.size() > 65536 || command.find('\0') != command.npos || image.find('\0') != image.npos)
        return {{}, "ocr_command is too long or contains NUL"};
    OcrCommand result;
    std::string word;
    char quote = 0;
    bool escaped = false, started = false;
    auto finish = [&] {
        if (!started) return;
        if (word.starts_with("~/")) {
            if (const char* home = std::getenv("HOME")) word.replace(0, 1, home);
        }
        std::size_t at = 0;
        while ((at = word.find("{image}", at)) != word.npos) {
            word.replace(at, 7, image); at += image.size();
        }
        result.argv.push_back(std::move(word)); word.clear(); started = false;
    };
    for (char c : command) {
        if (escaped) { word += c; escaped = false; continue; }
        if (c == '\\' && quote != '\'') { escaped = true; started = true; continue; }
        if (quote) {
            if (c == quote) quote = 0;
            else word += c;
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; started = true; }
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') finish();
        else { word += c; started = true; }
    }
    if (quote || escaped) return {{}, "ocr_command has an unmatched quote or trailing backslash"};
    finish();
    if (result.argv.empty() || result.argv[0].empty()) return {{}, "ocr_command must name an executable"};
    return result;
}

OcrResponse runOcrEngine(const std::filesystem::path& png, const OcrConfig& config, std::stop_token stop, bool ignoreApiCache) {
    if (stop.stop_requested()) return {{}, "OCR cancelled"};
    if (const auto error = validateOcrConfig(config); !error.empty()) return {{}, error};
    if (config.mode == "off") return {{}, "OCR is disabled: set ocr_mode"};
    std::error_code ec;
    const auto image = std::filesystem::absolute(png, ec);
    struct stat st{};
    if (ec || image.string().find('\0') != std::string::npos || stat(image.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || access(image.c_str(), R_OK) != 0)
        return {{}, "OCR input PNG is not a readable regular file"};
    std::string activeEngine = config.engine;
    if (activeEngine == "auto") {
        if (querySceneOcrStatus().available) {
            return runSceneOcr(image, config, stop);
        }
        if (!executable("tesseract").empty()) {
            activeEngine = "tesseract";
        } else if (!executable("paddleocr").empty()) {
            activeEngine = "paddleocr";
        } else {
            return {{}, "No OCR engine available. Install PP-OCRv5 scene-text model (plasmacapture-ocr install-model) or tesseract"};
        }
    }
    if (activeEngine == "scene") {
        return runSceneOcr(image, config, stop);
    }

    std::vector<std::string> args;
    PrivateDirectory temporary;
    if (activeEngine == "paddleocr" && !config.apiUrl.empty()) {
        if (executable("curl").empty()) return {{}, "OCR API needs curl"};
        if (!temporary.create()) return {{}, "OCR API private directory creation failed"};
        return detail::runOcrApi(image, config, temporary.path, stop, [&](auto remaining, int input) {
            return run({"curl", "-q", "-K", "-"}, remaining, stop, input, OcrMaxBytes + 4);
        }, std::chrono::system_clock::now, ignoreApiCache);
    }
    if (activeEngine == "tesseract") {
        return runTesseractWithSceneFallback(image, config, stop);
    }
    if (activeEngine == "paddleocr") {
        if (!temporary.create()) return {{}, "paddleocr private directory creation failed"};
        args = {"paddleocr", "ocr", "-i", image.string(), "--save_path", temporary.path.string(),
                "--use_doc_orientation_classify", "False", "--use_doc_unwarping", "False",
                "--use_textline_orientation", "False", "--enable_mkldnn", "False", "--return_word_box", "True"};
        // Paddle 3.x's recognition pipeline does not accept Tesseract language
        // expressions. Its CLI/model selection is described in docs/ocr.md.
    } else {
        auto parsed = splitOcrCommand(config.command, image.string());
        if (!parsed) return {{}, parsed.error};
        args = std::move(parsed.argv);
    }
    auto output = run(std::move(args), std::chrono::seconds(config.timeout), stop);
    if (!output.error.empty()) return {{}, output.error};
    if (activeEngine == "paddleocr") return readPaddle(temporary.path / (image.stem().string() + "_res.json"));
    if (config.output == "json") return parseOcrJsonLines(output.out);
    OcrResponse response;
    response.results.push_back({std::move(output.out), {}, {}, OcrLevel::Line});
    return response;
}

} // namespace hyprcapture
