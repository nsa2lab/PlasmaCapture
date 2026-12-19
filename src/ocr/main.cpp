#include "plasma/config_store.hpp"
#include "shared/ocr_api.hpp"
#include "shared/ocr_engine.hpp"
#include "shared/ocr_scene.hpp"
#include "ocr/probe_png.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

using namespace hyprcapture;
namespace {
struct Failure : std::runtime_error {
    int code;
    Failure(int code, const std::string& text) : std::runtime_error(text), code(code) {}
};
struct Options {
    std::string command, url, keyFile, imagePath, languages, engine;
    bool help = false, json = false;
};
Options options(int argc, char** argv) {
    Options out;
    int i = 1;
    if (i < argc && std::string_view(argv[i]) == "cache") {
        if (++i >= argc) throw Failure(64, "cache requires show or clear");
        const std::string action = argv[i++];
        if (action == "--help" || action == "-h") out.help = true;
        else if (action == "show" || action == "clear") out.command = action;
        else throw Failure(64, "cache requires show or clear");
    } else if (i < argc && std::string_view(argv[i]) == "probe") {
        out.command = "probe"; ++i;
    } else if (i < argc && std::string_view(argv[i]) == "status") {
        out.command = "status"; ++i;
    } else if (i < argc && std::string_view(argv[i]) == "read") {
        out.command = "read"; ++i;
    } else if (i < argc && std::string_view(argv[i]) == "install-model") {
        out.command = "install-model"; ++i;
    }
    for (; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") out.help = true;
        else if (arg == "--url" && out.url.empty() && i + 1 < argc) out.url = argv[++i];
        else if (arg == "--key-file" && out.command == "probe" && out.keyFile.empty() && i + 1 < argc) out.keyFile = argv[++i];
        else if (arg == "--json" && out.command == "read") out.json = true;
        else if ((arg == "--lang" || arg == "-l") && (out.command == "read" || out.command == "probe") && out.languages.empty() && i + 1 < argc) out.languages = argv[++i];
        else if (arg == "--engine" && (out.command == "read" || out.command == "probe") && out.engine.empty() && i + 1 < argc) out.engine = argv[++i];
        else if (out.command == "read" && out.imagePath.empty() && !arg.starts_with("-")) out.imagePath = std::string(arg);
        else throw Failure(64, "invalid arguments; see --help");
        if ((arg == "--url" && out.url.empty()) || (arg == "--key-file" && out.keyFile.empty()) ||
            ((arg == "--lang" || arg == "-l") && out.languages.empty()) || (arg == "--engine" && out.engine.empty()))
            throw Failure(64, "option requires a nonempty value");
    }
    if (out.command == "read" && !out.help && out.imagePath.empty())
        throw Failure(64, "read requires an input PNG path; see --help");
    if (out.command.empty() && !out.help)
        throw Failure(64, "expected read, status, install-model, probe, cache show, or cache clear; see --help");
    return out;
}
std::string keyFile(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat st{};
    if (fd < 0) throw Failure(1, "could not open key file");
    const bool safe = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        (st.st_mode & 0777) == 0600 && st.st_size >= 0 && st.st_size <= 65536;
    std::string value;
    if (safe) {
        char buffer[4096];
        for (;;) {
            const auto n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { close(fd); throw Failure(1, "could not read key file"); }
            if (!n) break;
            if (value.size() + n > 65536) { close(fd); throw Failure(1, "key file exceeds limit"); }
            value.append(buffer, n);
        }
    }
    close(fd);
    if (!safe) throw Failure(1, "key file must be a regular owned 0600 file, at most 65536 bytes");
    if (value.ends_with('\n')) { value.pop_back(); if (value.ends_with('\r')) value.pop_back(); }
    return value;
}
struct Sample {
    std::string path;
    ~Sample() { if (!path.empty()) unlink(path.c_str()); }
    void create() {
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        std::error_code ec;
        const auto base = runtime && std::filesystem::path(runtime).is_absolute() ? std::filesystem::path(runtime) :
            std::filesystem::temp_directory_path(ec);
        if (ec || base.empty()) throw Failure(1, "could not find a probe temporary directory");
        auto pattern = (base / "hyprcapture-ocr-probe-XXXXXX").string();
        const int fd = mkstemp(pattern.data());
        if (fd < 0) throw Failure(1, "could not create probe image");
        path = pattern;
        std::size_t at = 0;
        while (at < OcrProbePng.size()) {
            const auto n = write(fd, OcrProbePng.data() + at, OcrProbePng.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { close(fd); throw Failure(1, "could not write probe image"); }
            at += n;
        }
        close(fd);
    }
};
int execute(const Options& opts) {
    if (opts.help) {
        std::cout << "Usage:\n"
                     "  plasmacapture-ocr read <IMAGE.png> [--json] [--lang LANGS] [--engine auto|scene|tesseract|paddleocr|command]\n"
                     "  plasmacapture-ocr status\n"
                     "  plasmacapture-ocr install-model\n"
                     "  plasmacapture-ocr probe [--engine ENGINE] [--lang LANGS] [--url URL] [--key-file FILE]\n"
                     "  plasmacapture-ocr cache show [--url URL]\n"
                     "  plasmacapture-ocr cache clear [--url URL]\n"
                     "install-model downloads & SHA-256 verifies the offline PP-OCRv5 scene-text model (~12.3 MiB).\n"
                     "Without --url, probe tests the configured OCR engine from ~/.config/plasmacapture/config.ini.\n"
                     "Key files must be owned 0600 files. Probe ignores the API cache.\n";
        return 0;
    }
    if (opts.command == "install-model") {
        const auto before = querySceneOcrStatus();
        if (!before.compiled)
            throw Failure(1, "PlasmaCapture was built without ONNX Runtime support");
        std::cout << "Installing offline PP-OCRv5 scene-text OCR model (" << before.activeModel
                  << ", " << std::fixed << std::setprecision(1)
                  << (static_cast<double>(before.downloadBytes) / (1024.0 * 1024.0))
                  << " MiB) into " << before.modelPath << "...\n";
        std::string lastFile;
        int lastPct = -1;
        std::string err;
        const bool ok = installSceneOcrModel(err, [&](std::uint64_t done, std::uint64_t total, std::string_view file) {
            const int pct = total ? static_cast<int>((done * 100ULL) / total) : 0;
            if (file != lastFile || pct >= lastPct + 10 || pct == 100) {
                lastFile = std::string(file);
                lastPct = pct;
                std::cout << "  [" << std::setw(3) << pct << "%] " << file << '\n' << std::flush;
            }
        });
        if (!ok) throw Failure(1, err);
        hyprcapture::plasma::ensureDefaultConfigFile();
        const auto after = querySceneOcrStatus();
        std::cout << "Verified and installed " << after.activeModel << " at " << after.modelPath << '\n';
        return 0;
    }
    if (opts.command == "status") {
        const auto detected = hyprcapture::plasma::detectOcrDefaults();
        const auto cfg = hyprcapture::plasma::loadDaemonConfig();
        const auto scene = querySceneOcrStatus();
        std::string activeResolved = cfg.defaults.ocr.engine;
        if (activeResolved == "auto") {
            activeResolved = scene.available ? "scene" : detected.resolvedEngine;
        }
        nlohmann::json out = {
            {"config_path", hyprcapture::plasma::configFilePath().string()},
            {"detected", {
                {"available", detected.available || scene.available},
                {"mode", detected.available || scene.available ? "both" : detected.mode},
                {"engine", detected.engine},
                {"resolved_engine", scene.available ? "scene" : detected.resolvedEngine},
                {"languages", detected.languages},
                {"available_languages", detected.availableLanguages},
            }},
            {"configured", {
                {"mode", cfg.defaults.ocr.mode},
                {"engine", cfg.defaults.ocr.engine},
                {"resolved_engine", activeResolved},
                {"languages", cfg.defaults.ocr.languages},
                {"timeout", cfg.defaults.ocr.timeout},
                {"api_url_set", !cfg.defaults.ocr.apiUrl.empty()},
            }},
            {"scene_ocr", {
                {"compiled", scene.compiled},
                {"available", scene.available},
                {"model_installed", scene.modelInstalled},
                {"can_install_model", scene.canInstallModel},
                {"model", scene.activeModel},
                {"model_path", scene.modelPath},
                {"download_bytes", scene.downloadBytes},
                {"detail", scene.detail},
            }},
        };
        std::cout << out.dump(2) << '\n';
        return 0;
    }
    if (opts.command == "read") {
        const auto cfg = hyprcapture::plasma::loadDaemonConfig();
        OcrConfig config = cfg.defaults.ocr;
        if (config.mode == "off") {
            const auto detected = hyprcapture::plasma::detectOcrDefaults();
            if (detected.available) {
                config.engine = detected.engine;
                config.languages = detected.languages;
            }
        }
        config.mode = "both";
        if (!opts.engine.empty()) config.engine = opts.engine;
        if (!opts.languages.empty()) config.languages = opts.languages;
        if (const auto err = validateOcrConfig(config); !err.empty())
            throw Failure(64, err);
        const auto result = runOcrEngine(opts.imagePath, config);
        if (!result) throw Failure(1, result.error);
        const std::string text = joinOcrText(result.results);
        if (opts.json) {
            nlohmann::json lines = nlohmann::json::array();
            for (const auto& line : result.results) {
                nlohmann::json poly = nlohmann::json::array();
                for (const auto& p : line.poly) poly.push_back({p.x, p.y});
                nlohmann::json words = nlohmann::json::array();
                for (const auto& w : line.words) {
                    nlohmann::json wpoly = nlohmann::json::array();
                    for (const auto& p : w.poly) wpoly.push_back({p.x, p.y});
                    nlohmann::json wobj = {{"text", w.text}, {"poly", std::move(wpoly)}};
                    if (w.conf) wobj["conf"] = *w.conf;
                    words.push_back(std::move(wobj));
                }
                nlohmann::json lobj = {
                    {"text", line.text},
                    {"poly", std::move(poly)},
                    {"words", std::move(words)},
                };
                if (line.conf) lobj["conf"] = *line.conf;
                lines.push_back(std::move(lobj));
            }
            nlohmann::json out = {
                {"engine", config.engine},
                {"languages", config.languages},
                {"text", text},
                {"lines", std::move(lines)},
            };
            if (!result.warning.empty()) out["warning"] = result.warning;
            std::cout << out.dump(2) << '\n';
        } else {
            std::cout << text;
            if (!text.empty() && !text.ends_with('\n')) std::cout << '\n';
        }
        return 0;
    }
    if (opts.command == "show" || opts.command == "clear") {
        const auto filter = opts.url.empty() ? std::optional<std::string_view>{} : opts.url;
        const auto view = opts.command == "show" ? detail::ocrApiCacheShow() : detail::ocrApiCacheClear(filter);
        if (!view) throw Failure(1, view.error);
        if (view.entries.empty()) std::cout << "No cached entries.\n";
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        for (const auto& entry : view.entries) {
            if (opts.command == "clear") std::cout << "Removed ";
            else std::cout << (!opts.url.empty() && detail::ocrApiUrlHash(opts.url) == entry.hash ? "* " : "  ");
            std::cout << entry.hash.substr(0,12) << " " << entry.format;
            if (entry.rejectedAt > 0) {
                const auto age = now - entry.rejectedAt;
                std::cout << " word-box-parameter=rejected age=" << age << "s expires-in=" << (age >= 0 && age < 86400 ? 86400-age : 0) << "s";
            } else std::cout << " word-box-parameter=probe-on-next-call";
            std::cout << '\n';
        }
        return 0;
    }
    OcrConfig config;
    bool apiProbe = !opts.url.empty();
    if (apiProbe) {
        config.mode = "capture";
        config.engine = "paddleocr";
        config.apiUrl = opts.url;
    } else {
        const auto cfg = hyprcapture::plasma::loadDaemonConfig();
        config = cfg.defaults.ocr;
        if (config.mode == "off") {
            const auto detected = hyprcapture::plasma::detectOcrDefaults();
            if (detected.available) {
                config.engine = detected.engine;
                config.languages = detected.languages;
            }
        }
        config.mode = "capture";
        if (!opts.engine.empty()) config.engine = opts.engine;
        if (!opts.languages.empty()) config.languages = opts.languages;
        if (const auto err = validateOcrConfig(config); !err.empty())
            throw Failure(64, err);
        apiProbe = (config.engine == "paddleocr" && !config.apiUrl.empty());
    }
    if (!opts.keyFile.empty()) config.apiKey = keyFile(opts.keyFile);
    Sample sample; sample.create();
    const auto start = std::chrono::steady_clock::now();
    const auto result = runOcrEngine(sample.path, config, {}, true);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
    if (!result) throw Failure(1, result.error);
    std::size_t words = 0;
    for (const auto& line : result.results) words += line.words.size();
    if (apiProbe) {
        std::cout << "format: " << result.apiFormat << "\nword boxes: " << (words ? "yes" : "not returned")
                  << "\nlines: " << result.results.size() << "\nwords: " << words << "\nlatency: " << elapsed << " ms\n";
    } else {
        const std::string resolved = (config.engine == "auto")
            ? (querySceneOcrStatus().available ? "scene" : "tesseract")
            : config.engine;
        std::cout << "engine: " << config.engine;
        if (config.engine == "auto") std::cout << " (resolved: " << resolved << ")";
        if (resolved == "tesseract") std::cout << "\nlanguages: " << config.languages;
        std::cout << "\nword boxes: " << (words ? "yes" : "not returned")
                  << "\nlines: " << result.results.size() << "\nwords: " << words
                  << "\ntext: " << joinOcrText(result.results) << "\nlatency: " << elapsed << " ms\n";
    }
    return 0;
}
}
int main(int argc, char** argv) {
    try { return execute(options(argc, argv)); }
    catch (const Failure& e) { std::cerr << "plasmacapture-ocr: " << e.what() << '\n'; return e.code; }
    catch (...) { std::cerr << "plasmacapture-ocr: operation failed\n"; return 1; }
}
