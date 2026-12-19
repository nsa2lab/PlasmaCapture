#include "shared/translate_engine.hpp"

#include "shared/process_environment.hpp"
#include "shared/supervised_process.hpp"
#include "shared/trusted_path.hpp"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
#include <ctranslate2/translator.h>
#include <sentencepiece_processor.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

extern char** environ;

namespace hyprcapture {
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxHttpBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxCmdBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaxSegmentBytes = 320;

struct Fd {
    int value = -1;
    ~Fd() { reset(); }
    void reset() {
        if (value >= 0) close(value);
        value = -1;
    }
};

struct ModelAsset {
    const char* name;
    std::uint64_t size;
    const char* sha256;
};

struct ModelPreset {
    const char* id;
    const char* repo;
    const char* commit;
    std::uint64_t totalBytes;
    std::array<ModelAsset, 4> files;
};

// Immutable commit-pinned and SHA-256-verified CTranslate2 INT8 NLLB-200 model presets.
// sentencepiece.bpe.model matches facebook/nllb-200-distilled-600M byte-for-byte.
constexpr ModelPreset kPresetNllb600M{
    "nllb-600m",
    "JustFrederik/nllb-200-distilled-600M-ct2-int8",
    "302d78f00e6fdb50a1064059df7c392b735e9d05",
    630016302ULL,
    {{
        {"config.json", 159ULL, "0c2f6fa2057c7264d052fb4a62ba3476eeae70487acddfa8e779a53a00cbf44c"},
        {"shared_vocabulary.txt", 2568098ULL, "a132a83330f45514c2476eb81d1d69b3c41762264d16ce0a7ea982e5d6c728e5"},
        {"sentencepiece.bpe.model", 4852054ULL, "14bb8dfb35c0ffdea7bc01e56cea38b9e3d5efcdcb9c251d6b40538e1aab555a"},
        {"model.bin", 622595991ULL, "ed1beaf75134de7505315a5223162f56acff397eff6b50638a500d3936fe707b"},
    }},
};

constexpr ModelPreset kPresetNllb1_3B{
    "nllb-1.3b",
    "JustFrederik/nllb-200-distilled-1.3B-ct2-int8",
    "30c36268408177b0fce2bfcfa205d877accd327d",
    1389247398ULL,
    {{
        {"config.json", 159ULL, "0c2f6fa2057c7264d052fb4a62ba3476eeae70487acddfa8e779a53a00cbf44c"},
        {"shared_vocabulary.txt", 2568098ULL, "a132a83330f45514c2476eb81d1d69b3c41762264d16ce0a7ea982e5d6c728e5"},
        {"sentencepiece.bpe.model", 4852054ULL, "14bb8dfb35c0ffdea7bc01e56cea38b9e3d5efcdcb9c251d6b40538e1aab555a"},
        {"model.bin", 1381827087ULL, "72d7533dc7a0e8f10f19a650d4e90faf9cbfa899db5411ad124bd5802bd91263"},
    }},
};

const ModelPreset* findPreset(std::string_view modelName) {
    if (modelName.empty() || modelName == "nllb-600m" || modelName == "nllb-200-distilled-600M")
        return &kPresetNllb600M;
    if (modelName == "nllb-1.3b" || modelName == "nllb-200-distilled-1.3B")
        return &kPresetNllb1_3B;
    return nullptr;
}

std::string toLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trimWhitespace(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
        sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
        sv.remove_suffix(1);
    return std::string(sv);
}

const TranslateLanguageInfo* findLanguageInfo(std::string_view code) {
    for (const auto& info : supportedTranslateLanguages()) {
        if (info.code == code)
            return &info;
    }
    return nullptr;
}

std::string nllbCodeFor(std::string_view code) {
    if (const auto* info = findLanguageInfo(code); info && !info->nllbCode.empty())
        return info->nllbCode;
    return "eng_Latn";
}

std::string googleCodeFor(std::string_view code) {
    if (code.empty() || code == "auto") return "auto";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 15> kMap{{
        {"tur", "tr"}, {"eng", "en"}, {"deu", "de"}, {"fra", "fr"}, {"spa", "es"},
        {"ita", "it"}, {"rus", "ru"}, {"ara", "ar"}, {"jpn", "ja"}, {"kor", "ko"},
        {"zho", "zh-CN"}, {"por", "pt"}, {"nld", "nl"}, {"pol", "pl"}, {"ukr", "uk"},
    }};
    for (const auto& [canon, gcode] : kMap) {
        if (code == canon) return std::string(gcode);
    }
    return "en";
}

std::string urlEncodeFormValue(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3 / 2 + 16);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string englishNameFor(std::string_view code) {
    if (const auto* info = findLanguageInfo(code))
        return info->englishName;
    return std::string(code);
}

std::filesystem::path defaultTranslateDataDir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/')
        return std::filesystem::path(xdg) / "plasmacapture" / "translate";
    if (const char* home = std::getenv("HOME"); home && home[0] == '/')
        return std::filesystem::path(home) / ".local" / "share" / "plasmacapture" / "translate";
    return {};
}

std::filesystem::path resolveModelBaseDir(const TranslateConfig& config) {
    if (!config.modelDir.empty())
        return expandUserPath(config.modelDir);
    return defaultTranslateDataDir();
}

std::filesystem::path resolvePresetDir(const TranslateConfig& config, const ModelPreset& preset) {
    const auto base = resolveModelBaseDir(config);
    if (base.empty())
        return {};
    // Allow users who pointed modelDir directly at a folder containing model.bin.
    std::error_code ec;
    if (!config.modelDir.empty() && std::filesystem::is_regular_file(base / "model.bin", ec))
        return base;
    return base / "models" / preset.id;
}

bool makePipeAbove3(Fd& reader, Fd& writer) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0)
        return false;
    reader.value = fcntl(fds[0], F_DUPFD_CLOEXEC, 4);
    writer.value = fcntl(fds[1], F_DUPFD_CLOEXEC, 4);
    close(fds[0]);
    close(fds[1]);
    return reader.value >= 0 && writer.value >= 0;
}

std::vector<std::string> trustedSearchDirs() {
    std::vector<std::string> dirs;
    const auto add = [&](std::string_view directory) {
        if (directory.empty() || directory.front() != '/')
            return;
        std::error_code ec;
        const auto canonical = std::filesystem::canonical(directory, ec);
        if (!ec && security::parentChainTrusted(canonical / "program")) {
            const auto str = canonical.string();
            if (std::ranges::find(dirs, str) == dirs.end())
                dirs.push_back(str);
        }
    };
    if (const char* path = std::getenv("PATH")) {
        std::string_view remaining(path);
        while (!remaining.empty()) {
            const auto end = remaining.find(':');
            add(remaining.substr(0, end));
            if (end == std::string_view::npos)
                break;
            remaining.remove_prefix(end + 1);
        }
    }
#ifdef HYPRCAPTURE_TRUSTED_BIN_DIRS
    std::string_view extra(HYPRCAPTURE_TRUSTED_BIN_DIRS);
    while (!extra.empty()) {
        const auto end = extra.find(':');
        add(extra.substr(0, end));
        if (end == std::string_view::npos)
            break;
        extra.remove_prefix(end + 1);
    }
#endif
    for (const auto* dir : {"/run/current-system/sw/bin", "/nix/var/nix/profiles/default/bin",
                            "/usr/local/bin", "/usr/bin", "/bin"})
        add(dir);
    return dirs;
}

std::string findTrustedProgram(const std::string& program) {
    if (program.find('/') != std::string::npos) {
        return security::trustedExecutablePath(program).value_or("");
    }
    for (const auto& dir : trustedSearchDirs()) {
        if (auto trusted = security::trustedExecutablePath((std::filesystem::path(dir) / program).string()))
            return *trusted;
    }
    return {};
}

std::vector<std::string> sanitizedChildEnvironment() {
    std::vector<std::string> env;
    for (char** entry = environ; entry && *entry; ++entry) {
        const std::string_view value(*entry);
        const auto eq = value.find('=');
        const auto name = value.substr(0, eq);
        if (desktopEnvironmentNameAllowed(name))
            env.emplace_back(value);
    }
    std::string path = "PATH=";
    for (const auto& dir : trustedSearchDirs()) {
        if (path.size() > 5) path += ':';
        path += dir;
    }
    env.push_back(std::move(path));
    return env;
}

bool writeAll(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string curlQuote(std::string_view value) {
    std::string out = "\"";
    for (const char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c;
        }
    }
    return out + '"';
}

bool ensurePrivateDir(const std::filesystem::path& dir) {
    if (dir.empty() || !dir.is_absolute())
        return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return false;
    chmod(dir.c_str(), 0700);
    struct stat st{};
    if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) != 0)
        return false;
    return true;
}

bool createUnlinkedPrivateInput(const std::string& content, Fd& fdOut) {
    std::string base = "/tmp";
    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
        struct stat st{};
        if (*runtime == '/' && lstat(runtime, &st) == 0 && S_ISDIR(st.st_mode) &&
            st.st_uid == geteuid() && (st.st_mode & 0077) == 0)
            base = runtime;
    }
    std::string tmpl = base + "/plasmacapture-tr-XXXXXX";
    const int raw = mkostemp(tmpl.data(), O_CLOEXEC);
    if (raw < 0)
        return false;
    unlink(tmpl.c_str());
    fchmod(raw, 0600);
    // Keep input fd above fd 3 reserved by spawnSupervisedProcess.
    const int moved = fcntl(raw, F_DUPFD_CLOEXEC, 4);
    close(raw);
    if (moved < 0)
        return false;
    fdOut.value = moved;
    if (!writeAll(fdOut.value, content) || lseek(fdOut.value, 0, SEEK_SET) < 0) {
        fdOut.reset();
        return false;
    }
    return true;
}

struct ProcessResult {
    bool ok = false;
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
    std::string error;
};

ProcessResult runSupervised(std::vector<std::string> args,
                            std::chrono::milliseconds timeout,
                            int inputFd,
                            std::size_t maxStdoutBytes,
                            const std::atomic_bool* cancelFlag,
                            const std::function<void()>& onTick = {}) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed))
        return {.error = "Translation cancelled"};
    if (args.empty())
        return {.error = "Empty command"};

    const std::string requested = args[0];
    args[0] = findTrustedProgram(requested);
    const std::string shell = findTrustedProgram("sh");
    if (shell.empty())
        return {.error = "Trusted supervisor shell (sh) not found"};
    if (args[0].empty())
        return {.error = "Trusted executable not found: " + requested};

    Fd outRead, outWrite, errRead, errWrite;
    if (!makePipeAbove3(outRead, outWrite) || !makePipeAbove3(errRead, errWrite))
        return {.error = "Failed to create process pipes"};
    if (fcntl(outRead.value, F_SETFL, O_NONBLOCK) < 0 || fcntl(errRead.value, F_SETFL, O_NONBLOCK) < 0)
        return {.error = "Failed to configure nonblocking pipes"};

    auto env = sanitizedChildEnvironment();
    std::vector<char*> envp;
    envp.reserve(env.size() + 1);
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (err)
        return {.error = std::string("Spawn init failed: ") + std::strerror(err)};
    err = posix_spawn_file_actions_adddup2(&actions, outWrite.value, STDOUT_FILENO);
    if (!err) err = posix_spawn_file_actions_adddup2(&actions, errWrite.value, STDERR_FILENO);
    if (!err) {
        err = inputFd >= 0
            ? posix_spawn_file_actions_adddup2(&actions, inputFd, STDIN_FILENO)
            : posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    }
    SupervisedProcess proc;
    if (!err)
        proc = spawnSupervisedProcess(shell, args, envp.data(), actions, true);
    posix_spawn_file_actions_destroy(&actions);
    outWrite.reset();
    errWrite.reset();
    if (err || proc.spawnError)
        return {.error = std::string("Process spawn failed: ") + std::strerror(err ? err : proc.spawnError)};

    const auto deadline = Clock::now() + timeout;
    ProcessResult res;
    bool statusClosed = false;
    while (outRead.value >= 0 || errRead.value >= 0 || !statusClosed) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            res.error = "Translation cancelled";
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) {
            res.error = "Process timed out";
            break;
        }
        pollfd pfds[] = {
            {outRead.value, POLLIN, 0},
            {errRead.value, POLLIN, 0},
            {statusClosed ? -1 : proc.statusFd, 0, 0},
        };
        const int ready = poll(pfds, 3, static_cast<int>(std::min<std::int64_t>(remaining, 120)));
        if (ready < 0) {
            if (errno == EINTR) continue;
            res.error = "Process poll failed";
            break;
        }
        if (onTick)
            onTick();
        if (pfds[2].revents & POLLHUP)
            statusClosed = true;
        for (int i = 0; i < 2; ++i) {
            Fd& fd = (i == 0) ? outRead : errRead;
            std::string& dst = (i == 0) ? res.stdoutText : res.stderrText;
            const std::size_t limit = (i == 0) ? maxStdoutBytes : std::size_t(64 * 1024);
            if (fd.value < 0 || !pfds[i].revents) continue;
            std::array<char, 8192> buf{};
            const auto n = read(fd.value, buf.data(), buf.size());
            if (n > 0) {
                const auto avail = limit - dst.size();
                dst.append(buf.data(), std::min<std::size_t>(static_cast<std::size_t>(n), avail));
                if (static_cast<std::size_t>(n) > avail) {
                    res.error = (i == 0) ? "Process stdout exceeded limit" : "Process stderr exceeded limit";
                }
            } else if (n == 0) {
                fd.reset();
            } else if (errno != EAGAIN && errno != EINTR) {
                res.error = "Process pipe read failed";
                fd.reset();
            }
        }
        if (!res.error.empty())
            break;
    }

    kill(-proc.pid, SIGKILL);
    const auto status = waitSupervisedProcess(proc);
    res.exitCode = status.value_or(-1);
    if (res.error.empty() && res.exitCode != 0) {
        const auto nl = res.stderrText.find_first_of("\r\n");
        const auto diag = trimWhitespace(res.stderrText.substr(0, std::min<std::size_t>(nl, 256)));
        res.error = "Process exited with status " + std::to_string(res.exitCode);
        if (!diag.empty()) res.error += ": " + diag;
    }
    res.ok = res.error.empty() && res.exitCode == 0;
    return res;
}

std::string sha256File(const std::filesystem::path& path, std::uint64_t* bytesOut = nullptr) {
    Fd fd{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode))
        return {};
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx)
        return {};
    struct CtxGuard {
        EVP_MD_CTX* c;
        ~CtxGuard() { EVP_MD_CTX_free(c); }
    } guard{ctx};
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1)
        return {};
    std::array<unsigned char, 128 * 1024> buf{};
    std::uint64_t total = 0;
    for (;;) {
        const auto n = read(fd.value, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return {};
        if (n == 0) break;
        if (EVP_DigestUpdate(ctx, buf.data(), static_cast<std::size_t>(n)) != 1)
            return {};
        total += static_cast<std::uint64_t>(n);
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(ctx, digest, &len) != 1)
        return {};
    if (bytesOut) *bytesOut = total;
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(len * 2);
    for (unsigned int i = 0; i < len; ++i) {
        hex.push_back(kHex[digest[i] >> 4]);
        hex.push_back(kHex[digest[i] & 0x0F]);
    }
    return hex;
}

bool presetFilesPresentQuick(const std::filesystem::path& dir, const ModelPreset& preset) {
    if (dir.empty())
        return false;
    for (const auto& f : preset.files) {
        struct stat st{};
        const auto p = dir / f.name;
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
            static_cast<std::uint64_t>(st.st_size) != f.size)
            return false;
    }
    return true;
}

bool customCt2ModelPresent(const std::filesystem::path& dir) {
    if (dir.empty())
        return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / "model.bin", ec) &&
           std::filesystem::is_regular_file(dir / "sentencepiece.bpe.model", ec) &&
           (std::filesystem::is_regular_file(dir / "shared_vocabulary.txt", ec) ||
            std::filesystem::is_regular_file(dir / "shared_vocabulary.json", ec) ||
            std::filesystem::is_regular_file(dir / "vocabulary.txt", ec));
}

bool modelReadyOnDisk(const TranslateConfig& config, std::filesystem::path* outPath = nullptr, const ModelPreset** outPreset = nullptr) {
    const ModelPreset* preset = findPreset(config.model);
    if (preset) {
        const auto dir = resolvePresetDir(config, *preset);
        if (outPath) *outPath = dir;
        if (outPreset) *outPreset = preset;
        return presetFilesPresentQuick(dir, *preset);
    }
    // Custom directory containing model.bin + sentencepiece.bpe.model.
    if (!config.modelDir.empty()) {
        const auto dir = expandUserPath(config.modelDir);
        if (outPath) *outPath = dir;
        if (outPreset) *outPreset = nullptr;
        return customCt2ModelPresent(dir);
    }
    return false;
}

// --- Ollama loopback HTTP helper ---
std::string normalizedLoopbackBase(const std::string& url) {
    std::string out = url.empty() ? "http://127.0.0.1:11434" : url;
    while (!out.empty() && out.back() == '/')
        out.pop_back();
    return out;
}

struct OllamaProbeResult {
    bool reachable = false;
    std::vector<std::string> models;
    std::string chosenModel;
    std::string error;
};

std::string formatCurlSeconds(std::int64_t ms, std::int64_t minMs, std::int64_t maxMs) {
    const std::int64_t clamped = std::clamp(ms, minMs, maxMs);
    const std::int64_t secs = clamped / 1000;
    const std::int64_t rem = clamped % 1000;
    if (rem == 0)
        return std::to_string(secs);
    char frac[4];
    frac[0] = static_cast<char>('0' + (rem / 100) % 10);
    frac[1] = static_cast<char>('0' + (rem / 10) % 10);
    frac[2] = static_cast<char>('0' + (rem % 10));
    frac[3] = '\0';
    return std::to_string(secs) + "." + frac;
}

OllamaProbeResult probeLocalOllama(const TranslateConfig& config, std::chrono::milliseconds timeoutMs) {
    OllamaProbeResult out;
    if (!validateTranslateConfig(config).empty()) {
        out.error = validateTranslateConfig(config);
        return out;
    }
    if (findTrustedProgram("curl").empty()) {
        out.error = "curl not found";
        return out;
    }
    const std::string base = normalizedLoopbackBase(config.ollamaUrl);
    std::string curlCfg =
        "url = " + curlQuote(base + "/api/tags") + "\n"
        "request = \"GET\"\n"
        "silent\n"
        "show-error\n"
        "globoff\n"
        "proto = \"=http\"\n"
        "proto-redir = \"=http\"\n"
        "noproxy = \"*\"\n"
        "connect-timeout = 1\n"
        "max-filesize = 2097152\n"
        "max-time = " + curlQuote(formatCurlSeconds(timeoutMs.count(), 500, 60000)) + "\n";

    Fd inputFd;
    if (!createUnlinkedPrivateInput(curlCfg, inputFd)) {
        out.error = "Failed to create curl stdin config";
        return out;
    }
    const auto res = runSupervised({"curl", "-q", "-K", "-"}, timeoutMs + std::chrono::milliseconds(500),
                                   inputFd.value, 2 * 1024 * 1024, nullptr);
    if (!res.ok) {
        out.error = res.error;
        return out;
    }
    const auto parsed = Json::parse(res.stdoutText, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("models") || !parsed["models"].is_array()) {
        out.error = "Unexpected Ollama /api/tags response";
        return out;
    }
    out.reachable = true;
    for (const auto& entry : parsed["models"]) {
        if (entry.is_object() && entry.contains("name") && entry["name"].is_string())
            out.models.push_back(entry["name"].get<std::string>());
    }
    if (out.models.empty()) {
        out.error = "Local Ollama is running but has no models pulled";
        return out;
    }

    // Prefer explicit user Ollama model tag if configured (and not an NLLB preset name).
    if (!config.model.empty() && !findPreset(config.model)) {
        for (const auto& m : out.models) {
            if (m == config.model || m.starts_with(config.model + ":")) {
                out.chosenModel = m;
                return out;
            }
        }
    }
    // Otherwise pick best local translation-capable model in priority order.
    static constexpr std::array<std::string_view, 6> kPreferredPrefixes = {
        "translategemma", "gemma3", "qwen2.5", "qwen3", "aya", "llama3",
    };
    for (const auto prefix : kPreferredPrefixes) {
        for (const auto& m : out.models) {
            if (toLowerAscii(m).starts_with(prefix)) {
                out.chosenModel = m;
                return out;
            }
        }
    }
    out.chosenModel = out.models.front();
    return out;
}

// --- Custom argv-only command tokenizer (no shell evaluation) ---
struct SplitCommandResult {
    std::vector<std::string> argv;
    std::string error;
};

SplitCommandResult splitTranslateCommand(std::string_view command,
                                         std::string_view src,
                                         std::string_view tgt,
                                         std::string_view srcNllb,
                                         std::string_view tgtNllb) {
    if (command.size() > 65536 || command.find('\0') != std::string_view::npos)
        return {{}, "translate_command is too long or contains NUL"};
    SplitCommandResult res;
    std::string word;
    char quote = 0;
    bool escaped = false;
    bool started = false;
    auto replaceAll = [](std::string& s, std::string_view pat, std::string_view rep) {
        std::size_t at = 0;
        while ((at = s.find(pat, at)) != std::string::npos) {
            s.replace(at, pat.size(), rep);
            at += rep.size();
        }
    };
    auto finish = [&] {
        if (!started) return;
        if (word.starts_with("~/")) {
            if (const char* home = std::getenv("HOME"))
                word.replace(0, 1, home);
        }
        replaceAll(word, "{source}", src);
        replaceAll(word, "{target}", tgt);
        replaceAll(word, "{source_nllb}", srcNllb);
        replaceAll(word, "{target_nllb}", tgtNllb);
        res.argv.push_back(std::move(word));
        word.clear();
        started = false;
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
    if (quote || escaped)
        return {{}, "translate_command has an unmatched quote or trailing backslash"};
    finish();
    if (res.argv.empty() || res.argv[0].empty())
        return {{}, "translate_command must name an executable"};
    return res;
}

// --- Text chunking & preservation helpers ---
bool isTrivialNonTranslatable(std::string_view s) {
    bool hasLetter = false;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if (b < 0x80) {
            if (std::isalpha(b)) { hasLetter = true; break; }
            ++i;
        } else {
            // Decode UTF-8 codepoint to distinguish non-ASCII letters from symbols/box-drawing.
            std::uint32_t cp = 0;
            std::size_t step = 1;
            if ((b & 0xE0) == 0xC0 && i + 1 < s.size()) {
                cp = ((b & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
                step = 2;
            } else if ((b & 0xF0) == 0xE0 && i + 2 < s.size()) {
                cp = ((b & 0x0F) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                     (static_cast<unsigned char>(s[i + 2]) & 0x3F);
                step = 3;
            } else if ((b & 0xF8) == 0xF0 && i + 3 < s.size()) {
                cp = ((b & 0x07) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                     ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                     (static_cast<unsigned char>(s[i + 3]) & 0x3F);
                step = 4;
            }
            if ((cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x1FFF) ||
                (cp >= 0x3040 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF)) {
                hasLetter = true;
                break;
            }
            i += step;
        }
    }
    return !hasLetter;
}

bool endsWithAbbreviationOrNumber(std::string_view segment) {
    if (segment.empty())
        return true;
    // Strip the trailing punctuation mark itself ('.', '!', '?').
    const char punct = segment.back();
    if (punct != '.')
        return false;
    segment.remove_suffix(1);
    if (segment.empty())
        return true;
    const unsigned char lastByte = static_cast<unsigned char>(segment.back());
    // Non-ASCII UTF-8 byte (e.g. Turkish ı/ü/ö/ğ/ş/ç, French é, German ß): never an ASCII initial/abbreviation.
    if (lastByte >= 0x80)
        return false;
    // Numbered lists or versions like "1." / "2.0."
    if (std::isdigit(lastByte))
        return true;
    // Closing punctuation before '.' (e.g. ")." or "\"."): allow sentence split.
    if (!std::isalpha(lastByte))
        return false;
    // Extract trailing ASCII letter run before '.'
    std::size_t wstart = segment.size();
    while (wstart > 0 && std::isalpha(static_cast<unsigned char>(segment[wstart - 1])))
        --wstart;
    // If immediately preceded by a non-ASCII UTF-8 byte (e.g. "kayıt.", "açık.", "büyük."),
    // this is a full non-ASCII word rather than an ASCII initial or abbreviation.
    if (wstart > 0 && static_cast<unsigned char>(segment[wstart - 1]) >= 0x80)
        return false;
    const std::string_view lastWord = segment.substr(wstart);
    if (lastWord.size() == 1)
        return true; // Single ASCII initial like "A." or "e.g."
    const std::string lw = toLowerAscii(lastWord);
    static constexpr std::array<std::string_view, 14> kAbbrev = {
        "mr", "ms", "mrs", "dr", "prof", "sr", "jr", "st", "vs", "etc", "eg", "ie", "no", "fig",
    };
    return std::ranges::find(kAbbrev, lw) != kAbbrev.end();
}

std::vector<std::string> splitLongLineIntoSentences(std::string_view line) {
    std::vector<std::string> rawSentences;
    std::size_t start = 0;

    // First split clean multi-sentence boundaries (NLLB-200 is a sentence-level model;
    // splitting sentences prevents dropping a short leading sentence and improves quality).
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if ((c == '.' || c == '!' || c == '?') && i + 2 < line.size() && line[i + 1] == ' ') {
            std::size_t next = i + 2;
            while (next < line.size() && line[next] == ' ')
                ++next;
            if (next >= line.size())
                continue;
            const std::size_t leftLen = (i + 1) - start;
            const std::size_t rightLen = line.size() - next;
            const unsigned char nextByte = static_cast<unsigned char>(line[next]);
            const bool nextStartsSentence = (nextByte >= 'A' && nextByte <= 'Z') || nextByte >= 0xC0;
            const std::string_view candidate = line.substr(start, leftLen);
            if (leftLen >= 5 && rightLen >= 5 && nextStartsSentence && !endsWithAbbreviationOrNumber(candidate)) {
                rawSentences.emplace_back(candidate);
                start = next;
                i = next - 1;
            }
        }
    }
    if (start < line.size())
        rawSentences.emplace_back(line.substr(start));

    // Then cap any exceptionally long sentence to kMaxSegmentBytes so NLLB never truncates.
    std::vector<std::string> parts;
    for (const auto& sent : rawSentences) {
        std::string_view s(sent);
        if (s.size() <= kMaxSegmentBytes) {
            parts.emplace_back(s);
            continue;
        }
        std::size_t pos = 0;
        while (pos < s.size()) {
            if (s.size() - pos <= kMaxSegmentBytes) {
                parts.emplace_back(s.substr(pos));
                break;
            }
            std::size_t splitAt = std::string_view::npos;
            const std::size_t windowEnd = std::min(s.size(), pos + kMaxSegmentBytes);
            for (std::size_t i = windowEnd; i > pos + 40; --i) {
                const char ch = s[i - 1];
                if ((ch == ';' || ch == ',' || ch == ':') && (i == s.size() || s[i] == ' ')) {
                    splitAt = i;
                    break;
                }
            }
            if (splitAt == std::string_view::npos) {
                for (std::size_t i = windowEnd; i > pos + 40; --i) {
                    if (s[i - 1] == ' ' || s[i - 1] == '\t') {
                        splitAt = i;
                        break;
                    }
                }
            }
            if (splitAt == std::string_view::npos) {
                splitAt = windowEnd;
                while (splitAt > pos && (static_cast<unsigned char>(s[splitAt]) & 0xC0) == 0x80)
                    --splitAt;
                if (splitAt == pos) splitAt = windowEnd;
            }
            parts.emplace_back(s.substr(pos, splitAt - pos));
            pos = splitAt;
            while (pos < s.size() && s[pos] == ' ')
                ++pos;
        }
    }
    return parts;
}

// --- Smart soft-wrap line joining & ALL-CAPS normalization ---

bool decodeUtf8At(std::string_view s, std::size_t& i, std::uint32_t& cp) {
    if (i >= s.size()) return false;
    const unsigned char b = static_cast<unsigned char>(s[i]);
    if (b < 0x80) {
        cp = b;
        i += 1;
        return true;
    }
    if ((b & 0xE0) == 0xC0 && i + 1 < s.size()) {
        cp = ((b & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
        i += 2;
        return true;
    }
    if ((b & 0xF0) == 0xE0 && i + 2 < s.size()) {
        cp = ((b & 0x0F) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
             (static_cast<unsigned char>(s[i + 2]) & 0x3F);
        i += 3;
        return true;
    }
    if ((b & 0xF8) == 0xF0 && i + 3 < s.size()) {
        cp = ((b & 0x07) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
             ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
             (static_cast<unsigned char>(s[i + 3]) & 0x3F);
        i += 4;
        return true;
    }
    cp = b;
    i += 1;
    return true;
}

void appendUtf8Codepoint(std::uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool isLatinUpperCp(std::uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return true;
    switch (cp) {
        case 0x011E: case 0x0130: case 0x015E: // Ğ İ Ş
        case 0x0104: case 0x0106: case 0x0118: case 0x0141: case 0x0143:
        case 0x015A: case 0x0179: case 0x017B: case 0x0152:
            return true;
        default: return false;
    }
}

bool isLatinLowerCp(std::uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return true;
    if (cp >= 0x00DF && cp <= 0x00FF && cp != 0x00F7) return true;
    switch (cp) {
        case 0x011F: case 0x0131: case 0x015F: // ğ ı ş
        case 0x0105: case 0x0107: case 0x0119: case 0x0142: case 0x0144:
        case 0x015B: case 0x017A: case 0x017C: case 0x0153:
            return true;
        default: return false;
    }
}

std::uint32_t lowerLatinCp(std::uint32_t cp, bool turkishCase) {
    if (cp == 'I') return turkishCase ? 0x0131 : 'i';
    if (cp == 0x0130) return 'i'; // İ -> i
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return cp + 32;
    switch (cp) {
        case 0x011E: return 0x011F; // Ğ -> ğ
        case 0x015E: return 0x015F; // Ş -> ş
        case 0x0104: return 0x0105;
        case 0x0106: return 0x0107;
        case 0x0118: return 0x0119;
        case 0x0141: return 0x0142;
        case 0x0143: return 0x0144;
        case 0x015A: return 0x015B;
        case 0x0179: return 0x017A;
        case 0x017B: return 0x017C;
        case 0x0152: return 0x0153;
        default: return cp;
    }
}

std::uint32_t upperLatinCp(std::uint32_t cp, bool turkishCase) {
    if (cp == 'i') return turkishCase ? 0x0130 : 'I';
    if (cp == 0x0131) return 'I';
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if (cp >= 0x00E0 && cp <= 0x00FE && cp != 0x00F7) return cp - 32;
    switch (cp) {
        case 0x011F: return 0x011E;
        case 0x015F: return 0x015E;
        default: return cp;
    }
}

bool isAllCapsSpan(std::string_view s) {
    int upper = 0, lower = 0;
    for (std::size_t i = 0; i < s.size();) {
        std::uint32_t cp = 0;
        decodeUtf8At(s, i, cp);
        if (isLatinUpperCp(cp)) ++upper;
        else if (isLatinLowerCp(cp)) ++lower;
    }
    const int total = upper + lower;
    return total >= 4 && (upper * 100 >= total * 85);
}

bool isPreservedAcronym(std::string_view token) {
    static const std::unordered_set<std::string_view> kAcronyms = {
        "API", "CPU", "GPU", "RAM", "SSD", "HDD", "USB", "HDR", "SDR", "OCR",
        "URL", "URI", "PDF", "HTML", "CSS", "JSON", "XML", "YAML", "SQL", "SSH",
        "VPN", "DNS", "HTTP", "HTTPS", "SHA", "AES", "TLS", "SSL", "KDE", "HDMI",
        "FPS", "UI", "UX", "CLI", "GUI", "NLLB", "OK", "AI", "ML", "OS", "IPC",
        "DBUS", "RGB", "RGBA", "PNG", "JPG", "JPEG", "GIF", "MP4", "WEBM", "HEIC",
        "AVIF", "UTF", "ASCII", "TL", "USD", "EUR", "TRY", "TR", "EN", "DE", "FR",
        "ES", "IT", "RU", "JP", "KR", "CN", "UK", "US", "EU", "ID", "IP", "PIN",
        "ISO", "UTC", "GMT", "AM", "PM", "WIFI", "SIM", "LED", "LCD", "OLED",
    };
    if (kAcronyms.contains(token))
        return true;
    // Also preserve compact alphanumeric codes containing digits (e.g. 4K, H264, UTF8, SHA256, V5).
    bool hasDigit = false, hasUpper = false;
    for (unsigned char c : token) {
        if (std::isdigit(c)) hasDigit = true;
        else if (c >= 'A' && c <= 'Z') hasUpper = true;
        else return false;
    }
    return hasDigit && hasUpper && token.size() <= 8;
}

std::string normalizeAllCapsForTranslation(std::string_view text, bool turkishCaseHint = false) {
    int upper = 0, lower = 0;
    bool hasTurkishUpper = false;
    for (std::size_t i = 0; i < text.size();) {
        std::uint32_t cp = 0;
        decodeUtf8At(text, i, cp);
        if (isLatinUpperCp(cp)) {
            ++upper;
            if (cp == 0x0130 || cp == 0x011E || cp == 0x015E)
                hasTurkishUpper = true;
        } else if (isLatinLowerCp(cp)) {
            ++lower;
        }
    }
    const int total = upper + lower;
    if (total < 4 || upper * 100 < total * 85)
        return std::string(text);

    const bool turkishCase = turkishCaseHint || hasTurkishUpper;
    std::string out;
    out.reserve(text.size() + 8);
    bool startOfSentence = true;

    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t tokStart = i;
        std::uint32_t cp = 0;
        std::size_t nextI = i;
        decodeUtf8At(text, nextI, cp);
        const bool isWordChar = isLatinUpperCp(cp) || isLatinLowerCp(cp) || (cp >= '0' && cp <= '9');

        if (!isWordChar) {
            out.append(text.substr(tokStart, nextI - tokStart));
            if (cp == '.' || cp == '!' || cp == '?' || cp == '\n')
                startOfSentence = true;
            i = nextI;
            continue;
        }

        // Collect contiguous alphanumeric word token.
        while (i < text.size()) {
            std::size_t probe = i;
            std::uint32_t c2 = 0;
            decodeUtf8At(text, probe, c2);
            if (!(isLatinUpperCp(c2) || isLatinLowerCp(c2) || (c2 >= '0' && c2 <= '9')))
                break;
            i = probe;
        }
        const std::string_view token = text.substr(tokStart, i - tokStart);

        // Preserve known acronyms and standalone English pronoun "I" (including contractions like I'M).
        const bool isEnglishI = !turkishCase && token == "I" &&
            (tokStart == 0 || text[tokStart - 1] == ' ' || text[tokStart - 1] == '\n' ||
             text[tokStart - 1] == '(' || text[tokStart - 1] == '"');
        if (isPreservedAcronym(token) || isEnglishI) {
            out.append(token);
            startOfSentence = false;
            continue;
        }

        bool firstLetter = true;
        for (std::size_t j = 0; j < token.size();) {
            std::uint32_t wcp = 0;
            decodeUtf8At(token, j, wcp);
            if (isLatinUpperCp(wcp) || isLatinLowerCp(wcp)) {
                if (firstLetter && startOfSentence) {
                    appendUtf8Codepoint(upperLatinCp(wcp, turkishCase), out);
                    startOfSentence = false;
                } else {
                    appendUtf8Codepoint(lowerLatinCp(wcp, turkishCase), out);
                }
                firstLetter = false;
            } else {
                appendUtf8Codepoint(wcp, out);
                if (firstLetter) startOfSentence = false;
                firstLetter = false;
            }
        }
    }
    return out;
}

bool endsWithTerminalOrHeadingPunct(std::string_view line) {
    if (line.empty()) return true;
    const char last = line.back();
    if (last == '.' || last == '!' || last == '?' || last == ':' || last == ';')
        return true;
    if (line.ends_with("\xE2\x80\xA6") || // …
        line.ends_with("\xE3\x80\x82") || // 。
        line.ends_with("\xEF\xBC\x81") || // ！
        line.ends_with("\xEF\xBC\x9F"))   // ？
        return true;
    return false;
}

bool startsWithBulletOrList(std::string_view line) {
    if (line.empty()) return false;
    if (line.starts_with("- ") || line.starts_with("* ") || line.starts_with("+ ") ||
        line.starts_with("> ") || line.starts_with("\xE2\x80\xA2") || // •
        line.starts_with("\xE2\x96\xAA") || // ▪
        line.starts_with("\xE2\x96\xB8") || // ▸
        line.starts_with("\xE2\x86\x92"))   // →
        return true;
    // Numbered list: "1. ", "2) ", "(1) "
    std::size_t idx = 0;
    if (line[idx] == '(') ++idx;
    const std::size_t numStart = idx;
    while (idx < line.size() && std::isdigit(static_cast<unsigned char>(line[idx])))
        ++idx;
    if (idx > numStart && idx < line.size() && (line[idx] == '.' || line[idx] == ')')) {
        if (idx + 1 < line.size() && line[idx + 1] == ' ')
            return true;
    }
    return false;
}

bool startsWithLowerLetter(std::string_view line) {
    if (line.empty()) return false;
    std::size_t i = 0;
    std::uint32_t cp = 0;
    decodeUtf8At(line, i, cp);
    return isLatinLowerCp(cp);
}

bool endsWithContinuationWord(std::string_view line) {
    if (line.empty()) return false;
    if (line.back() == ',') return true;
    std::size_t end = line.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(line[end - 1]))) --end;
    std::size_t start = end;
    while (start > 0 && !std::isspace(static_cast<unsigned char>(line[start - 1]))) --start;
    const std::string last = toLowerAscii(line.substr(start, end - start));
    static const std::unordered_set<std::string_view> kCont = {
        "the", "a", "an", "and", "or", "but", "of", "in", "on", "at", "to", "for",
        "with", "from", "by", "as", "into", "over", "under", "your", "our", "their",
        "this", "that", "these", "those", "ve", "ile", "veya", "bir", "bu", "için",
    };
    return kCont.contains(last);
}

std::string joinSoftWrappedLines(std::string_view raw) {
    if (raw.find('\n') == std::string_view::npos)
        return std::string(raw);

    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (true) {
        const auto nl = raw.find('\n', pos);
        std::string_view part = (nl == std::string_view::npos)
            ? raw.substr(pos)
            : raw.substr(pos, nl - pos);
        if (!part.empty() && part.back() == '\r') part.remove_suffix(1);
        lines.emplace_back(part);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }

    std::vector<std::string> merged;
    merged.reserve(lines.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string curTrim = trimWhitespace(lines[i]);
        if (merged.empty() || curTrim.empty()) {
            merged.push_back(lines[i]);
            continue;
        }
        const std::string prevTrim = trimWhitespace(merged.back());
        if (prevTrim.empty()) {
            merged.push_back(lines[i]);
            continue;
        }
        bool shouldJoin = false;
        if (!endsWithTerminalOrHeadingPunct(prevTrim) && !startsWithBulletOrList(curTrim)) {
            if (startsWithLowerLetter(curTrim)) {
                shouldJoin = true;
            } else if (prevTrim.size() >= 24 || endsWithContinuationWord(prevTrim) ||
                       (isAllCapsSpan(prevTrim) && isAllCapsSpan(curTrim) && prevTrim.size() >= 8)) {
                shouldJoin = true;
            }
        }
        if (shouldJoin) {
            // Trim trailing spaces on previous line and join cleanly with a single space.
            auto& dst = merged.back();
            while (!dst.empty() && (dst.back() == ' ' || dst.back() == '\t')) dst.pop_back();
            dst.push_back(' ');
            dst += curTrim;
        } else {
            merged.push_back(lines[i]);
        }
    }

    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < merged.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += merged[i];
    }
    return out;
}

std::string preprocessBlockText(std::string_view raw, bool turkishCaseHint) {
    const std::string joined = joinSoftWrappedLines(raw);
    if (joined.find('\n') == std::string::npos)
        return normalizeAllCapsForTranslation(joined, turkishCaseHint);

    // Apply ALL-CAPS normalization line-by-line so an ALL-CAPS headline above a normal body
    // sentence is normalized cleanly without being diluted by the lowercase body below it.
    std::string out;
    out.reserve(joined.size() + 8);
    std::size_t pos = 0;
    while (true) {
        const auto nl = joined.find('\n', pos);
        const std::string_view part = (nl == std::string_view::npos)
            ? std::string_view(joined).substr(pos)
            : std::string_view(joined).substr(pos, nl - pos);
        if (pos > 0) out.push_back('\n');
        out += normalizeAllCapsForTranslation(part, turkishCaseHint);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

// --- Free Keyless Google Translate (GTX) HTTPS Backend ---

bool googleTranslateSinglePost(const std::string& text,
                               const std::string& googleSl,
                               const std::string& googleTl,
                               std::chrono::milliseconds timeoutMs,
                               std::string& outTranslated,
                               std::string& outDetectedCanonical,
                               std::string& error,
                               const std::atomic_bool* cancelFlag) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        error = "Translation cancelled";
        return false;
    }
    if (findTrustedProgram("curl").empty()) {
        error = "curl not found";
        return false;
    }

    const std::string formBody =
        "client=gtx&sl=" + urlEncodeFormValue(googleSl) +
        "&tl=" + urlEncodeFormValue(googleTl) +
        "&dt=t&q=" + urlEncodeFormValue(text);

    std::string baseTmp = "/tmp";
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR")) {
        struct stat st{};
        if (*rt == '/' && lstat(rt, &st) == 0 && S_ISDIR(st.st_mode) &&
            st.st_uid == geteuid() && (st.st_mode & 0077) == 0)
            baseTmp = rt;
    }
    std::string bodyPath = baseTmp + "/plasmacapture-gtrans-XXXXXX";
    const int bfd = mkostemp(bodyPath.data(), O_CLOEXEC);
    if (bfd < 0) {
        error = "Failed to create Google Translate request file";
        return false;
    }
    struct TempRemover {
        std::string path;
        ~TempRemover() { if (!path.empty()) unlink(path.c_str()); }
    } remover{bodyPath};
    fchmod(bfd, 0600);
    const bool wroteBody = writeAll(bfd, formBody);
    close(bfd);
    if (!wroteBody) {
        error = "Failed to write Google Translate request body";
        return false;
    }

    const std::int64_t maxMs = std::clamp<std::int64_t>(timeoutMs.count(), 1000, 10000);
    const std::int64_t connMs = std::min<std::int64_t>(4000, maxMs);
    std::string curlCfg =
        "url = \"https://translate.googleapis.com/translate_a/single\"\n"
        "request = \"POST\"\n"
        "header = \"Content-Type: application/x-www-form-urlencoded; charset=UTF-8\"\n"
        "header = \"Accept: application/json\"\n"
        "data-binary = " + curlQuote("@" + bodyPath) + "\n"
        "silent\n"
        "show-error\n"
        "fail\n"
        "globoff\n"
        "proto = \"=https\"\n"
        "proto-redir = \"=https\"\n"
        "connect-timeout = " + curlQuote(formatCurlSeconds(connMs, 1000, 4000)) + "\n"
        "max-time = " + curlQuote(formatCurlSeconds(maxMs, 1000, 10000)) + "\n"
        "max-filesize = 2097152\n";

    Fd inputFd;
    if (!createUnlinkedPrivateInput(curlCfg, inputFd)) {
        error = "Failed to create Google Translate curl config";
        return false;
    }

    const auto res = runSupervised({"curl", "-q", "-K", "-"},
                                   timeoutMs + std::chrono::milliseconds(500),
                                   inputFd.value,
                                   2 * 1024 * 1024,
                                   cancelFlag);
    if (!res.ok) {
        error = "Google Translate request failed: " + res.error;
        return false;
    }

    const auto parsed = Json::parse(res.stdoutText, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array() || parsed.empty() || !parsed[0].is_array()) {
        error = "Unexpected Google Translate response format";
        return false;
    }

    std::string combined;
    for (const auto& seg : parsed[0]) {
        if (seg.is_array() && !seg.empty() && seg[0].is_string())
            combined += seg[0].get<std::string>();
    }
    if (combined.empty() && !trimWhitespace(text).empty()) {
        error = "Google Translate returned empty output";
        return false;
    }

    outTranslated = std::move(combined);
    outDetectedCanonical.clear();
    if (parsed.size() > 2 && parsed[2].is_string()) {
        outDetectedCanonical = normalizeTranslateLanguage(parsed[2].get<std::string>(), false);
    }
    return true;
}

bool translateWithGoogle(const TranslateConfig& config,
                         const std::vector<std::string>& texts,
                         const std::string& srcCode, // "auto" or canonical 3-letter
                         const std::string& tgtCode, // canonical 3-letter
                         std::vector<std::string>& outTranslations,
                         std::string& outDetectedCanonical,
                         std::string& error,
                         const std::atomic_bool* cancelFlag) {
    outTranslations.assign(texts.size(), {});
    outDetectedCanonical.clear();

    const std::string googleSl = googleCodeFor(srcCode);
    const std::string googleTl = googleCodeFor(tgtCode);
    const auto perReqTimeout = std::chrono::milliseconds(
        std::clamp<std::int64_t>(config.timeout * 1000LL, 2000LL, 10000LL));

    // Collect non-trivial indices and preprocess soft-wraps + ALL-CAPS.
    std::vector<std::size_t> activeIndices;
    std::vector<std::string> prepared(texts.size());
    for (std::size_t i = 0; i < texts.size(); ++i) {
        if (trimWhitespace(texts[i]).empty() || isTrivialNonTranslatable(texts[i])) {
            outTranslations[i] = texts[i];
        } else {
            prepared[i] = preprocessBlockText(texts[i], srcCode == "tur");
            activeIndices.push_back(i);
        }
    }
    if (activeIndices.empty())
        return true;

    // Pick a numeric batch sentinel absent from all input items.
    static constexpr std::array<std::string_view, 5> kSentinels = {
        "91827364", "83746291", "74910283", "65829174", "57193846",
    };
    std::string sentinel;
    for (const auto cand : kSentinels) {
        bool clash = false;
        for (std::size_t idx : activeIndices) {
            if (prepared[idx].find(cand) != std::string::npos) {
                clash = true;
                break;
            }
        }
        if (!clash) {
            sentinel = std::string(cand);
            break;
        }
    }
    const std::string delim = sentinel.empty() ? std::string{} : ("\n\n" + sentinel + "\n\n");

    // Pack active items into batches of up to ~3500 bytes so multi-block images complete in 1 request.
    constexpr std::size_t kMaxBatchChars = 3500;
    std::size_t cursor = 0;
    while (cursor < activeIndices.size()) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Translation cancelled";
            return false;
        }
        std::vector<std::size_t> chunk;
        std::size_t chunkBytes = 0;
        while (cursor < activeIndices.size()) {
            const std::size_t idx = activeIndices[cursor];
            const std::size_t addBytes = prepared[idx].size() + (chunk.empty() ? 0 : delim.size());
            if (!chunk.empty() && (sentinel.empty() || chunkBytes + addBytes > kMaxBatchChars))
                break;
            chunk.push_back(idx);
            chunkBytes += addBytes;
            ++cursor;
            if (sentinel.empty())
                break;
        }

        if (chunk.size() == 1) {
            std::string translated, det;
            if (!googleTranslateSinglePost(prepared[chunk[0]], googleSl, googleTl,
                                           perReqTimeout, translated, det, error, cancelFlag))
                return false;
            outTranslations[chunk[0]] = trimWhitespace(translated);
            if (outDetectedCanonical.empty() && !det.empty())
                outDetectedCanonical = det;
            continue;
        }

        std::string joined;
        joined.reserve(chunkBytes);
        for (std::size_t k = 0; k < chunk.size(); ++k) {
            if (k > 0) joined += delim;
            joined += prepared[chunk[k]];
        }

        std::string batchTranslated, det;
        if (!googleTranslateSinglePost(joined, googleSl, googleTl,
                                       perReqTimeout, batchTranslated, det, error, cancelFlag))
            return false;
        if (outDetectedCanonical.empty() && !det.empty())
            outDetectedCanonical = det;

        // Split on numeric sentinel and verify exact block count.
        std::vector<std::string> pieces;
        std::size_t p = 0;
        while (true) {
            const auto found = batchTranslated.find(sentinel, p);
            if (found == std::string::npos) {
                pieces.push_back(trimWhitespace(std::string_view(batchTranslated).substr(p)));
                break;
            }
            pieces.push_back(trimWhitespace(std::string_view(batchTranslated).substr(p, found - p)));
            p = found + sentinel.size();
        }

        if (pieces.size() == chunk.size()) {
            for (std::size_t k = 0; k < chunk.size(); ++k)
                outTranslations[chunk[k]] = std::move(pieces[k]);
        } else {
            // Graceful fallback: per-item requests guarantee exact block alignment.
            for (std::size_t idx : chunk) {
                std::string singleOut, singleDet;
                if (!googleTranslateSinglePost(prepared[idx], googleSl, googleTl,
                                               perReqTimeout, singleOut, singleDet, error, cancelFlag))
                    return false;
                outTranslations[idx] = trimWhitespace(singleOut);
                if (outDetectedCanonical.empty() && !singleDet.empty())
                    outDetectedCanonical = singleDet;
            }
        }
    }

    return true;
}

// --- Cached CTranslate2 + SentencePiece Engine ---
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
struct CachedCt2Engine {
    std::mutex mutex;
    std::string loadedModelPath;
    std::unique_ptr<ctranslate2::Translator> translator;
    std::unique_ptr<sentencepiece::SentencePieceProcessor> sp;
};

CachedCt2Engine& ct2Cache() {
    static CachedCt2Engine cache;
    return cache;
}

bool ensureCt2LoadedLocked(CachedCt2Engine& cache, const std::filesystem::path& modelDir, std::string& error) {
    const std::string pathStr = modelDir.string();
    if (cache.translator && cache.sp && cache.loadedModelPath == pathStr)
        return true;

    cache.translator.reset();
    cache.sp.reset();
    cache.loadedModelPath.clear();

    auto sp = std::make_unique<sentencepiece::SentencePieceProcessor>();
    const auto spStatus = sp->Load((modelDir / "sentencepiece.bpe.model").string());
    if (!spStatus.ok()) {
        error = "Failed to load SentencePiece model: " + spStatus.ToString();
        return false;
    }

    try {
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        ctranslate2::ReplicaPoolConfig poolConfig;
        // 4 intra threads with 1 replica hits peak memory bandwidth on NLLB-200 INT8
        // without OpenMP/Ruy thread contention (~700 MB RAM).
        poolConfig.num_threads_per_replica = std::clamp<std::size_t>(hw / 4, 2, 4);
        auto translator = std::make_unique<ctranslate2::Translator>(
            pathStr,
            ctranslate2::Device::CPU,
            ctranslate2::ComputeType::DEFAULT,
            std::vector<int>{0},
            false,
            poolConfig);
        cache.sp = std::move(sp);
        cache.translator = std::move(translator);
        cache.loadedModelPath = pathStr;
        return true;
    } catch (const std::exception& e) {
        error = std::string("Failed to load CTranslate2 model: ") + e.what();
        return false;
    }
}

bool translateWithCt2(const std::filesystem::path& modelDir,
                      const std::vector<std::string>& texts,
                      const std::string& srcNllb,
                      const std::string& tgtNllb,
                      std::vector<std::string>& outTranslations,
                      std::string& error,
                      const std::atomic_bool* cancelFlag) {
    struct PieceSlot {
        std::size_t textIndex = 0;
        std::size_t lineIndex = 0;
        std::size_t segIndex = 0;
        std::string leadWs;
        std::string trailWs;
        std::string core;
        bool translate = false;
        std::string result;
    };

    // Split every input text into lines -> sentence segments while preserving exact whitespace/newlines.
    std::vector<std::vector<std::vector<std::size_t>>> structure(texts.size());
    std::vector<PieceSlot> slots;
    std::vector<std::size_t> activeSlotIndices;

    for (std::size_t ti = 0; ti < texts.size(); ++ti) {
        const std::string& text = texts[ti];
        std::size_t pos = 0;
        std::size_t li = 0;
        while (true) {
            const auto nl = text.find('\n', pos);
            const std::string_view line = (nl == std::string::npos)
                ? std::string_view(text).substr(pos)
                : std::string_view(text).substr(pos, nl - pos);
            structure[ti].emplace_back();

            // Capture leading/trailing horizontal spaces.
            std::size_t lead = 0;
            while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t' || line[lead] == '\r'))
                ++lead;
            std::size_t trail = line.size();
            while (trail > lead && (line[trail - 1] == ' ' || line[trail - 1] == '\t' || line[trail - 1] == '\r'))
                --trail;

            const std::string_view trimmed = line.substr(lead, trail - lead);
            if (trimmed.empty() || isTrivialNonTranslatable(trimmed)) {
                PieceSlot slot;
                slot.textIndex = ti;
                slot.lineIndex = li;
                slot.segIndex = 0;
                slot.translate = false;
                slot.result = std::string(line);
                structure[ti].back().push_back(slots.size());
                slots.push_back(std::move(slot));
            } else {
                auto segs = splitLongLineIntoSentences(trimmed);
                for (std::size_t si = 0; si < segs.size(); ++si) {
                    PieceSlot slot;
                    slot.textIndex = ti;
                    slot.lineIndex = li;
                    slot.segIndex = si;
                    if (si == 0) slot.leadWs = std::string(line.substr(0, lead));
                    if (si + 1 == segs.size()) slot.trailWs = std::string(line.substr(trail));
                    slot.core = std::move(segs[si]);
                    slot.translate = !isTrivialNonTranslatable(slot.core);
                    if (!slot.translate) slot.result = slot.core;
                    const std::size_t idx = slots.size();
                    structure[ti].back().push_back(idx);
                    slots.push_back(std::move(slot));
                    if (slots[idx].translate)
                        activeSlotIndices.push_back(idx);
                }
            }

            if (nl == std::string::npos)
                break;
            pos = nl + 1;
            ++li;
        }
    }

    if (!activeSlotIndices.empty()) {
        auto& cache = ct2Cache();
        std::lock_guard lock(cache.mutex);
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Translation cancelled";
            return false;
        }
        if (!ensureCt2LoadedLocked(cache, modelDir, error))
            return false;

        ctranslate2::TranslationOptions opts;
        opts.beam_size = 4;
        opts.repetition_penalty = 1.05f;
        opts.no_repeat_ngram_size = 4;
        opts.length_penalty = 1.0f;
        opts.max_decoding_length = 256;
        opts.return_scores = false;
        opts.replace_unknowns = true;

        constexpr std::size_t kChunkSize = 16;
        try {
            for (std::size_t offset = 0; offset < activeSlotIndices.size(); offset += kChunkSize) {
                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                    error = "Translation cancelled";
                    return false;
                }
                const std::size_t end = std::min(activeSlotIndices.size(), offset + kChunkSize);
                std::vector<std::vector<std::string>> batchSrc;
                std::vector<std::vector<std::string>> batchPrefix;
                batchSrc.reserve(end - offset);
                batchPrefix.reserve(end - offset);

                for (std::size_t k = offset; k < end; ++k) {
                    const auto& slot = slots[activeSlotIndices[k]];
                    std::vector<std::string> pieces;
                    cache.sp->Encode(slot.core, &pieces);
                    std::vector<std::string> tokens;
                    tokens.reserve(pieces.size() + 2);
                    tokens.push_back(srcNllb);
                    for (auto& p : pieces)
                        tokens.push_back(std::move(p));
                    tokens.emplace_back("</s>");
                    batchSrc.push_back(std::move(tokens));
                    batchPrefix.push_back({tgtNllb});
                }

                const auto results = cache.translator->translate_batch(batchSrc, batchPrefix, opts);
                if (results.size() != (end - offset)) {
                    error = "CTranslate2 returned unexpected batch size";
                    return false;
                }
                for (std::size_t k = 0; k < results.size(); ++k) {
                    auto& slot = slots[activeSlotIndices[offset + k]];
                    const auto& hyp = results[k].output();
                    std::vector<std::string> cleanPieces;
                    cleanPieces.reserve(hyp.size());
                    for (std::size_t i = 0; i < hyp.size(); ++i) {
                        const auto& tok = hyp[i];
                        if (i == 0 && tok == tgtNllb) continue;
                        if (tok == "<s>" || tok == "</s>" || tok == "<pad>" || tok == "<unk>") continue;
                        cleanPieces.push_back(tok);
                    }
                    std::string decoded;
                    cache.sp->Decode(cleanPieces, &decoded);
                    slot.result = trimWhitespace(decoded);
                }
            }
        } catch (const std::exception& e) {
            error = std::string("CTranslate2 inference error: ") + e.what();
            return false;
        }
    }

    outTranslations.clear();
    outTranslations.reserve(texts.size());
    for (std::size_t ti = 0; ti < texts.size(); ++ti) {
        std::string rebuilt;
        for (std::size_t li = 0; li < structure[ti].size(); ++li) {
            if (li > 0) rebuilt.push_back('\n');
            const auto& lineSlots = structure[ti][li];
            for (std::size_t si = 0; si < lineSlots.size(); ++si) {
                const auto& slot = slots[lineSlots[si]];
                if (si > 0 && !rebuilt.empty() && rebuilt.back() != ' ')
                    rebuilt.push_back(' ');
                rebuilt += slot.leadWs;
                rebuilt += slot.result;
                rebuilt += slot.trailWs;
            }
        }
        outTranslations.push_back(std::move(rebuilt));
    }
    return true;
}
#endif

// --- Ollama local translation ---
bool translateWithOllama(const TranslateConfig& config,
                         const std::string& modelName,
                         const std::vector<std::string>& texts,
                         const std::string& srcCode,
                         const std::string& tgtCode,
                         std::vector<std::string>& outTranslations,
                         std::string& error,
                         const std::atomic_bool* cancelFlag) {
    const std::string base = normalizedLoopbackBase(config.ollamaUrl);
    const std::string srcName = englishNameFor(srcCode);
    const std::string tgtName = englishNameFor(tgtCode);
    const std::string systemPrompt =
        "You are a precise offline translator. Translate the user's text from " + srcName +
        " into natural, idiomatic " + tgtName +
        ". Preserve line breaks and formatting. Output ONLY the translated text without quotes, notes, or explanations.";

    const auto deadline = Clock::now() + std::chrono::seconds(config.timeout);
    outTranslations.clear();
    outTranslations.reserve(texts.size());

    for (const auto& item : texts) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Translation cancelled";
            return false;
        }
        if (trimWhitespace(item).empty() || isTrivialNonTranslatable(item)) {
            outTranslations.push_back(item);
            continue;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) {
            error = "Local Ollama translation timed out";
            return false;
        }

        const Json payload{
            {"model", modelName},
            {"system", systemPrompt},
            {"prompt", item},
            {"stream", false},
            {"options", Json{{"temperature", 0.1}}},
        };
        const std::string body = payload.dump();

        // Write body to private temp file and pass curl config via unlinked 0600 stdin fd.
        std::string baseTmp = "/tmp";
        if (const char* rt = std::getenv("XDG_RUNTIME_DIR")) {
            struct stat st{};
            if (*rt == '/' && lstat(rt, &st) == 0 && S_ISDIR(st.st_mode) &&
                st.st_uid == geteuid() && (st.st_mode & 0077) == 0)
                baseTmp = rt;
        }
        std::string bodyPath = baseTmp + "/plasmacapture-ollama-XXXXXX";
        const int bfd = mkostemp(bodyPath.data(), O_CLOEXEC);
        if (bfd < 0) {
            error = "Failed to create Ollama request file";
            return false;
        }
        struct TempRemover {
            std::string path;
            ~TempRemover() { if (!path.empty()) unlink(path.c_str()); }
        } remover{bodyPath};
        fchmod(bfd, 0600);
        const bool wroteBody = writeAll(bfd, body);
        close(bfd);
        if (!wroteBody) {
            error = "Failed to write Ollama request body";
            return false;
        }

        std::string curlCfg =
            "url = " + curlQuote(base + "/api/generate") + "\n"
            "request = \"POST\"\n"
            "header = \"Content-Type: application/json\"\n"
            "data-binary = " + curlQuote("@" + bodyPath) + "\n"
            "silent\n"
            "show-error\n"
            "globoff\n"
            "proto = \"=http\"\n"
            "proto-redir = \"=http\"\n"
            "noproxy = \"*\"\n"
            "max-filesize = 8388608\n"
            "max-time = " + curlQuote(formatCurlSeconds(remaining.count(), 1000, 86400000)) + "\n";

        Fd inputFd;
        if (!createUnlinkedPrivateInput(curlCfg, inputFd)) {
            error = "Failed to create Ollama curl config";
            return false;
        }
        const auto res = runSupervised({"curl", "-q", "-K", "-"}, remaining, inputFd.value, kMaxHttpBytes, cancelFlag);
        if (!res.ok) {
            error = "Local Ollama failed: " + res.error;
            return false;
        }
        const auto parsed = Json::parse(res.stdoutText, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            error = "Invalid JSON from local Ollama";
            return false;
        }
        if (parsed.contains("error") && parsed["error"].is_string()) {
            error = "Ollama error: " + parsed["error"].get<std::string>();
            return false;
        }
        if (!parsed.contains("response") || !parsed["response"].is_string()) {
            error = "Local Ollama response missing translated text";
            return false;
        }
        outTranslations.push_back(trimWhitespace(parsed["response"].get<std::string>()));
    }
    return true;
}

// --- Custom CLI backend ---
bool translateWithCommand(const TranslateConfig& config,
                          const std::vector<std::string>& texts,
                          const std::string& srcCode,
                          const std::string& tgtCode,
                          const std::string& srcNllb,
                          const std::string& tgtNllb,
                          std::vector<std::string>& outTranslations,
                          std::string& error,
                          const std::atomic_bool* cancelFlag) {
    if (config.command.empty()) {
        error = "translate_command is empty";
        return false;
    }
    const auto split = splitTranslateCommand(config.command, srcCode, tgtCode, srcNllb, tgtNllb);
    if (!split.error.empty()) {
        error = split.error;
        return false;
    }
    const auto deadline = Clock::now() + std::chrono::seconds(config.timeout);
    outTranslations.clear();
    outTranslations.reserve(texts.size());
    for (const auto& item : texts) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Translation cancelled";
            return false;
        }
        if (trimWhitespace(item).empty() || isTrivialNonTranslatable(item)) {
            outTranslations.push_back(item);
            continue;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) {
            error = "Translation command timed out";
            return false;
        }
        Fd inputFd;
        if (!createUnlinkedPrivateInput(item, inputFd)) {
            error = "Failed to prepare stdin for translate_command";
            return false;
        }
        const auto res = runSupervised(split.argv, remaining, inputFd.value, kMaxCmdBytes, cancelFlag);
        if (!res.ok) {
            error = res.error;
            return false;
        }
        std::string out = res.stdoutText;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        outTranslations.push_back(std::move(out));
    }
    return true;
}

// --- Locale parsing for auto target resolution ---
std::string localeStringToCode(std::string_view raw) {
    if (raw.empty())
        return {};
    std::string s = toLowerAscii(trimWhitespace(raw));
    if (s.empty() || s == "auto" || s == "system" || s == "c" || s == "posix" || s.starts_with("c."))
        return {};
    if (const auto dot = s.find('.'); dot != std::string::npos) s.resize(dot);
    if (const auto at = s.find('@'); at != std::string::npos) s.resize(at);
    std::ranges::replace(s, '_', '-');
    if (const auto dash = s.find('-'); dash != std::string::npos) s.resize(dash);
    return normalizeTranslateLanguage(s, false);
}

std::string systemLocaleCode() {
    for (const char* envName : {"HYPRCAPTURE_LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        if (const char* v = std::getenv(envName); v && *v) {
            if (auto code = localeStringToCode(v); !code.empty())
                return code;
        }
    }
    return {};
}

// UTF-8 lowercase word tokenization for Latin language detection.
void appendUtf8LowerChar(std::uint32_t cp, std::string& out) {
    // ASCII uppercase -> lowercase.
    if (cp >= 'A' && cp <= 'Z') {
        out.push_back(static_cast<char>(cp + 32));
        return;
    }
    // Turkish dotted/dotless I normalization and common Latin-1/Latin-Extended uppercase.
    switch (cp) {
        case 0x0130: out += "i"; return; // İ
        case 0x0131: out += "\xC4\xB1"; return; // ı
        case 0x011E: cp = 0x011F; break; // Ğ -> ğ
        case 0x015E: cp = 0x015F; break; // Ş -> ş
        case 0x00C7: cp = 0x00E7; break; // Ç -> ç
        case 0x00D6: cp = 0x00F6; break; // Ö -> ö
        case 0x00DC: cp = 0x00FC; break; // Ü -> ü
        case 0x00C4: cp = 0x00E4; break; // Ä -> ä
        case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: cp += 32; break;
        case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB: cp += 32; break;
        case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: cp += 32; break;
        case 0x00D1: case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: cp += 32; break;
        case 0x00D9: case 0x00DA: case 0x00DB: cp += 32; break;
        default: break;
    }
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

} // namespace

const std::vector<TranslateLanguageInfo>& supportedTranslateLanguages() {
    static const std::vector<TranslateLanguageInfo> kLanguages = {
        {"auto", "",         "Auto",       "Auto"},
        {"tur",  "tur_Latn", "Turkish",    "Türkçe"},
        {"eng",  "eng_Latn", "English",    "English"},
        {"deu",  "deu_Latn", "German",     "Deutsch"},
        {"fra",  "fra_Latn", "French",     "Français"},
        {"spa",  "spa_Latn", "Spanish",    "Español"},
        {"ita",  "ita_Latn", "Italian",    "Italiano"},
        {"rus",  "rus_Cyrl", "Russian",    "Русский"},
        {"ara",  "arb_Arab", "Arabic",     "العربية"},
        {"jpn",  "jpn_Jpan", "Japanese",   "日本語"},
        {"kor",  "kor_Hang", "Korean",     "한국어"},
        {"zho",  "zho_Hans", "Chinese",    "中文"},
        {"por",  "por_Latn", "Portuguese", "Português"},
        {"nld",  "nld_Latn", "Dutch",      "Nederlands"},
        {"pol",  "pol_Latn", "Polish",     "Polski"},
        {"ukr",  "ukr_Cyrl", "Ukrainian",  "Українська"},
    };
    return kLanguages;
}

std::string normalizeTranslateLanguage(std::string_view code, bool allowAuto) {
    std::string s = toLowerAscii(trimWhitespace(code));
    std::ranges::replace(s, '_', '-');
    if (s.empty() || s == "auto" || s == "system")
        return allowAuto ? "auto" : "";
    if (const auto dash = s.find('-'); dash != std::string::npos) {
        const auto base = s.substr(0, dash);
        if (!base.empty()) s = base;
    }
    if (const auto* info = findLanguageInfo(s); info && info->code != "auto")
        return info->code;

    static const std::unordered_map<std::string_view, std::string_view> kAliases = {
        {"en", "eng"}, {"english", "eng"},
        {"tr", "tur"}, {"turkish", "tur"}, {"turkce", "tur"}, {"türkçe", "tur"},
        {"de", "deu"}, {"ger", "deu"}, {"german", "deu"}, {"deutsch", "deu"},
        {"fr", "fra"}, {"fre", "fra"}, {"french", "fra"},
        {"es", "spa"}, {"spanish", "spa"},
        {"it", "ita"}, {"italian", "ita"},
        {"ru", "rus"}, {"russian", "rus"},
        {"ar", "ara"}, {"arb", "ara"}, {"arabic", "ara"},
        {"ja", "jpn"}, {"jp", "jpn"}, {"japanese", "jpn"},
        {"ko", "kor"}, {"kr", "kor"}, {"korean", "kor"},
        {"zh", "zho"}, {"chi", "zho"}, {"cmn", "zho"}, {"chinese", "zho"},
        {"pt", "por"}, {"portuguese", "por"},
        {"nl", "nld"}, {"dut", "nld"}, {"dutch", "nld"},
        {"pl", "pol"}, {"polish", "pol"},
        {"uk", "ukr"}, {"ua", "ukr"}, {"ukrainian", "ukr"},
    };
    if (const auto it = kAliases.find(s); it != kAliases.end())
        return std::string(it->second);
    return {};
}

namespace {

struct DetectedLangResult {
    std::string code = "eng";
    int score = 0;
    int runnerUp = 0;
    bool strong = false;
};

DetectedLangResult detectTextLanguageDetailed(std::string_view text, std::string_view ocrLanguagesHint = {}) {
    int kana = 0, hangul = 0, han = 0, arabic = 0, cyrillic = 0, ukrSpecific = 0, latin = 0;
    int scoreTur = 0, scoreEng = 0, scoreDeu = 0, scoreFra = 0, scoreSpa = 0,
        scoreIta = 0, scorePor = 0, scoreNld = 0, scorePol = 0;

    std::vector<std::string> words;
    std::string currentWord;
    int wordTurDiac = 0, wordDeuDiac = 0, wordFraDiac = 0, wordSpaDiac = 0, wordPorDiac = 0, wordPolDiac = 0;

    auto flushWord = [&] {
        if (!currentWord.empty()) {
            // Cap per-word diacritic bonus so a single foreign proper noun (e.g. "İstanbul"
            // inside an English sentence) cannot override several genuine English words.
            scoreTur += std::min(wordTurDiac, 6);
            scoreDeu += std::min(wordDeuDiac, 8);
            scoreFra += std::min(wordFraDiac, 6);
            scoreSpa += std::min(wordSpaDiac, 6);
            scorePor += std::min(wordPorDiac, 6);
            scorePol += std::min(wordPolDiac, 8);
            words.push_back(std::move(currentWord));
            currentWord.clear();
        }
        wordTurDiac = wordDeuDiac = wordFraDiac = wordSpaDiac = wordPorDiac = wordPolDiac = 0;
    };

    for (std::size_t i = 0; i < text.size();) {
        std::uint32_t cp = 0;
        decodeUtf8At(text, i, cp);

        if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF)) {
            ++kana;
            flushWord();
            continue;
        }
        if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F)) {
            ++hangul;
            flushWord();
            continue;
        }
        if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) {
            ++han;
            flushWord();
            continue;
        }
        if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) || (cp >= 0x08A0 && cp <= 0x08FF)) {
            ++arabic;
            flushWord();
            continue;
        }
        if (cp >= 0x0400 && cp <= 0x04FF) {
            ++cyrillic;
            if (cp == 0x0456 || cp == 0x0406 || cp == 0x0457 || cp == 0x0407 ||
                cp == 0x0454 || cp == 0x0404 || cp == 0x0491 || cp == 0x0490)
                ++ukrSpecific;
            flushWord();
            continue;
        }

        const bool isAsciiLetter = (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
        const bool isLatinExt = (cp >= 0x00C0 && cp <= 0x024F && cp != 0x00D7 && cp != 0x00F7);
        if (isAsciiLetter || isLatinExt) {
            ++latin;
            appendUtf8LowerChar(cp, currentWord);
            if (cp == 0x011E || cp == 0x011F || cp == 0x015E || cp == 0x015F || cp == 0x0130 || cp == 0x0131)
                wordTurDiac += 5; // ğĞşŞıİ
            else if (cp == 0x00DF)
                wordDeuDiac += 8; // ß
            else if (cp == 0x00D1 || cp == 0x00F1)
                wordSpaDiac += 6; // ñÑ
            else if (cp == 0x00C3 || cp == 0x00E3 || cp == 0x00D5 || cp == 0x00F5)
                wordPorDiac += 6; // ãõ
            else if (cp == 0x0104 || cp == 0x0105 || cp == 0x0106 || cp == 0x0107 ||
                     cp == 0x0118 || cp == 0x0119 || cp == 0x0141 || cp == 0x0142 ||
                     cp == 0x0143 || cp == 0x0144 || cp == 0x015A || cp == 0x015B ||
                     cp == 0x0179 || cp == 0x017A || cp == 0x017B || cp == 0x017C)
                wordPolDiac += 6; // Polish letters
            else if (cp == 0x00C7 || cp == 0x00E7) {
                wordTurDiac += 2; wordFraDiac += 2; wordPorDiac += 2; // çÇ
            } else if (cp == 0x00D6 || cp == 0x00F6 || cp == 0x00DC || cp == 0x00FC) {
                wordTurDiac += 2; wordDeuDiac += 2; // öÖüÜ
            } else if (cp == 0x00C4 || cp == 0x00E4) {
                wordDeuDiac += 4; // äÄ
            } else if (cp == 0x0152 || cp == 0x0153 || cp == 0x00EA || cp == 0x00EB || cp == 0x00EE || cp == 0x00EF || cp == 0x00FB) {
                wordFraDiac += 4;
            } else if (cp == 0x00E9 || cp == 0x00E8 || cp == 0x00E0) {
                wordFraDiac += 2; scoreIta += 1; wordSpaDiac += 1; wordPorDiac += 1;
            }
        } else {
            if (cp == 0x00BF || cp == 0x00A1) scoreSpa += 8; // ¿¡
            flushWord();
        }
    }
    flushWord();

    // Non-Latin script checks first (high confidence).
    if (kana >= 2 || (kana >= 1 && kana + han >= latin)) return {"jpn", kana * 10, 0, true};
    if (hangul >= 2 && hangul >= latin / 2) return {"kor", hangul * 10, 0, true};
    if (han >= 2 && han >= latin / 2) return {"zho", han * 10, 0, true};
    if (arabic >= 2 && arabic >= latin / 2) return {"ara", arabic * 10, 0, true};
    if (cyrillic >= 2 && cyrillic >= latin / 2) return {ukrSpecific > 0 ? "ukr" : "rus", cyrillic * 10, 0, true};

    static const std::unordered_set<std::string_view> kTurWords = {
        "ve", "veya", "bir", "bu", "için", "icin", "ile", "değil", "degil", "olarak",
        "da", "de", "ki", "mı", "mi", "mu", "mü", "daha", "çok", "cok",
        "ama", "ancak", "fakat", "çünkü", "cunku", "eğer", "eger", "gibi", "kadar",
        "sonra", "önce", "once", "olan", "her", "hiç", "hic", "bazı", "bazi",
        "diğer", "diger", "büyük", "küçük", "iyi", "kötü", "hızlı", "kolay",
        "ücretsiz", "yerel", "bulut", "çevrimdışı", "çevrimiçi", "görüntü", "resim",
        "metin", "seç", "seçin", "tıkla", "tıklayın", "aç", "açın", "sil", "ekle",
        "göster", "gizle", "başlat", "durdur", "pencere", "tam", "bölge", "pano",
        "klavye", "kısayol", "kısayollar", "güvenlik", "kontrol", "kontrolü",
        "doğrula", "doğrulandı", "indir", "yükle", "güncelle", "hata", "uyarı",
        "hazır", "dil", "keşfet", "rehber", "rehberi", "özel", "yaz", "kış",
        "dağ", "dağlar", "macera", "fırsat", "fırsatlar", "indirim", "indirimi",
        "fiyat", "başladı", "hemen", "hoş", "geldiniz", "merhaba", "dünya", "dunya",
        "lütfen", "lutfen", "teşekkür", "evet", "hayır", "ekran", "çeviri",
        "ayarlar", "dosya", "kaydet", "kopyala", "kapat", "nasıl", "neden",
        "şimdi", "burada", "yeni", "tüm", "bunu", "şekilde", "üzerinde", "üzerine",
    };
    static const std::unordered_set<std::string_view> kEngWords = {
        "the", "and", "is", "are", "was", "were", "for", "with", "that", "this",
        "from", "have", "has", "not", "you", "your", "will", "can", "all", "about",
        "in", "on", "at", "to", "of", "by", "as", "or", "an", "be", "do", "no",
        "so", "if", "it", "we", "he", "she", "they", "our", "out", "up", "new",
        "now", "use", "get", "set", "add", "any", "one", "two", "more", "most",
        "hello", "world", "please", "thank", "file", "edit", "view", "settings",
        "copy", "save", "open", "close", "cancel", "search", "window", "screen",
        "what", "when", "where", "which", "would", "could", "should", "into", "their",
        "text", "image", "photo", "select", "click", "press", "show", "hide",
        "mode", "auto", "local", "cloud", "free", "fast", "safe", "privacy",
        "offline", "online", "explore", "guide", "summer", "winter", "wild",
        "mountains", "adventure", "download", "install", "update", "version",
        "error", "warning", "ready", "translate", "translation", "language",
        "capture", "screenshot", "clipboard", "keyboard", "shortcuts", "directly",
        "without", "servers", "verify", "verified", "security", "check", "model",
        "files", "every", "built", "native", "system", "enable", "disable",
        "start", "stop", "record", "recording", "audio", "video", "fullscreen",
        "region", "editor", "toolbar", "button", "menu", "help", "back", "next",
        "done", "yes", "live", "selection", "neural", "instant", "translate",
    };
    static const std::unordered_set<std::string_view> kDeuWords = {
        "der", "die", "das", "und", "ist", "nicht", "mit", "für", "auf", "ein",
        "eine", "von", "zu", "den", "dem", "sich", "auch", "wie", "oder", "aber",
        "hallo", "welt", "bitte", "danke", "datei", "einstellungen", "speichern",
        "willkommen", "öffnen", "zukunft",
    };
    static const std::unordered_set<std::string_view> kFraWords = {
        "le", "la", "les", "des", "une", "est", "pour", "dans", "avec", "sur",
        "pas", "que", "qui", "nous", "vous", "sont", "mais", "comme", "plus",
        "bonjour", "monde", "merci", "fichier", "enregistrer", "copier",
    };
    static const std::unordered_set<std::string_view> kSpaWords = {
        "el", "los", "las", "que", "para", "con", "una", "por", "del", "como",
        "pero", "más", "mas", "está", "este", "esta", "hola", "mundo", "gracias",
        "archivo", "guardar", "copiar", "configuración",
    };
    static const std::unordered_set<std::string_view> kItaWords = {
        "il", "lo", "gli", "della", "delle", "che", "per", "non", "sono",
        "questo", "questa", "anche", "ciao", "mondo", "grazie", "salva",
    };
    static const std::unordered_set<std::string_view> kPorWords = {
        "não", "nao", "para", "com", "uma", "dos", "das", "mais", "você",
        "voce", "são", "sao", "olá", "ola", "obrigado", "arquivo", "salvar",
    };
    static const std::unordered_set<std::string_view> kNldWords = {
        "het", "een", "van", "niet", "voor", "met", "zijn", "maar", "ook",
        "naar", "door", "bij", "aan", "deze", "bestand", "opslaan",
    };
    static const std::unordered_set<std::string_view> kPolWords = {
        "nie", "jest", "się", "sie", "oraz", "przez", "tego", "który",
        "bardzo", "witaj", "plik", "zapisz",
    };

    for (const auto& w : words) {
        if (kTurWords.contains(w)) scoreTur += 6;
        if (kEngWords.contains(w)) scoreEng += 6;
        if (kDeuWords.contains(w)) scoreDeu += 6;
        if (kFraWords.contains(w)) scoreFra += 6;
        if (kSpaWords.contains(w)) scoreSpa += 6;
        if (kItaWords.contains(w)) scoreIta += 6;
        if (kPorWords.contains(w)) scorePor += 6;
        if (kNldWords.contains(w)) scoreNld += 6;
        if (kPolWords.contains(w)) scorePol += 6;

        // Subtle Turkish agglutinative suffix clue for ASCII-only Turkish text.
        if (w.size() >= 6 && !kEngWords.contains(w)) {
            if (w.ends_with("leri") || w.ends_with("lari") || w.ends_with("lar\xC4\xB1") ||
                w.ends_with("yor") || w.ends_with("d\xC4\xB1r") || w.ends_with("dir") ||
                w.ends_with("t\xC4\xB1r") || w.ends_with("l\xC4\xB1k") || w.ends_with("lik") ||
                w.ends_with("s\xC4\xB1z") || w.ends_with("siz")) {
                scoreTur += 2;
            }
        }
    }

    const std::array<std::pair<const char*, int>, 9> candidates{{
        {"eng", scoreEng}, {"tur", scoreTur}, {"deu", scoreDeu},
        {"fra", scoreFra}, {"spa", scoreSpa}, {"ita", scoreIta},
        {"por", scorePor}, {"nld", scoreNld}, {"pol", scorePol},
    }};
    const char* bestCode = "eng";
    int bestScore = 0;
    int runnerUp = 0;
    for (const auto& [code, sc] : candidates) {
        if (sc > bestScore) {
            runnerUp = bestScore;
            bestScore = sc;
            bestCode = code;
        } else if (sc > runnerUp) {
            runnerUp = sc;
        }
    }
    if (bestScore > 0) {
        const bool strong = (bestScore >= 6 && bestScore >= runnerUp + 4) ||
                            (words.size() <= 2 && bestScore >= 5 && runnerUp == 0);
        return {bestCode, bestScore, runnerUp, strong};
    }

    // Gentle fallback using OCR language hint if no stopwords/diacritics matched.
    if (!ocrLanguagesHint.empty()) {
        const auto plus = ocrLanguagesHint.find('+');
        const auto primary = ocrLanguagesHint.substr(0, plus);
        if (const auto norm = normalizeTranslateLanguage(primary, false); !norm.empty() && norm != "tur")
            return {norm, 0, 0, false};
    }
    return {"eng", 0, 0, false};
}

} // namespace

std::string detectTextLanguage(std::string_view text, std::string_view ocrLanguagesHint) {
    return detectTextLanguageDetailed(text, ocrLanguagesHint).code;
}

std::string resolveTargetTranslateLanguage(std::string_view configuredTarget,
                                           std::string_view detectedSource,
                                           std::string_view uiLocale) {
    const std::string explicitTarget = normalizeTranslateLanguage(configuredTarget, true);
    if (!explicitTarget.empty() && explicitTarget != "auto")
        return explicitTarget;

    const std::string sysCode = systemLocaleCode();
    std::string baseTarget = localeStringToCode(uiLocale);
    if (baseTarget.empty())
        baseTarget = sysCode;
    if (baseTarget.empty())
        baseTarget = "eng";

    const std::string normSource = normalizeTranslateLanguage(detectedSource, false);
    if (!normSource.empty() && normSource == baseTarget) {
        if (baseTarget == "tur")
            return "eng";
        // If base target is English (or another language matching source), flip to Turkish when on Turkish system or default English->Turkish.
        if (baseTarget == "eng")
            return (sysCode == "tur" || localeStringToCode(uiLocale) == "tur") ? "tur" : "tur";
        return "eng";
    }
    return baseTarget;
}

TranslateEngineStatus queryTranslateStatus(const TranslateConfig& config) {
    TranslateEngineStatus st;
    if (const auto err = validateTranslateConfig(config); !err.empty()) {
        st.available = false;
        st.canInstallModel = false;
        st.detail = err;
        return st;
    }
    if (config.mode == "off") {
        st.available = false;
        st.canInstallModel = false;
        st.detail = "Translation is disabled (translate_mode = off)";
        return st;
    }

    const ModelPreset* preset = findPreset(config.model);
    if (!preset) preset = &kPresetNllb600M;
    const auto presetDir = resolvePresetDir(config, *preset);
    st.downloadBytes = preset->totalBytes;
    st.modelPath = presetDir.string();

    auto checkCt2 = [&]() -> bool {
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
        std::filesystem::path mpath;
        const ModelPreset* matchedPreset = nullptr;
        const bool ready = modelReadyOnDisk(config, &mpath, &matchedPreset);
        st.modelPath = mpath.string();
        st.canInstallModel = true;
        if (matchedPreset) {
            st.activeModel = matchedPreset->id;
            st.downloadBytes = matchedPreset->totalBytes;
        } else {
            st.activeModel = config.model.empty() ? "nllb-600m" : config.model;
        }
        if (ready) {
            st.available = true;
            st.modelInstalled = true;
            st.resolvedEngine = "ctranslate2";
            st.detail = "Offline CTranslate2 NLLB-200 ready (" + st.activeModel + ")";
            return true;
        }
        return false;
#else
        st.canInstallModel = false;
        return false;
#endif
    };

    auto checkOllama = [&]() -> bool {
        const auto probe = probeLocalOllama(config, std::chrono::milliseconds(1500));
        if (probe.reachable && !probe.chosenModel.empty()) {
            st.available = true;
            st.modelInstalled = true;
            st.resolvedEngine = "ollama";
            st.activeModel = probe.chosenModel;
            st.detail = "Local Ollama ready (" + probe.chosenModel + ")";
            return true;
        }
        if (!probe.error.empty())
            st.detail = probe.error;
        return false;
    };

    auto checkCommand = [&]() -> bool {
        if (config.command.empty()) {
            st.detail = "translate_command is not configured";
            return false;
        }
        const auto split = splitTranslateCommand(config.command, "eng", "tur", "eng_Latn", "tur_Latn");
        if (!split.error.empty()) {
            st.detail = split.error;
            return false;
        }
        if (findTrustedProgram(split.argv[0]).empty()) {
            st.detail = "Trusted translate_command executable not found: " + split.argv[0];
            return false;
        }
        st.available = true;
        st.modelInstalled = true;
        st.canInstallModel = false;
        st.resolvedEngine = "command";
        st.activeModel = split.argv[0];
        st.detail = "Trusted custom command ready (" + split.argv[0] + ")";
        return true;
    };

    if (config.engine == "google") {
        const bool hasCurl = !findTrustedProgram("curl").empty();
        // Also populate local offline model metadata so status UI knows whether offline fallback exists.
        checkCt2();
        st.resolvedEngine = "google";
        st.activeModel = "google-translate";
        st.available = hasCurl;
        st.detail = hasCurl
            ? "Free Google Translate (Cloud)"
            : "Google Translate requires trusted curl executable";
        return st;
    }
    if (config.engine == "ctranslate2") {
        if (!checkCt2()) {
            st.resolvedEngine = "ctranslate2";
            st.detail = "Local NLLB-200 model (" + st.activeModel + ") is not installed yet";
        }
        return st;
    }
    if (config.engine == "ollama") {
        st.canInstallModel = false;
        if (!checkOllama()) {
            st.resolvedEngine = "ollama";
            if (st.detail.empty()) st.detail = "Local Ollama is not reachable on loopback";
        }
        return st;
    }
    if (config.engine == "command") {
        st.canInstallModel = false;
        if (!checkCommand())
            st.resolvedEngine = "command";
        return st;
    }

    // engine == "auto": prefer free keyless Google Translate first, with automatic offline fallback
    // to CTranslate2 NLLB-200 -> local Ollama -> trusted command when offline or rate-limited.
    const bool hasCurl = !findTrustedProgram("curl").empty();
    const bool hasCt2 = checkCt2();
    const std::string ct2ModelName = st.activeModel;
    if (hasCurl) {
        st.available = true;
        st.resolvedEngine = "google";
        st.activeModel = "google-translate";
        st.detail = hasCt2
            ? ("Google Translate ready (offline fallback: " + ct2ModelName + ")")
            : "Google Translate ready (install NLLB-200 for offline fallback)";
        return st;
    }
    if (hasCt2)
        return st;
    if (checkOllama())
        return st;
    if (!config.command.empty() && checkCommand())
        return st;

    st.available = false;
    st.modelInstalled = false;
    st.resolvedEngine = "ctranslate2";
    st.activeModel = preset->id;
    st.modelPath = presetDir.string();
    st.downloadBytes = preset->totalBytes;
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
    st.canInstallModel = true;
    st.detail = "Local NLLB-200 model (" + st.activeModel + ") not installed yet";
#else
    st.canInstallModel = false;
    st.detail = "Built without CTranslate2 and no local Ollama model found";
#endif
    return st;
}

TranslateResponse runTranslation(const TranslateConfig& config,
                                 const TranslateRequest& request,
                                 const std::atomic_bool* cancelFlag) {
    const auto started = Clock::now();
    TranslateResponse resp;

    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        resp.error = "Translation cancelled";
        return resp;
    }
    if (const auto err = validateTranslateConfig(config); !err.empty()) {
        resp.error = err;
        return resp;
    }
    if (config.mode == "off") {
        resp.error = "Translation is disabled";
        return resp;
    }
    if (request.texts.empty()) {
        resp.ok = true;
        return resp;
    }

    const std::string requestedSource = normalizeTranslateLanguage(
        request.sourceLanguage.empty() ? config.sourceLanguage : request.sourceLanguage, true);
    const bool autoSource = requestedSource.empty() || requestedSource == "auto";
    const std::string rawRequestedTarget = request.targetLanguage.empty() ? config.targetLanguage : request.targetLanguage;
    const std::string normRequestedTarget = normalizeTranslateLanguage(rawRequestedTarget, true);
    const bool autoTarget = normRequestedTarget.empty() || normRequestedTarget == "auto";

    // Per-block independent language detection (used for dominant language, mixed-block
    // passthrough, and per-block local translation grouping).
    std::vector<DetectedLangResult> blockDet(request.texts.size());
    std::unordered_map<std::string, int> langVotes;
    std::string combinedSample;
    for (std::size_t i = 0; i < request.texts.size(); ++i) {
        const auto& t = request.texts[i];
        if (!t.empty() && combinedSample.size() < 4096) {
            if (!combinedSample.empty()) combinedSample.push_back('\n');
            combinedSample.append(t, 0, std::min<std::size_t>(t.size(), 2048));
        }
        if (autoSource && !trimWhitespace(t).empty() && !isTrivialNonTranslatable(t)) {
            blockDet[i] = detectTextLanguageDetailed(t);
            const int weight = std::max(1, blockDet[i].score);
            langVotes[blockDet[i].code] += weight;
        }
    }

    std::string dominantSource;
    if (!autoSource) {
        dominantSource = requestedSource;
    } else if (request.texts.size() == 1) {
        dominantSource = blockDet[0].code;
    } else {
        int bestVote = -1;
        for (const auto& [code, votes] : langVotes) {
            if (votes > bestVote) {
                bestVote = votes;
                dominantSource = code;
            }
        }
        if (dominantSource.empty())
            dominantSource = detectTextLanguage(combinedSample);
    }

    resp.detectedSourceLanguage = dominantSource;
    resp.resolvedTargetLanguage = resolveTargetTranslateLanguage(rawRequestedTarget, dominantSource, request.uiLocale);

    // If explicitly set to identical source and target, return input directly without error.
    if (!autoSource && resp.detectedSourceLanguage == resp.resolvedTargetLanguage) {
        resp.ok = true;
        resp.translations = request.texts;
        resp.engineUsed = "passthrough";
        resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        return resp;
    }

    // --- 1. Free keyless Google Translate path ("google" or first choice in "auto") ---
    std::string googleError;
    if (config.engine == "google" || config.engine == "auto") {
        std::string targetForGoogle = resp.resolvedTargetLanguage;
        const std::string slForGoogle = autoSource ? "auto" : requestedSource;

        auto runGooglePass = [&](const std::string& sl,
                                 const std::string& tl,
                                 std::vector<std::string>& outTexts,
                                 std::string& outDet,
                                 std::string& gErr) -> bool {
            // For multi-block auto-source screenshots with mixed languages (e.g. a Turkish
            // label sitting alongside English blocks when target is Turkish), keep blocks
            // that are already strongly in the target language untouched.
            std::vector<std::size_t> sendIndices;
            std::vector<std::string> sendTexts;
            outTexts = request.texts;

            bool hasNonTargetBlock = false;
            if (autoSource && request.texts.size() > 1) {
                for (std::size_t i = 0; i < request.texts.size(); ++i) {
                    if (!trimWhitespace(request.texts[i]).empty() && !isTrivialNonTranslatable(request.texts[i]) &&
                        !(blockDet[i].strong && blockDet[i].code == tl)) {
                        hasNonTargetBlock = true;
                        break;
                    }
                }
            }

            for (std::size_t i = 0; i < request.texts.size(); ++i) {
                if (trimWhitespace(request.texts[i]).empty() || isTrivialNonTranslatable(request.texts[i]))
                    continue;
                if (hasNonTargetBlock && autoSource && blockDet[i].strong && blockDet[i].code == tl)
                    continue; // Already in target language on a mixed screenshot.
                sendIndices.push_back(i);
                sendTexts.push_back(request.texts[i]);
            }
            if (sendTexts.empty()) {
                outDet = tl;
                return true;
            }

            std::vector<std::string> translatedSubset;
            if (!translateWithGoogle(config, sendTexts, sl, tl, translatedSubset, outDet, gErr, cancelFlag))
                return false;
            for (std::size_t k = 0; k < sendIndices.size() && k < translatedSubset.size(); ++k)
                outTexts[sendIndices[k]] = std::move(translatedSubset[k]);
            return true;
        };

        std::vector<std::string> googleOut;
        std::string googleDetected;
        if (runGooglePass(slForGoogle, targetForGoogle, googleOut, googleDetected, googleError)) {
            // Smart Auto-Flip: if source & target were both "auto" and Google's neural detector
            // reveals the text was actually already in targetForGoogle (e.g. ASCII Turkish -> "tr"),
            // automatically flip tr <-> en and re-translate cleanly!
            if (autoSource && autoTarget && !googleDetected.empty() && googleDetected == targetForGoogle) {
                const std::string flippedTarget = (targetForGoogle == "tur") ? "eng" : "tur";
                std::vector<std::string> flippedOut;
                std::string flippedDet;
                std::string flipErr;
                if (runGooglePass(googleDetected, flippedTarget, flippedOut, flippedDet, flipErr)) {
                    resp.translations = std::move(flippedOut);
                    resp.detectedSourceLanguage = googleDetected;
                    resp.resolvedTargetLanguage = flippedTarget;
                    resp.engineUsed = "google";
                    resp.ok = true;
                    resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                    return resp;
                }
                googleError = flipErr;
            } else {
                resp.translations = std::move(googleOut);
                if (!googleDetected.empty())
                    resp.detectedSourceLanguage = googleDetected;
                resp.resolvedTargetLanguage = targetForGoogle;
                resp.engineUsed = "google";
                resp.ok = true;
                resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                return resp;
            }
        }

        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            resp.error = "Translation cancelled";
            resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
            return resp;
        }
        if (config.engine == "google") {
            resp.ok = false;
            resp.error = googleError.empty() ? "Google Translate request failed" : googleError;
            resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
            return resp;
        }
        // In "auto" mode, seamlessly fall back to local offline engines below!
    }

    // --- 2. Local Offline Backends (CTranslate2 NLLB-200 -> Local Ollama -> Trusted Command) ---
    TranslateConfig localCfg = config;
    if (localCfg.engine == "auto") {
        // Resolve best available local offline engine without bouncing back to Google.
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
        if (modelReadyOnDisk(localCfg)) {
            localCfg.engine = "ctranslate2";
        } else if (probeLocalOllama(localCfg, std::chrono::milliseconds(1200)).reachable) {
            localCfg.engine = "ollama";
        } else if (!localCfg.command.empty()) {
            localCfg.engine = "command";
        } else {
            localCfg.engine = "ctranslate2";
        }
#else
        if (probeLocalOllama(localCfg, std::chrono::milliseconds(1200)).reachable) {
            localCfg.engine = "ollama";
        } else if (!localCfg.command.empty()) {
            localCfg.engine = "command";
        } else {
            localCfg.engine = "ctranslate2";
        }
#endif
    }

    const auto status = queryTranslateStatus(localCfg);
    if (!status.available) {
        resp.modelMissing = (status.resolvedEngine == "ctranslate2" && !status.modelInstalled);
        resp.error = !googleError.empty()
            ? (googleError + "; offline fallback unavailable: " + status.detail)
            : (status.detail.empty() ? "No local translation engine available" : status.detail);
        resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        return resp;
    }

    // Per-block independent language grouping + preprocessing (soft-wrap joining & ALL-CAPS normalization).
    resp.translations = request.texts;
    std::map<std::string, std::vector<std::size_t>> groupsBySource;
    std::vector<std::string> prepared(request.texts.size());

    for (std::size_t i = 0; i < request.texts.size(); ++i) {
        if (trimWhitespace(request.texts[i]).empty() || isTrivialNonTranslatable(request.texts[i]))
            continue;
        std::string srcCode = dominantSource;
        if (!autoSource) {
            srcCode = requestedSource;
        } else if (request.texts.size() > 1 && blockDet[i].strong) {
            srcCode = blockDet[i].code;
        }
        // Keep blocks already in the target language untouched (mixed-language screenshots).
        if (srcCode == resp.resolvedTargetLanguage)
            continue;
        prepared[i] = preprocessBlockText(request.texts[i], srcCode == "tur");
        groupsBySource[srcCode].push_back(i);
    }

    if (groupsBySource.empty()) {
        resp.ok = true;
        resp.engineUsed = "passthrough";
        resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        return resp;
    }

    const std::string tgtNllb = nllbCodeFor(resp.resolvedTargetLanguage);
    bool ok = true;
    std::string err;

    for (const auto& [srcCode, indices] : groupsBySource) {
        std::vector<std::string> groupTexts;
        groupTexts.reserve(indices.size());
        for (std::size_t idx : indices)
            groupTexts.push_back(prepared[idx]);

        const std::string srcNllb = nllbCodeFor(srcCode);
        std::vector<std::string> groupOut;
        if (status.resolvedEngine == "ctranslate2") {
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
            ok = translateWithCt2(status.modelPath, groupTexts, srcNllb, tgtNllb, groupOut, err, cancelFlag);
            resp.engineUsed = "ctranslate2";
#else
            ok = false;
            err = "CTranslate2 support was disabled at build time";
#endif
        } else if (status.resolvedEngine == "ollama") {
            ok = translateWithOllama(config, status.activeModel, groupTexts,
                                     srcCode, resp.resolvedTargetLanguage,
                                     groupOut, err, cancelFlag);
            resp.engineUsed = "ollama";
        } else if (status.resolvedEngine == "command") {
            ok = translateWithCommand(config, groupTexts,
                                      srcCode, resp.resolvedTargetLanguage,
                                      srcNllb, tgtNllb, groupOut, err, cancelFlag);
            resp.engineUsed = "command";
        } else {
            ok = false;
            err = "Unsupported translation engine: " + status.resolvedEngine;
        }
        if (!ok) break;
        for (std::size_t k = 0; k < indices.size() && k < groupOut.size(); ++k)
            resp.translations[indices[k]] = std::move(groupOut[k]);
    }

    resp.ok = ok;
    if (!ok) resp.error = err;
    resp.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    return resp;
}

bool installTranslateModel(const TranslateConfig& config,
                           std::string& error,
                           TranslateInstallProgress progress,
                           const std::atomic_bool* cancelFlag) {
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        error = "Model download cancelled";
        return false;
    }
    if (const auto err = validateTranslateConfig(config); !err.empty()) {
        error = err;
        return false;
    }
    if (findTrustedProgram("curl").empty()) {
        error = "curl is required to download the local NLLB-200 model";
        return false;
    }

    const ModelPreset* preset = findPreset(config.model);
    if (!preset) preset = &kPresetNllb600M;

    const auto targetDir = resolvePresetDir(config, *preset);
    if (targetDir.empty() || !ensurePrivateDir(targetDir)) {
        error = "Failed to create private model directory: " + targetDir.string();
        return false;
    }

    std::uint64_t completedBytes = 0;
    const std::uint64_t totalBytes = preset->totalBytes;
    if (progress)
        progress(0, totalBytes, "");

    for (const auto& asset : preset->files) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Model download cancelled";
            return false;
        }
        const auto finalPath = targetDir / asset.name;
        std::uint64_t existingBytes = 0;
        if (sha256File(finalPath, &existingBytes) == asset.sha256 && existingBytes == asset.size) {
            completedBytes += asset.size;
            if (progress)
                progress(completedBytes, totalBytes, asset.name);
            continue;
        }

        const auto partPath = targetDir / ("." + std::string(asset.name) + ".part." + std::to_string(getpid()));
        unlink(partPath.c_str());

        const std::string url = std::string("https://huggingface.co/") + preset->repo +
                                "/resolve/" + preset->commit + "/" + asset.name;
        const std::uint64_t maxAllowed = asset.size + 4096ULL;
        std::string curlCfg =
            "url = " + curlQuote(url) + "\n"
            "output = " + curlQuote(partPath.string()) + "\n"
            "location\n"
            "fail\n"
            "silent\n"
            "show-error\n"
            "globoff\n"
            "proto = \"=https\"\n"
            "proto-redir = \"=https\"\n"
            "connect-timeout = 20\n"
            "retry = 2\n"
            "max-filesize = " + std::to_string(maxAllowed) + "\n";

        Fd inputFd;
        if (!createUnlinkedPrivateInput(curlCfg, inputFd)) {
            error = "Failed to create curl download config";
            return false;
        }

        auto onTick = [&] {
            if (!progress) return;
            struct stat st{};
            std::uint64_t current = 0;
            if (lstat(partPath.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
                current = std::min<std::uint64_t>(static_cast<std::uint64_t>(st.st_size), asset.size);
            progress(completedBytes + current, totalBytes, asset.name);
        };

        // Allow generous timeout for large model.bin (up to 30 minutes).
        const auto res = runSupervised({"curl", "-q", "-K", "-"},
                                       std::chrono::minutes(30),
                                       inputFd.value,
                                       64 * 1024,
                                       cancelFlag,
                                       onTick);
        if (!res.ok) {
            unlink(partPath.c_str());
            error = "Download failed for " + std::string(asset.name) + ": " + res.error;
            return false;
        }

        std::uint64_t actualBytes = 0;
        const std::string actualSha = sha256File(partPath, &actualBytes);
        if (actualBytes != asset.size || actualSha != asset.sha256) {
            unlink(partPath.c_str());
            error = "SHA-256 verification failed for " + std::string(asset.name) +
                    " (expected " + asset.sha256 + ", got " + actualSha + ")";
            return false;
        }

        chmod(partPath.c_str(), 0600);
        if (::rename(partPath.c_str(), finalPath.c_str()) != 0) {
            unlink(partPath.c_str());
            error = "Failed to commit downloaded model file: " + std::string(asset.name);
            return false;
        }

        completedBytes += asset.size;
        if (progress)
            progress(completedBytes, totalBytes, asset.name);
    }

    return true;
}

void releaseTranslateCache() {
#if defined(PLASMACAPTURE_HAVE_CTRANSLATE2) && PLASMACAPTURE_HAVE_CTRANSLATE2
    auto& cache = ct2Cache();
    std::lock_guard lock(cache.mutex);
    cache.translator.reset();
    cache.sp.reset();
    cache.loadedModelPath.clear();
#endif
}

} // namespace hyprcapture
