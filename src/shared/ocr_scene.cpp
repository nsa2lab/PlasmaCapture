#include "shared/ocr_scene.hpp"

#include "shared/ocr_refine.hpp"
#include "shared/process_environment.hpp"
#include "shared/supervised_process.hpp"
#include "shared/trusted_path.hpp"

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <openssl/evp.h>
#include <png.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#if defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) && PLASMACAPTURE_HAVE_ONNXRUNTIME
#include <onnxruntime_cxx_api.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <poll.h>
#include <setjmp.h>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace hyprcapture {
namespace {

struct Fd {
    int value = -1;
    ~Fd() { reset(); }
    void reset() {
        if (value >= 0) close(value);
        value = -1;
    }
};

struct SceneModelAsset {
    const char* localName;
    const char* repo;
    const char* commit;
    const char* remoteName;
    std::uint64_t size;
    const char* sha256;
};

constexpr const char* kSceneModelId = "pp-ocrv5-mobile-latin";

// Immutable 40-char commit-pinned and SHA-256-verified official PaddlePaddle PP-OCRv5
// mobile ONNX models: DBNet++ scene-text detector + Latin recognizer (full Turkish
// çğıöşüÇĞİÖŞÜ + English + European Latin + digits + punctuation).
constexpr std::array<SceneModelAsset, 4> kSceneAssets{{
    {
        "det.onnx",
        "PaddlePaddle/PP-OCRv5_mobile_det_onnx",
        "e6f4fa85f00e168c862bc462aebca69eef9b3d3d",
        "inference.onnx",
        4826518ULL,
        "a431985659dc921974177a95adcfbb90fd9e51989a5e04d70d0b75f597b6e61d",
    },
    {
        "det.yml",
        "PaddlePaddle/PP-OCRv5_mobile_det_onnx",
        "e6f4fa85f00e168c862bc462aebca69eef9b3d3d",
        "inference.yml",
        903ULL,
        "98069072e1b6b37d727fd9d9f11725faa46d6ea0de012f2ed26caea011c37699",
    },
    {
        "rec.onnx",
        "PaddlePaddle/latin_PP-OCRv5_mobile_rec_onnx",
        "89d3a50e2c27e2e7cceeab0e944c25c807d5db4f",
        "inference.onnx",
        8042023ULL,
        "7888113072263cb471b93f66dd5e2ad70548dc526fa1ace760d0d973dd121498",
    },
    {
        "rec.yml",
        "PaddlePaddle/latin_PP-OCRv5_mobile_rec_onnx",
        "89d3a50e2c27e2e7cceeab0e944c25c807d5db4f",
        "inference.yml",
        6817ULL,
        "0bbe984570f597af3638e50bdf2e8276f3ab26a61966096538b3b0d1849f5c84",
    },
}};

constexpr std::uint64_t totalSceneAssetBytes() {
    std::uint64_t sum = 0;
    for (const auto& a : kSceneAssets) sum += a.size;
    return sum;
}

constexpr std::uint64_t kMaxPngFileBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int kMaxImageDim = 16384;
constexpr std::uint64_t kMaxImagePixels = 64ULL * 1024ULL * 1024ULL;

// --- Pure libpng decode/encode helpers (setjmp isolated from C++ destructors) ---

struct PngDecodeBuffer {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
    std::vector<png_bytep> rows;
    bool hasAlpha = false;
};

bool libpngReadImpl(FILE* fp, PngDecodeBuffer* out) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }
    png_init_io(png, fp);
    png_read_info(png, info);

    const png_uint_32 w = png_get_image_width(png, info);
    const png_uint_32 h = png_get_image_height(png, info);
    const int colorType = png_get_color_type(png, info);
    const int bitDepth = png_get_bit_depth(png, info);

    if (w == 0 || h == 0 || w > static_cast<png_uint_32>(kMaxImageDim) ||
        h > static_cast<png_uint_32>(kMaxImageDim) ||
        static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) > kMaxImagePixels) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    const bool hasAlpha = (colorType & PNG_COLOR_MASK_ALPHA) != 0 || png_get_valid(png, info, PNG_INFO_tRNS) != 0;
    if (!hasAlpha) png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    png_read_update_info(png, info);

    out->width = static_cast<int>(w);
    out->height = static_cast<int>(h);
    out->hasAlpha = hasAlpha;
    out->rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4ULL);
    out->rows.resize(static_cast<std::size_t>(h));
    for (png_uint_32 y = 0; y < h; ++y)
        out->rows[y] = out->rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4ULL;

    png_read_image(png, out->rows.data());
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);
    return true;
}

bool libpngWriteImpl(FILE* fp, int width, int height, int channels,
                     const std::uint8_t* data, std::size_t stride,
                     std::vector<std::uint8_t>* rowBuf) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return false;
    }
    png_init_io(png, fp);
    png_set_compression_level(png, 1); // Fast temporary PNG encoding
    const int colorType = (channels == 1) ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_RGB;
    png_set_IHDR(png, info, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height),
                 8, colorType, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    if (channels == 1) {
        for (int y = 0; y < height; ++y)
            png_write_row(png, const_cast<png_bytep>(data + static_cast<std::size_t>(y) * stride));
    } else {
        rowBuf->resize(static_cast<std::size_t>(width) * 3ULL);
        for (int y = 0; y < height; ++y) {
            const std::uint8_t* src = data + static_cast<std::size_t>(y) * stride;
            std::uint8_t* dst = rowBuf->data();
            for (int x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 3 + 2]; // R
                dst[x * 3 + 1] = src[x * 3 + 1]; // G
                dst[x * 3 + 2] = src[x * 3 + 0]; // B
            }
            png_write_row(png, dst);
        }
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return true;
}

// --- Security & Download helpers ---

std::string sha256FileHex(const std::filesystem::path& path, std::uint64_t* outSize = nullptr) {
    Fd fd{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0)
        return {};
    if (outSize) *outSize = static_cast<std::uint64_t>(st.st_size);

    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return {};
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
    }
    std::array<unsigned char, 65536> buf{};
    for (;;) {
        const auto n = read(fd.value, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            EVP_MD_CTX_free(ctx);
            return {};
        }
        if (n == 0) break;
        if (EVP_DigestUpdate(ctx, buf.data(), static_cast<std::size_t>(n)) != 1) {
            EVP_MD_CTX_free(ctx);
            return {};
        }
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLen = 0;
    if (EVP_DigestFinal_ex(ctx, digest, &digestLen) != 1 || digestLen != 32) {
        EVP_MD_CTX_free(ctx);
        return {};
    }
    EVP_MD_CTX_free(ctx);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (unsigned int i = 0; i < digestLen; ++i) {
        hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
        hex.push_back(kHex[digest[i] & 0xF]);
    }
    return hex;
}

bool fastStatCheckAssets(const std::filesystem::path& dir) {
    if (dir.empty()) return false;
    const uid_t me = geteuid();
    for (const auto& a : kSceneAssets) {
        const auto p = dir / a.localName;
        struct stat st{};
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != me ||
            static_cast<std::uint64_t>(st.st_size) != a.size) {
            return false;
        }
    }
    return true;
}

bool verifyAllAssetsSha256(const std::filesystem::path& dir, std::string& error) {
    if (dir.empty()) {
        error = "Cannot determine scene-text OCR model directory";
        return false;
    }
    const uid_t me = geteuid();
    for (const auto& a : kSceneAssets) {
        const auto p = dir / a.localName;
        struct stat st{};
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != me) {
            error = std::string("Scene-text OCR model file missing or unsafe: ") + a.localName;
            return false;
        }
        std::uint64_t fsize = 0;
        const std::string got = sha256FileHex(p, &fsize);
        if (fsize != a.size || got != a.sha256) {
            error = std::string("SHA-256 verification failed for scene-text OCR asset: ") + a.localName +
                    ". Re-run: plasmacapture-ocr install-model";
            return false;
        }
    }
    return true;
}

std::vector<std::string> trustedSearchDirs() {
    std::vector<std::string> dirs;
    const auto add = [&](std::string_view directory) {
        if (directory.empty() || directory.front() != '/') return;
        std::error_code ec;
        const auto canonical = std::filesystem::canonical(directory, ec);
        if (!ec && security::parentChainTrusted(canonical / "program")) {
            const auto str = canonical.string();
            if (std::ranges::find(dirs, str) == dirs.end()) dirs.push_back(str);
        }
    };
    if (const char* path = std::getenv("PATH")) {
        std::string_view remaining(path);
        while (!remaining.empty()) {
            const auto end = remaining.find(':');
            add(remaining.substr(0, end));
            if (end == std::string_view::npos) break;
            remaining.remove_prefix(end + 1);
        }
    }
#ifdef HYPRCAPTURE_TRUSTED_BIN_DIRS
    std::string_view extra(HYPRCAPTURE_TRUSTED_BIN_DIRS);
    while (!extra.empty()) {
        const auto end = extra.find(':');
        add(extra.substr(0, end));
        if (end == std::string_view::npos) break;
        extra.remove_prefix(end + 1);
    }
#endif
    for (const auto* dir : {"/run/current-system/sw/bin", "/nix/var/nix/profiles/default/bin",
                            "/usr/local/bin", "/usr/bin", "/bin"})
        add(dir);
    return dirs;
}

std::string findTrustedProgram(const std::string& program) {
    if (program.find('/') != std::string::npos)
        return security::trustedExecutablePath(program).value_or("");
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
        if (desktopEnvironmentNameAllowed(name)) env.emplace_back(value);
    }
    std::string path = "PATH=";
    for (const auto& dir : trustedSearchDirs()) {
        if (path.size() > 5) path += ':';
        path += dir;
    }
    env.push_back(std::move(path));
    return env;
}

bool makePipeAbove3(Fd& reader, Fd& writer) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
    reader.value = fcntl(fds[0], F_DUPFD_CLOEXEC, 4);
    writer.value = fcntl(fds[1], F_DUPFD_CLOEXEC, 4);
    close(fds[0]);
    close(fds[1]);
    return reader.value >= 0 && writer.value >= 0;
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

bool createUnlinkedPrivateInput(std::string_view contents, Fd& outFd) {
    std::string base = "/tmp";
    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
        struct stat st{};
        if (*runtime == '/' && lstat(runtime, &st) == 0 && S_ISDIR(st.st_mode) &&
            st.st_uid == geteuid() && !(st.st_mode & 0077)) {
            base = runtime;
        }
    }
    std::string tmpl = base + "/plasmacapture-ocr-dl-XXXXXX";
    const int raw = mkostemp(tmpl.data(), O_CLOEXEC);
    if (raw < 0) return false;
    unlink(tmpl.c_str());
    fchmod(raw, 0600);
    Fd tmp{raw};
    if (!writeAll(tmp.value, contents) || lseek(tmp.value, 0, SEEK_SET) != 0)
        return false;
    const int dupFd = fcntl(tmp.value, F_DUPFD_CLOEXEC, 4);
    if (dupFd < 0) return false;
    outFd.value = dupFd;
    return true;
}

std::string curlQuote(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') out.push_back('\\');
        if (c == '\r' || c == '\n' || c == '\0') continue;
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool ensurePrivateDirTree(const std::filesystem::path& dir, std::string& error) {
    if (dir.empty()) {
        error = "Cannot determine $XDG_DATA_HOME or $HOME for scene-text OCR models";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = "Failed to create scene-text OCR model directory: " + ec.message();
        return false;
    }
    chmod(dir.c_str(), 0700);
    if (!dir.parent_path().empty()) chmod(dir.parent_path().c_str(), 0700);
    return true;
}

bool downloadVerifiedFile(const std::string& url,
                          const std::filesystem::path& dest,
                          std::uint64_t expectedSize,
                          std::string_view expectedSha256,
                          std::uint64_t priorBytes,
                          std::uint64_t totalBytes,
                          std::string_view label,
                          const SceneOcrInstallProgress& progress,
                          const std::atomic_bool* cancelFlag,
                          std::string& error) {
    const std::string curlExe = findTrustedProgram("curl");
    const std::string shExe = findTrustedProgram("sh");
    if (curlExe.empty() || shExe.empty()) {
        error = "Trusted curl/sh not found for downloading PP-OCRv5 models";
        return false;
    }

    const auto partPath = dest.parent_path() / ("." + dest.filename().string() + ".part." + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::remove(partPath, ec);

    std::string cfg =
        "url = " + curlQuote(url) + "\n"
        "output = " + curlQuote(partPath.string()) + "\n"
        "location\n"
        "fail\n"
        "silent\n"
        "show-error\n"
        "globoff\n"
        "proto = \"=https\"\n"
        "proto-redir = \"=https\"\n"
        "connect-timeout = 15\n"
        "max-time = 300\n"
        "max-filesize = " + std::to_string(expectedSize + 4096ULL) + "\n";

    Fd inputFd;
    if (!createUnlinkedPrivateInput(cfg, inputFd)) {
        error = "Failed to prepare secure curl download configuration";
        return false;
    }

    Fd outRead, outWrite, errRead, errWrite;
    if (!makePipeAbove3(outRead, outWrite) || !makePipeAbove3(errRead, errWrite)) {
        error = "Pipe creation failed during model download";
        return false;
    }
    if (fcntl(outRead.value, F_SETFL, O_NONBLOCK) < 0 || fcntl(errRead.value, F_SETFL, O_NONBLOCK) < 0) {
        error = "Nonblocking pipe setup failed";
        return false;
    }

    auto env = sanitizedChildEnvironment();
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (!err) err = posix_spawn_file_actions_adddup2(&actions, outWrite.value, STDOUT_FILENO);
    if (!err) err = posix_spawn_file_actions_adddup2(&actions, errWrite.value, STDERR_FILENO);
    if (!err) err = posix_spawn_file_actions_adddup2(&actions, inputFd.value, STDIN_FILENO);

    SupervisedProcess proc;
    if (!err) {
        std::vector<std::string> args = {curlExe, "-q", "-K", "-"};
        proc = spawnSupervisedProcess(shExe, args, envp.data(), actions, true);
    }
    posix_spawn_file_actions_destroy(&actions);
    if (err || proc.spawnError) {
        error = "Failed to spawn curl: " + std::string(std::strerror(err ? err : proc.spawnError));
        return false;
    }
    outWrite.reset();
    errWrite.reset();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(320);
    std::string stderrText;
    bool statusClosed = false;
    bool cancelled = false;
    bool timedOut = false;

    while (outRead.value >= 0 || errRead.value >= 0 || !statusClosed) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            cancelled = true;
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            timedOut = true;
            break;
        }
        pollfd fds[] = {
            {outRead.value, POLLIN, 0},
            {errRead.value, POLLIN, 0},
            {statusClosed ? -1 : proc.statusFd, 0, 0},
        };
        const int ready = poll(fds, 3, static_cast<int>(std::min<std::int64_t>(remaining, 150)));
        if (ready < 0 && errno != EINTR) break;
        if (ready > 0) {
            if (fds[2].revents & POLLHUP) statusClosed = true;
            for (int i = 0; i < 2; ++i) {
                auto& fd = (i == 0) ? outRead : errRead;
                if (fd.value < 0 || !fds[i].revents) continue;
                std::array<char, 4096> buf{};
                const auto n = read(fd.value, buf.data(), buf.size());
                if (n > 0) {
                    if (i == 1 && stderrText.size() < 4096)
                        stderrText.append(buf.data(), std::min<std::size_t>(static_cast<std::size_t>(n), 4096 - stderrText.size()));
                } else if (n == 0) {
                    fd.reset();
                } else if (errno != EAGAIN && errno != EINTR) {
                    fd.reset();
                }
            }
        }
        if (progress) {
            struct stat st{};
            std::uint64_t cur = 0;
            if (lstat(partPath.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
                cur = std::min<std::uint64_t>(static_cast<std::uint64_t>(st.st_size), expectedSize);
            progress(priorBytes + cur, totalBytes, label);
        }
    }

    if (cancelled || timedOut) kill(-proc.pid, SIGKILL);
    const auto exitStatus = waitSupervisedProcess(proc);

    if (cancelled) {
        std::filesystem::remove(partPath, ec);
        error = "Scene-text OCR model download cancelled";
        return false;
    }
    if (timedOut) {
        std::filesystem::remove(partPath, ec);
        error = "Scene-text OCR model download timed out";
        return false;
    }
    if (!exitStatus || *exitStatus != 0) {
        std::filesystem::remove(partPath, ec);
        while (!stderrText.empty() && (stderrText.back() == '\n' || stderrText.back() == '\r'))
            stderrText.pop_back();
        error = "Download failed for " + std::string(label) +
                (stderrText.empty() ? "" : (": " + stderrText));
        return false;
    }

    std::uint64_t actualSize = 0;
    const std::string actualSha = sha256FileHex(partPath, &actualSize);
    if (actualSize != expectedSize || actualSha != expectedSha256) {
        std::filesystem::remove(partPath, ec);
        error = "Integrity check failed for " + std::string(label) +
                " (expected sha256=" + std::string(expectedSha256) +
                ", got " + (actualSha.empty() ? "unreadable" : actualSha) + ")";
        return false;
    }

    chmod(partPath.c_str(), 0600);
    std::filesystem::rename(partPath, dest, ec);
    if (ec) {
        std::filesystem::remove(partPath, ec);
        error = "Failed to install " + std::string(label) + ": " + ec.message();
        return false;
    }
    chmod(dest.c_str(), 0600);
    if (progress) progress(priorBytes + expectedSize, totalBytes, label);
    return true;
}

#if defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) && PLASMACAPTURE_HAVE_ONNXRUNTIME

// --- YAML character_dict parser for PaddlePaddle PP-OCRv5 rec.yml ---

bool parseCharacterDictYaml(const std::filesystem::path& ymlPath, std::vector<std::string>& outChars, std::string& error) {
    std::ifstream in(ymlPath, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        error = "Could not open PP-OCRv5 dictionary file: " + ymlPath.string();
        return false;
    }
    outChars.clear();
    bool inDict = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!inDict) {
            std::string trimmed = line;
            while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
            while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
            if (trimmed == "character_dict:") inDict = true;
            continue;
        }
        if (line.starts_with("  - ")) {
            std::string val = line.substr(4);
            if (val.size() >= 2 && val.front() == '\'' && val.back() == '\'') {
                std::string inner = val.substr(1, val.size() - 2);
                std::string unescaped;
                unescaped.reserve(inner.size());
                for (std::size_t i = 0; i < inner.size(); ++i) {
                    if (inner[i] == '\'' && i + 1 < inner.size() && inner[i + 1] == '\'') {
                        unescaped.push_back('\'');
                        ++i;
                    } else {
                        unescaped.push_back(inner[i]);
                    }
                }
                outChars.push_back(std::move(unescaped));
            } else if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                std::string inner = val.substr(1, val.size() - 2);
                std::string unescaped;
                unescaped.reserve(inner.size());
                for (std::size_t i = 0; i < inner.size(); ++i) {
                    if (inner[i] == '\\' && i + 1 < inner.size()) {
                        const char nxt = inner[++i];
                        if (nxt == 'n') unescaped.push_back('\n');
                        else if (nxt == 't') unescaped.push_back('\t');
                        else unescaped.push_back(nxt);
                    } else {
                        unescaped.push_back(inner[i]);
                    }
                }
                outChars.push_back(std::move(unescaped));
            } else {
                outChars.push_back(std::move(val));
            }
        } else if (!line.empty() && line.front() != ' ') {
            break;
        }
    }
    if (outChars.empty()) {
        error = "PP-OCRv5 dictionary file contained no character_dict entries";
        return false;
    }
    return true;
}

// --- Cached ONNX Runtime sessions ---

struct LoadedSceneEngine {
    std::unique_ptr<Ort::Session> detSession;
    std::unique_ptr<Ort::Session> recSession;
    std::string detInputName;
    std::string detOutputName;
    std::string recInputName;
    std::string recOutputName;
    std::vector<std::string> recVocab; // index 0 = "" (CTC blank), 1..N = dict, N+1 = " "
    std::filesystem::path modelDir;
    std::filesystem::file_time_type detMtime{};
    std::filesystem::file_time_type recMtime{};
};

std::mutex g_sceneMutex;
std::unique_ptr<Ort::Env> g_ortEnv;
std::shared_ptr<LoadedSceneEngine> g_loadedEngine;

std::shared_ptr<LoadedSceneEngine> loadOrGetSceneEngine(std::string& error) {
    const auto dir = defaultSceneOcrModelDir();
    if (!fastStatCheckAssets(dir)) {
        error = "Scene-text OCR model is not installed. Run: plasmacapture-ocr install-model";
        return {};
    }

    std::error_code ec;
    const auto detPath = dir / "det.onnx";
    const auto recPath = dir / "rec.onnx";
    const auto recYmlPath = dir / "rec.yml";
    const auto detMtime = std::filesystem::last_write_time(detPath, ec);
    const auto recMtime = std::filesystem::last_write_time(recPath, ec);

    {
        std::lock_guard lock(g_sceneMutex);
        if (g_loadedEngine && g_loadedEngine->modelDir == dir &&
            g_loadedEngine->detMtime == detMtime && g_loadedEngine->recMtime == recMtime) {
            return g_loadedEngine;
        }
    }

    // Verify full SHA-256 of all 4 immutable assets before loading ONNX graphs.
    if (!verifyAllAssetsSha256(dir, error))
        return {};

    std::vector<std::string> rawDict;
    if (!parseCharacterDictYaml(recYmlPath, rawDict, error))
        return {};

    try {
        std::lock_guard lock(g_sceneMutex);
        if (g_loadedEngine && g_loadedEngine->modelDir == dir &&
            g_loadedEngine->detMtime == detMtime && g_loadedEngine->recMtime == recMtime) {
            return g_loadedEngine;
        }

        if (!g_ortEnv) {
            g_ortEnv = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "plasmacapture-scene-ocr");
        }

        Ort::SessionOptions opts;
        const unsigned hw = std::thread::hardware_concurrency();
        const int intraThreads = std::clamp<int>(static_cast<int>(hw / 2), 2, 4);
        opts.SetIntraOpNumThreads(intraThreads);
        opts.SetInterOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        auto engine = std::make_shared<LoadedSceneEngine>();
        engine->detSession = std::make_unique<Ort::Session>(*g_ortEnv, detPath.c_str(), opts);
        engine->recSession = std::make_unique<Ort::Session>(*g_ortEnv, recPath.c_str(), opts);

        Ort::AllocatorWithDefaultOptions alloc;
        engine->detInputName = engine->detSession->GetInputNameAllocated(0, alloc).get();
        engine->detOutputName = engine->detSession->GetOutputNameAllocated(0, alloc).get();
        engine->recInputName = engine->recSession->GetInputNameAllocated(0, alloc).get();
        engine->recOutputName = engine->recSession->GetOutputNameAllocated(0, alloc).get();

        // Build CTC vocabulary: index 0 = blank, 1..N = character_dict, N+1 = space.
        engine->recVocab.clear();
        engine->recVocab.reserve(rawDict.size() + 2);
        engine->recVocab.emplace_back(""); // CTC blank
        for (auto& ch : rawDict) engine->recVocab.push_back(std::move(ch));
        engine->recVocab.emplace_back(" "); // PaddleOCR use_space_char=True trailing space

        engine->modelDir = dir;
        engine->detMtime = detMtime;
        engine->recMtime = recMtime;
        g_loadedEngine = engine;
        return engine;
    } catch (const std::exception& e) {
        error = std::string("ONNX Runtime initialization failed: ") + e.what();
        return {};
    }
}

// --- Geometry helpers for DBNet++ quads and projective word mapping ---

struct DetQuad {
    std::array<OcrPoint, 4> pts; // Clockwise [TL, TR, BR, BL]
    double minX = 0, minY = 0, maxX = 0, maxY = 0;
    double centerY = 0, height = 0;
    float score = 0;
};

double dist2D(OcrPoint a, OcrPoint b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

double signedQuadArea2(const std::array<OcrPoint, 4>& p) {
    double a = 0;
    for (int i = 0; i < 4; ++i) {
        const auto& u = p[i];
        const auto& v = p[(i + 1) % 4];
        a += u.x * v.y - v.x * u.y;
    }
    return a;
}

bool canonicalizeQuad(std::array<OcrPoint, 4>& p, int imgW, int imgH) {
    for (auto& pt : p) {
        if (!std::isfinite(pt.x) || !std::isfinite(pt.y)) return false;
        pt.x = std::clamp(pt.x, 0.0, static_cast<double>(imgW));
        pt.y = std::clamp(pt.y, 0.0, static_cast<double>(imgH));
    }

    // Ensure clockwise order in image coordinates (y downwards -> positive shoelace area).
    double area2 = signedQuadArea2(p);
    if (std::abs(area2) < 4.0) return false;
    if (area2 < 0.0) {
        std::reverse(p.begin(), p.end());
        area2 = -area2;
    }

    // Identify the top reading edge [0]->[1]:
    // Edges (0->1) and (2->3) are one parallel pair; (1->2) and (3->0) are the other.
    const double len02 = 0.5 * (dist2D(p[0], p[1]) + dist2D(p[2], p[3]));
    const double len13 = 0.5 * (dist2D(p[1], p[2]) + dist2D(p[3], p[0]));
    if (std::min(len02, len13) < 3.0 || std::max(len02, len13) < 4.0) return false;

    const int pairA = (len02 >= len13) ? 0 : 1;
    const int pairB = pairA + 2;

    // Check if the long pair is predominantly vertical (steeply vertical text, |dy| > 2 * |dx|).
    const double longDx = std::abs(p[(pairA + 1) % 4].x - p[pairA].x);
    const double longDy = std::abs(p[(pairA + 1) % 4].y - p[pairA].y);
    const bool steeplyVertical = (std::max(len02, len13) >= 1.5 * std::min(len02, len13)) && (longDy > 2.0 * longDx);

    int topEdgeStart = 0;
    if (!steeplyVertical) {
        // Horizontal or moderately tilted text: pick the long edge going left-to-right (dx > 0).
        const double dxA = p[(pairA + 1) % 4].x - p[pairA].x;
        const double dxB = p[(pairB + 1) % 4].x - p[pairB].x;
        if (dxA > dxB) topEdgeStart = pairA;
        else if (dxB > dxA) topEdgeStart = pairB;
        else {
            const double yA = p[pairA].y + p[(pairA + 1) % 4].y;
            const double yB = p[pairB].y + p[(pairB + 1) % 4].y;
            topEdgeStart = (yA <= yB) ? pairA : pairB;
        }
    } else {
        // Vertical text: pick the short edge at the top (smallest mean y, going left-to-right).
        const int shortA = 1 - pairA;
        const int shortB = shortA + 2;
        const double yA = p[shortA].y + p[(shortA + 1) % 4].y;
        const double yB = p[shortB].y + p[(shortB + 1) % 4].y;
        topEdgeStart = (yA <= yB) ? shortA : shortB;
    }

    if (topEdgeStart != 0)
        std::rotate(p.begin(), p.begin() + topEdgeStart, p.end());

    // Final convexity & positive area sanity check.
    for (int i = 0; i < 4; ++i) {
        const auto a = p[i], b = p[(i + 1) % 4], c = p[(i + 2) % 4];
        const double cross = (b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x);
        if (cross < 1e-4) {
            // Fall back to tight axis-aligned box if clipping against image edge collapsed a corner.
            double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
            for (const auto& pt : p) {
                x0 = std::min(x0, pt.x); y0 = std::min(y0, pt.y);
                x1 = std::max(x1, pt.x); y1 = std::max(y1, pt.y);
            }
            if (x1 - x0 < 3.0 || y1 - y0 < 3.0) return false;
            p = {{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}};
            break;
        }
    }
    return true;
}

struct QuadProjective {
    std::array<double, 9> m{};
    bool valid = false;

    explicit QuadProjective(const std::array<OcrPoint, 4>& p) {
        const double dx = p[0].x - p[1].x + p[2].x - p[3].x;
        const double dy = p[0].y - p[1].y + p[2].y - p[3].y;
        const double ax = p[1].x - p[2].x, bx = p[3].x - p[2].x;
        const double ay = p[1].y - p[2].y, by = p[3].y - p[2].y;
        const double det = ax * by - bx * ay;
        if (!std::isfinite(det) || std::abs(det) < 1e-9) return;
        const double g = (dx * by - bx * dy) / det;
        const double h = (ax * dy - dx * ay) / det;
        m = {
            p[1].x - p[0].x + g * p[1].x, p[3].x - p[0].x + h * p[3].x, p[0].x,
            p[1].y - p[0].y + g * p[1].y, p[3].y - p[0].y + h * p[3].y, p[0].y,
            g, h, 1.0,
        };
        for (double v : m) {
            if (!std::isfinite(v)) return;
        }
        valid = true;
    }

    OcrPoint map(double u, double v) const {
        const double d = m[6] * u + m[7] * v + m[8];
        if (!std::isfinite(d) || std::abs(d) < 1e-9) return {m[2], m[5]};
        return {(m[0] * u + m[1] * v + m[2]) / d, (m[3] * u + m[4] * v + m[5]) / d};
    }
};

double contourAreaAbs(const std::vector<cv::Point>& pts) {
    if (pts.size() < 3) return 0.0;
    double area2 = 0.0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const auto& a = pts[i];
        const auto& b = pts[(i + 1) % pts.size()];
        area2 += static_cast<double>(a.x) * static_cast<double>(b.y) -
                 static_cast<double>(b.x) * static_cast<double>(a.y);
    }
    return 0.5 * std::abs(area2);
}

double contourPerimeterClosed(const std::vector<cv::Point>& pts) {
    if (pts.size() < 2) return 0.0;
    double perim = 0.0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const auto& a = pts[i];
        const auto& b = pts[(i + 1) % pts.size()];
        perim += std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
    }
    return perim;
}

std::vector<cv::Point2f> convexHull2D(const std::vector<cv::Point>& pts) {
    std::vector<cv::Point> sorted = pts;
    std::sort(sorted.begin(), sorted.end(), [](const cv::Point& a, const cv::Point& b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    if (sorted.size() <= 2) {
        std::vector<cv::Point2f> out;
        for (const auto& p : sorted) out.emplace_back(static_cast<float>(p.x), static_cast<float>(p.y));
        return out;
    }
    auto cross2 = [](const cv::Point& o, const cv::Point& a, const cv::Point& b) -> std::int64_t {
        return static_cast<std::int64_t>(a.x - o.x) * static_cast<std::int64_t>(b.y - o.y) -
               static_cast<std::int64_t>(a.y - o.y) * static_cast<std::int64_t>(b.x - o.x);
    };
    std::vector<cv::Point> hull;
    hull.reserve(sorted.size() * 2);
    for (const auto& p : sorted) {
        while (hull.size() >= 2 && cross2(hull[hull.size() - 2], hull.back(), p) <= 0) hull.pop_back();
        hull.push_back(p);
    }
    const std::size_t lowerSize = hull.size() + 1;
    for (std::size_t i = sorted.size(); i-- > 0;) {
        const auto& p = sorted[i];
        while (hull.size() >= lowerSize && cross2(hull[hull.size() - 2], hull.back(), p) <= 0) hull.pop_back();
        hull.push_back(p);
    }
    hull.pop_back();
    std::vector<cv::Point2f> out;
    out.reserve(hull.size());
    for (const auto& p : hull) out.emplace_back(static_cast<float>(p.x), static_cast<float>(p.y));
    return out;
}

struct MinRect2D {
    std::array<cv::Point2f, 4> corners{};
    double width = 0.0;
    double height = 0.0;
    double ux = 1.0, uy = 0.0; // unit axis along width
    double vx = 0.0, vy = 1.0; // unit axis along height
    double cx = 0.0, cy = 0.0;
};

MinRect2D minAreaRect2D(const std::vector<cv::Point>& contour) {
    MinRect2D best;
    const auto hull = convexHull2D(contour);
    if (hull.empty()) return best;
    if (hull.size() < 3) {
        float x0 = hull[0].x, x1 = hull[0].x, y0 = hull[0].y, y1 = hull[0].y;
        for (const auto& p : hull) {
            x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
        }
        best.width = std::max(0.0, static_cast<double>(x1 - x0));
        best.height = std::max(0.0, static_cast<double>(y1 - y0));
        best.cx = 0.5 * (x0 + x1);
        best.cy = 0.5 * (y0 + y1);
        best.corners = {cv::Point2f(x0, y0), cv::Point2f(x1, y0), cv::Point2f(x1, y1), cv::Point2f(x0, y1)};
        return best;
    }

    double bestArea = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const auto& a = hull[i];
        const auto& b = hull[(i + 1) % hull.size()];
        const double dx = static_cast<double>(b.x - a.x);
        const double dy = static_cast<double>(b.y - a.y);
        const double len = std::hypot(dx, dy);
        if (len < 1e-6) continue;
        const double ux = dx / len, uy = dy / len;
        const double vx = -uy, vy = ux;

        double minU = std::numeric_limits<double>::infinity(), maxU = -minU;
        double minV = std::numeric_limits<double>::infinity(), maxV = -minV;
        for (const auto& p : hull) {
            const double pu = p.x * ux + p.y * uy;
            const double pv = p.x * vx + p.y * vy;
            minU = std::min(minU, pu); maxU = std::max(maxU, pu);
            minV = std::min(minV, pv); maxV = std::max(maxV, pv);
        }
        const double w = maxU - minU;
        const double h = maxV - minV;
        const double area = w * h;
        if (area < bestArea) {
            bestArea = area;
            best.width = w;
            best.height = h;
            best.ux = ux; best.uy = uy;
            best.vx = vx; best.vy = vy;
            const double midU = 0.5 * (minU + maxU);
            const double midV = 0.5 * (minV + maxV);
            best.cx = midU * ux + midV * vx;
            best.cy = midU * uy + midV * vy;
        }
    }
    const double hw = 0.5 * best.width;
    const double hh = 0.5 * best.height;
    best.corners = {
        cv::Point2f(static_cast<float>(best.cx - hw * best.ux - hh * best.vx), static_cast<float>(best.cy - hw * best.uy - hh * best.vy)),
        cv::Point2f(static_cast<float>(best.cx + hw * best.ux - hh * best.vx), static_cast<float>(best.cy + hw * best.uy - hh * best.vy)),
        cv::Point2f(static_cast<float>(best.cx + hw * best.ux + hh * best.vx), static_cast<float>(best.cy + hw * best.uy + hh * best.vy)),
        cv::Point2f(static_cast<float>(best.cx - hw * best.ux + hh * best.vx), static_cast<float>(best.cy - hw * best.uy + hh * best.vy)),
    };
    return best;
}

float boxScoreFast(const cv::Mat& probMap, const std::vector<cv::Point>& contour) {
    const int h = probMap.rows;
    const int w = probMap.cols;
    int xmin = w - 1, xmax = 0, ymin = h - 1, ymax = 0;
    for (const auto& pt : contour) {
        xmin = std::min(xmin, pt.x);
        xmax = std::max(xmax, pt.x);
        ymin = std::min(ymin, pt.y);
        ymax = std::max(ymax, pt.y);
    }
    xmin = std::clamp(xmin, 0, w - 1);
    xmax = std::clamp(xmax, 0, w - 1);
    ymin = std::clamp(ymin, 0, h - 1);
    ymax = std::clamp(ymax, 0, h - 1);
    const int roiW = xmax - xmin + 1;
    const int roiH = ymax - ymin + 1;
    if (roiW <= 0 || roiH <= 0) return 0.0f;

    cv::Mat mask = cv::Mat::zeros(roiH, roiW, CV_8UC1);
    std::vector<cv::Point> shifted;
    shifted.reserve(contour.size());
    for (const auto& pt : contour)
        shifted.emplace_back(pt.x - xmin, pt.y - ymin);
    const std::vector<std::vector<cv::Point>> polys{shifted};
    cv::fillPoly(mask, polys, cv::Scalar(1));

    const cv::Mat roi = probMap(cv::Rect(xmin, ymin, roiW, roiH));
    return static_cast<float>(cv::mean(roi, mask)[0]);
}

std::vector<DetQuad> detectTextQuads(const LoadedSceneEngine& engine,
                                     const cv::Mat& bgrImg,
                                     std::stop_token stop) {
    if (stop.stop_requested()) return {};

    // Replicate a small border around the image so text touching crop edges isn't attenuated
    // by DBNet convolutional receptive field boundaries.
    constexpr int kBorderPad = 16;
    cv::Mat padded;
    cv::copyMakeBorder(bgrImg, padded, kBorderPad, kBorderPad, kBorderPad, kBorderPad, cv::BORDER_REPLICATE);

    const int paddedW = padded.cols;
    const int paddedH = padded.rows;
    const int maxDim = std::max(paddedW, paddedH);
    double scale = 1.0;
    constexpr int kMaxDetSide = 1280;
    constexpr int kMinDetTarget = 320;
    if (maxDim > kMaxDetSide) {
        scale = static_cast<double>(kMaxDetSide) / static_cast<double>(maxDim);
    } else if (maxDim < kMinDetTarget) {
        scale = std::min(2.0, static_cast<double>(kMinDetTarget) / static_cast<double>(maxDim));
    }

    const int detW = std::max(32, static_cast<int>(std::round(paddedW * scale / 32.0)) * 32);
    const int detH = std::max(32, static_cast<int>(std::round(paddedH * scale / 32.0)) * 32);
    const double ratioX = static_cast<double>(detW) / static_cast<double>(paddedW);
    const double ratioY = static_cast<double>(detH) / static_cast<double>(paddedH);

    cv::Mat resized;
    if (detW == paddedW && detH == paddedH) {
        resized = padded;
    } else {
        const int interp = (detW < paddedW || detH < paddedH) ? cv::INTER_AREA : cv::INTER_CUBIC;
        cv::resize(padded, resized, cv::Size(detW, detH), 0, 0, interp);
    }

    // PP-OCRv5 det.yml normalization: BGR, scale 1/255, mean [0.485, 0.456, 0.406], std [0.229, 0.224, 0.225], CHW.
    constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
    constexpr float kInvStd[3] = {1.0f / (255.0f * 0.229f), 1.0f / (255.0f * 0.224f), 1.0f / (255.0f * 0.225f)};
    constexpr float kMeanScaled[3] = {kMean[0] / 0.229f, kMean[1] / 0.224f, kMean[2] / 0.225f};

    const std::size_t plane = static_cast<std::size_t>(detW) * static_cast<std::size_t>(detH);
    std::vector<float> inputTensor(3ULL * plane);
    float* c0 = inputTensor.data();
    float* c1 = c0 + plane;
    float* c2 = c1 + plane;

    for (int y = 0; y < detH; ++y) {
        const std::uint8_t* row = resized.ptr<std::uint8_t>(y);
        const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(detW);
        for (int x = 0; x < detW; ++x) {
            const std::size_t idx = rowOff + static_cast<std::size_t>(x);
            c0[idx] = static_cast<float>(row[x * 3 + 0]) * kInvStd[0] - kMeanScaled[0];
            c1[idx] = static_cast<float>(row[x * 3 + 1]) * kInvStd[1] - kMeanScaled[1];
            c2[idx] = static_cast<float>(row[x * 3 + 2]) * kInvStd[2] - kMeanScaled[2];
        }
    }

    if (stop.stop_requested()) return {};

    const std::array<int64_t, 4> inShape{1, 3, detH, detW};
    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value inVal = Ort::Value::CreateTensor<float>(
        memInfo, inputTensor.data(), inputTensor.size(), inShape.data(), inShape.size());

    const char* inNames[] = {engine.detInputName.c_str()};
    const char* outNames[] = {engine.detOutputName.c_str()};
    auto outputs = engine.detSession->Run(Ort::RunOptions{nullptr}, inNames, &inVal, 1, outNames, 1);
    if (outputs.empty() || !outputs[0].IsTensor()) return {};

    const auto outInfo = outputs[0].GetTensorTypeAndShapeInfo();
    const auto outShape = outInfo.GetShape();
    if (outShape.size() != 4 || outShape[2] <= 0 || outShape[3] <= 0) return {};

    const int outH = static_cast<int>(outShape[2]);
    const int outW = static_cast<int>(outShape[3]);
    const float* probData = outputs[0].GetTensorData<float>();
    cv::Mat probMap(outH, outW, CV_32FC1, const_cast<float*>(probData));

    // Scale ratios from output probability map to padded image space.
    const double mapRatioX = static_cast<double>(outW) / static_cast<double>(paddedW);
    const double mapRatioY = static_cast<double>(outH) / static_cast<double>(paddedH);
    (void)ratioX;
    (void)ratioY;

    constexpr float kThresh = 0.30f;
    constexpr float kBoxThresh = 0.50f;
    constexpr float kUnclipRatio = 1.60f;
    constexpr float kMinSide = 3.0f;
    constexpr std::size_t kMaxCandidates = 1000;

    cv::Mat bitmap(outH, outW, CV_8UC1);
    for (int y = 0; y < outH; ++y) {
        const float* pr = probMap.ptr<float>(y);
        std::uint8_t* br = bitmap.ptr<std::uint8_t>(y);
        for (int x = 0; x < outW; ++x)
            br[x] = (pr[x] > kThresh) ? 255 : 0;
    }

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(bitmap, contours, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);

    std::vector<DetQuad> quads;
    const std::size_t count = std::min(contours.size(), kMaxCandidates);
    quads.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const auto& contour = contours[i];
        if (contour.size() < 3) continue;

        const MinRect2D rrect = minAreaRect2D(contour);
        const double shortSide = std::min(rrect.width, rrect.height);
        if (shortSide < static_cast<double>(kMinSide)) continue;

        const float score = boxScoreFast(probMap, contour);
        if (score < kBoxThresh) continue;

        // DBNet polygon unclip: expand shrunken kernel outward by d = area * unclip_ratio / perimeter.
        double area = contourAreaAbs(contour);
        double perim = contourPerimeterClosed(contour);
        if (area < 1.0 || perim < 1.0) {
            area = rrect.width * rrect.height;
            perim = 2.0 * (rrect.width + rrect.height);
        }
        const double dist = (perim > 1e-3) ? (area * static_cast<double>(kUnclipRatio) / perim) : 0.0;

        const double hw = 0.5 * rrect.width + dist;
        const double hh = 0.5 * rrect.height + dist;
        const std::array<cv::Point2f, 4> corners{{
            cv::Point2f(static_cast<float>(rrect.cx - hw * rrect.ux - hh * rrect.vx),
                        static_cast<float>(rrect.cy - hw * rrect.uy - hh * rrect.vy)),
            cv::Point2f(static_cast<float>(rrect.cx + hw * rrect.ux - hh * rrect.vx),
                        static_cast<float>(rrect.cy + hw * rrect.uy - hh * rrect.vy)),
            cv::Point2f(static_cast<float>(rrect.cx + hw * rrect.ux + hh * rrect.vx),
                        static_cast<float>(rrect.cy + hw * rrect.uy + hh * rrect.vy)),
            cv::Point2f(static_cast<float>(rrect.cx - hw * rrect.ux + hh * rrect.vx),
                        static_cast<float>(rrect.cy - hw * rrect.uy + hh * rrect.vy)),
        }};

        DetQuad dq;
        dq.score = score;
        for (int k = 0; k < 4; ++k) {
            dq.pts[k] = {
                static_cast<double>(corners[k].x) / mapRatioX - static_cast<double>(kBorderPad),
                static_cast<double>(corners[k].y) / mapRatioY - static_cast<double>(kBorderPad),
            };
        }
        if (!canonicalizeQuad(dq.pts, bgrImg.cols, bgrImg.rows)) continue;

        dq.minX = dq.pts[0].x; dq.maxX = dq.pts[0].x;
        dq.minY = dq.pts[0].y; dq.maxY = dq.pts[0].y;
        for (int k = 1; k < 4; ++k) {
            dq.minX = std::min(dq.minX, dq.pts[k].x);
            dq.maxX = std::max(dq.maxX, dq.pts[k].x);
            dq.minY = std::min(dq.minY, dq.pts[k].y);
            dq.maxY = std::max(dq.maxY, dq.pts[k].y);
        }
        dq.centerY = 0.5 * (dq.minY + dq.maxY);
        dq.height = std::max(1.0, dq.maxY - dq.minY);
        if ((dq.maxX - dq.minX) < 4.0 || (dq.maxY - dq.minY) < 4.0) continue;
        quads.push_back(dq);
    }

    // Strict weak ordering sort into visual rows (top-to-bottom, then left-to-right within each row).
    std::sort(quads.begin(), quads.end(), [](const DetQuad& a, const DetQuad& b) {
        if (a.centerY != b.centerY) return a.centerY < b.centerY;
        return a.minX < b.minX;
    });

    std::vector<DetQuad> ordered;
    ordered.reserve(quads.size());
    std::size_t idx = 0;
    while (idx < quads.size()) {
        std::size_t end = idx + 1;
        double rowCy = quads[idx].centerY;
        double rowH = quads[idx].height;
        while (end < quads.size()) {
            const double tol = 0.45 * std::min(rowH, quads[end].height);
            if (std::abs(quads[end].centerY - rowCy) <= std::max(4.0, tol)) {
                ++end;
            } else {
                break;
            }
        }
        std::sort(quads.begin() + static_cast<std::ptrdiff_t>(idx),
                  quads.begin() + static_cast<std::ptrdiff_t>(end),
                  [](const DetQuad& a, const DetQuad& b) { return a.minX < b.minX; });
        for (std::size_t j = idx; j < end; ++j) ordered.push_back(quads[j]);
        idx = end;
    }

    return ordered;
}

struct CropItem {
    std::size_t quadIndex = 0;
    cv::Mat cropBgr;
    bool rotatedVertical = false;
    int resizedW = 0;
};

struct DecodedChar {
    std::string utf8;
    int step = 0;
    float prob = 0.0f;
};

bool isAsciiOrUtf8Space(std::string_view s) {
    return s.empty() || s == " " || s == "\t";
}

void countUnicodeAlnumAndVisible(std::string_view s, int& alnumCount, int& visibleCount) {
    alnumCount = 0;
    visibleCount = 0;
    const auto len = static_cast<int32_t>(s.size());
    for (int32_t i = 0; i < len;) {
        UChar32 cp = 0;
        U8_NEXT(s.data(), i, len, cp);
        if (cp < 0 || u_isUWhiteSpace(cp)) continue;
        ++visibleCount;
        if (u_isalnum(cp)) ++alnumCount;
    }
}

void buildWordsFromSteps(const std::array<OcrPoint, 4>& quad,
                         bool rotatedVertical,
                         int validSteps,
                         const std::vector<DecodedChar>& chars,
                         OcrResult& outLine) {
    outLine.text.clear();
    outLine.words.clear();
    if (chars.empty() || validSteps <= 0) return;

    // Trim leading/trailing spaces and collapse consecutive spaces into single ' '.
    std::vector<DecodedChar> clean;
    clean.reserve(chars.size());
    for (const auto& dc : chars) {
        const bool sp = isAsciiOrUtf8Space(dc.utf8);
        if (sp) {
            if (clean.empty() || isAsciiOrUtf8Space(clean.back().utf8)) continue;
            clean.push_back({" ", dc.step, dc.prob});
        } else {
            clean.push_back(dc);
        }
    }
    while (!clean.empty() && isAsciiOrUtf8Space(clean.back().utf8)) clean.pop_back();
    if (clean.empty()) return;

    struct RawWord {
        std::string text;
        int firstStep = 0;
        int lastStep = 0;
        double confSum = 0.0;
        int count = 0;
    };
    std::vector<RawWord> rawWords;
    for (const auto& dc : clean) {
        outLine.text += dc.utf8;
        if (isAsciiOrUtf8Space(dc.utf8)) continue;
        if (rawWords.empty() || (&dc != &clean.front() && isAsciiOrUtf8Space((&dc - 1)->utf8))) {
            rawWords.push_back({dc.utf8, dc.step, dc.step, dc.prob, 1});
        } else {
            auto& rw = rawWords.back();
            rw.text += dc.utf8;
            rw.lastStep = dc.step;
            rw.confSum += dc.prob;
            ++rw.count;
        }
    }

    if (rawWords.empty()) return;

    // Project unit-square word intervals onto the quad.
    // For rotatedVertical crops (rotated 90° CCW during crop), horizontal crop axis u in [0,1]
    // corresponds to vertical quad axis: u=0 -> bottom (v=1), u=1 -> top (v=0) if rotated CCW!
    // Wait: cv::ROTATE_90_COUNTERCLOCKWISE maps (x_src, y_src) -> (x_dst = y_src, y_dst = W_src - 1 - x_src),
    // so x_dst (horizontal reading axis u in [0,1]) maps directly to y_src (v in [0,1] top-to-bottom)!
    const QuadProjective proj(quad);
    if (!proj.valid) return;

    const double invSteps = 1.0 / static_cast<double>(validSteps);
    std::vector<std::pair<double, double>> spans;
    spans.reserve(rawWords.size());
    for (const auto& rw : rawWords) {
        double u0 = std::clamp((static_cast<double>(rw.firstStep) - 0.15) * invSteps, 0.0, 1.0);
        double u1 = std::clamp((static_cast<double>(rw.lastStep) + 1.15) * invSteps, 0.0, 1.0);
        if (u1 - u0 < std::max(0.005, 0.6 * invSteps)) {
            const double mid = 0.5 * (u0 + u1);
            const double half = std::max(0.003, 0.35 * invSteps);
            u0 = std::clamp(mid - half, 0.0, 1.0);
            u1 = std::clamp(mid + half, 0.0, 1.0);
        }
        spans.emplace_back(u0, u1);
    }

    // Enforce strict non-overlapping monotonicity across word spans.
    for (std::size_t i = 1; i < spans.size(); ++i) {
        if (spans[i].first < spans[i - 1].second) {
            const double mid = 0.5 * (spans[i - 1].second + spans[i].first);
            spans[i - 1].second = std::max(spans[i - 1].first + 1e-4, mid);
            spans[i].first = std::min(spans[i].second - 1e-4, mid);
        }
        if (spans[i].second <= spans[i].first + 1e-4) {
            spans[i].second = std::min(1.0, spans[i].first + 1e-3);
        }
    }

    std::vector<OcrWord> words;
    words.reserve(rawWords.size());
    for (std::size_t i = 0; i < rawWords.size(); ++i) {
        const auto [u0, u1] = spans[i];
        OcrWord w;
        w.text = rawWords[i].text;
        w.conf = std::clamp(rawWords[i].confSum / static_cast<double>(std::max(1, rawWords[i].count)), 0.0, 1.0);
        if (!rotatedVertical) {
            w.poly = {proj.map(u0, 0.0), proj.map(u1, 0.0), proj.map(u1, 1.0), proj.map(u0, 1.0)};
        } else {
            w.poly = {proj.map(0.0, u0), proj.map(1.0, u0), proj.map(1.0, u1), proj.map(0.0, u1)};
        }
        // Verify positive clockwise area.
        double area2 = 0.0;
        for (int k = 0; k < 4; ++k) {
            const auto a = w.poly[k], b = w.poly[(k + 1) % 4];
            area2 += a.x * b.y - b.x * a.y;
        }
        if (area2 < 0.0) std::reverse(w.poly.begin() + 1, w.poly.end());
        if (std::abs(area2) > 1e-4) words.push_back(std::move(w));
    }

    if (words.size() == rawWords.size() && ocrWordRanges(outLine.text, words)) {
        outLine.words = std::move(words);
    }
}

void recognizeQuadsBatch(const LoadedSceneEngine& engine,
                         const cv::Mat& bgrImg,
                         const std::vector<DetQuad>& quads,
                         std::stop_token stop,
                         std::vector<OcrResult>& outResults) {
    if (quads.empty() || stop.stop_requested()) return;

    constexpr int kRecH = 48;
    constexpr int kMinBatchW = 160;
    constexpr int kMaxRecW = 3200;
    constexpr std::size_t kMaxBatch = 8;

    std::vector<CropItem> crops;
    crops.reserve(quads.size());

    for (std::size_t i = 0; i < quads.size(); ++i) {
        const auto& q = quads[i].pts;
        const double wTop = dist2D(q[0], q[1]);
        const double wBot = dist2D(q[3], q[2]);
        const double hLeft = dist2D(q[0], q[3]);
        const double hRight = dist2D(q[1], q[2]);
        const int dstW = std::clamp(static_cast<int>(std::round(std::max(wTop, wBot))), 4, 8192);
        const int dstH = std::clamp(static_cast<int>(std::round(std::max(hLeft, hRight))), 4, 8192);

        const QuadProjective proj(q);
        if (!proj.valid) continue;

        // Give the recognition crop a gentle vertical breathing margin (~9% top/bottom)
        // without changing the tight visual selection quad, so tall diacritics (İ, Ğ, Ö, Ü, Ç, Ş)
        // are never clipped at the top/bottom border of the 48px recognition strip.
        const bool isVertical = (static_cast<double>(dstH) / static_cast<double>(dstW) >= 1.5);
        constexpr double kPadFrac = 0.09;
        const double uMin = isVertical ? -kPadFrac : 0.0;
        const double uMax = isVertical ? (1.0 + kPadFrac) : 1.0;
        const double vMin = isVertical ? 0.0 : -kPadFrac;
        const double vMax = isVertical ? 1.0 : (1.0 + kPadFrac);
        const int cropW = std::clamp(static_cast<int>(std::round(dstW * (uMax - uMin))), 4, 8192);
        const int cropH = std::clamp(static_cast<int>(std::round(dstH * (vMax - vMin))), 4, 8192);

        const double su = (uMax - uMin) / static_cast<double>(std::max(1, cropW - 1));
        const double sv = (vMax - vMin) / static_cast<double>(std::max(1, cropH - 1));
        cv::Mat invM(3, 3, CV_64FC1);
        // Map (x, y) -> (u = uMin + x*su, v = vMin + y*sv) -> proj.map(u, v)
        invM.at<double>(0, 0) = proj.m[0] * su;
        invM.at<double>(0, 1) = proj.m[1] * sv;
        invM.at<double>(0, 2) = proj.m[0] * uMin + proj.m[1] * vMin + proj.m[2];
        invM.at<double>(1, 0) = proj.m[3] * su;
        invM.at<double>(1, 1) = proj.m[4] * sv;
        invM.at<double>(1, 2) = proj.m[3] * uMin + proj.m[4] * vMin + proj.m[5];
        invM.at<double>(2, 0) = proj.m[6] * su;
        invM.at<double>(2, 1) = proj.m[7] * sv;
        invM.at<double>(2, 2) = proj.m[6] * uMin + proj.m[7] * vMin + proj.m[8];

        cv::Mat warped;
        cv::warpPerspective(bgrImg, warped, invM, cv::Size(cropW, cropH),
                            cv::INTER_CUBIC | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);

        bool rotated = false;
        if (isVertical) {
            cv::rotate(warped, warped, cv::ROTATE_90_COUNTERCLOCKWISE);
            rotated = true;
        }

        const double aspect = static_cast<double>(warped.cols) / static_cast<double>(std::max(1, warped.rows));
        const int resizedW = std::clamp(static_cast<int>(std::ceil(static_cast<double>(kRecH) * aspect)), 4, kMaxRecW);

        crops.push_back({i, std::move(warped), rotated, resizedW});
    }

    // Group crops by similar resized width for efficient right-padded batching,
    // while storing recognized results back in original reading order.
    std::vector<std::size_t> order(crops.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return crops[a].resizedW < crops[b].resizedW;
    });

    std::vector<std::optional<OcrResult>> byQuad(quads.size());
    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const char* inNames[] = {engine.recInputName.c_str()};
    const char* outNames[] = {engine.recOutputName.c_str()};

    for (std::size_t start = 0; start < order.size(); start += kMaxBatch) {
        if (stop.stop_requested()) return;
        const std::size_t batchSize = std::min(kMaxBatch, order.size() - start);
        int batchMaxW = kMinBatchW;
        for (std::size_t b = 0; b < batchSize; ++b)
            batchMaxW = std::max(batchMaxW, crops[order[start + b]].resizedW);

        const std::size_t plane = static_cast<std::size_t>(kRecH) * static_cast<std::size_t>(batchMaxW);
        const std::size_t itemStride = 3ULL * plane;
        std::vector<float> batchTensor(batchSize * itemStride, 0.0f);

        for (std::size_t b = 0; b < batchSize; ++b) {
            const auto& item = crops[order[start + b]];
            cv::Mat resized;
            const int interp = (item.resizedW < item.cropBgr.cols || kRecH < item.cropBgr.rows)
                                   ? cv::INTER_AREA
                                   : cv::INTER_CUBIC;
            cv::resize(item.cropBgr, resized, cv::Size(item.resizedW, kRecH), 0, 0, interp);

            float* dstBase = batchTensor.data() + b * itemStride;
            float* c0 = dstBase;
            float* c1 = c0 + plane;
            float* c2 = c1 + plane;

            // PaddleOCR RecResizeImg normalization: (pixel / 255.0 - 0.5) / 0.5 = pixel / 127.5 - 1.0, BGR CHW.
            constexpr float kScale = 1.0f / 127.5f;
            for (int y = 0; y < kRecH; ++y) {
                const std::uint8_t* row = resized.ptr<std::uint8_t>(y);
                const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(batchMaxW);
                for (int x = 0; x < item.resizedW; ++x) {
                    const std::size_t idx = rowOff + static_cast<std::size_t>(x);
                    c0[idx] = static_cast<float>(row[x * 3 + 0]) * kScale - 1.0f;
                    c1[idx] = static_cast<float>(row[x * 3 + 1]) * kScale - 1.0f;
                    c2[idx] = static_cast<float>(row[x * 3 + 2]) * kScale - 1.0f;
                }
            }
        }

        const std::array<int64_t, 4> inShape{static_cast<int64_t>(batchSize), 3, kRecH, batchMaxW};
        Ort::Value inVal = Ort::Value::CreateTensor<float>(
            memInfo, batchTensor.data(), batchTensor.size(), inShape.data(), inShape.size());

        auto outputs = engine.recSession->Run(Ort::RunOptions{nullptr}, inNames, &inVal, 1, outNames, 1);
        if (outputs.empty() || !outputs[0].IsTensor()) continue;

        const auto outShape = outputs[0].GetTensorTypeAndShapeInfo().GetShape();
        if (outShape.size() != 3 || outShape[0] != static_cast<int64_t>(batchSize) ||
            outShape[1] <= 0 || outShape[2] <= 0) {
            continue;
        }

        const int steps = static_cast<int>(outShape[1]);
        const int numClasses = static_cast<int>(outShape[2]);
        const float* outData = outputs[0].GetTensorData<float>();

        for (std::size_t b = 0; b < batchSize; ++b) {
            const auto& item = crops[order[start + b]];
            const float* seq = outData + b * static_cast<std::size_t>(steps) * static_cast<std::size_t>(numClasses);
            const int validSteps = std::clamp(
                static_cast<int>(std::round(static_cast<double>(steps) *
                                            static_cast<double>(item.resizedW) / static_cast<double>(batchMaxW))),
                1, steps);

            std::vector<DecodedChar> decoded;
            decoded.reserve(static_cast<std::size_t>(validSteps));
            int prevIdx = -1;
            double probSum = 0.0;
            int probCount = 0;

            for (int t = 0; t < steps; ++t) {
                const float* row = seq + static_cast<std::size_t>(t) * static_cast<std::size_t>(numClasses);
                int bestIdx = 0;
                float bestVal = row[0];
                float minVal = row[0];
                for (int c = 1; c < numClasses; ++c) {
                    if (row[c] > bestVal) {
                        bestVal = row[c];
                        bestIdx = c;
                    }
                    if (row[c] < minVal) minVal = row[c];
                }

                // Compute probability whether model outputs post-softmax probabilities or raw logits.
                float prob = bestVal;
                if (bestVal > 1.001f || minVal < -0.001f) {
                    double expSum = 0.0;
                    for (int c = 0; c < numClasses; ++c)
                        expSum += std::exp(static_cast<double>(row[c] - bestVal));
                    prob = static_cast<float>(1.0 / std::max(1.0, expSum));
                }

                if (bestIdx != 0 && bestIdx != prevIdx) {
                    if (bestIdx < static_cast<int>(engine.recVocab.size())) {
                        const auto& tok = engine.recVocab[static_cast<std::size_t>(bestIdx)];
                        if (!tok.empty()) {
                            decoded.push_back({tok, std::min(t, validSteps - 1), prob});
                            if (!isAsciiOrUtf8Space(tok)) {
                                probSum += prob;
                                ++probCount;
                            }
                        }
                    }
                }
                prevIdx = bestIdx;
            }

            if (probCount == 0 || decoded.empty()) continue;
            const double meanConf = probSum / static_cast<double>(probCount);
            if (meanConf < 0.45) continue;

            OcrResult line;
            line.level = OcrLevel::Line;
            line.conf = std::clamp(meanConf, 0.0, 1.0);
            line.poly.assign(quads[item.quadIndex].pts.begin(), quads[item.quadIndex].pts.end());
            buildWordsFromSteps(quads[item.quadIndex].pts, item.rotatedVertical, validSteps, decoded, line);
            if (line.text.empty()) continue;
            // Discard pure-punctuation / symbol-only noise detections (zero Unicode letters/digits,
            // e.g. stray "-", ".", "_", "|", "/", "'", "—", "·" on textured photo edges) and tiny
            // single-glyph noise artifacts (< 120 px^2 without very high confidence).
            int alnumCount = 0;
            int visibleCount = 0;
            countUnicodeAlnumAndVisible(line.text, alnumCount, visibleCount);
            if (alnumCount == 0) continue;
            const double quadArea = 0.5 * std::abs(signedQuadArea2(quads[item.quadIndex].pts));
            if (visibleCount <= 1 && quadArea < 120.0 && meanConf < 0.88) continue;

            byQuad[item.quadIndex] = std::move(line);
        }
    }

    for (auto& maybeLine : byQuad) {
        if (maybeLine) outResults.push_back(std::move(*maybeLine));
    }
}

#endif // PLASMACAPTURE_HAVE_ONNXRUNTIME

} // namespace

namespace detail {

bool decodePngToBgr(const std::filesystem::path& png,
                    int& width,
                    int& height,
                    std::vector<std::uint8_t>& bgr,
                    std::string& error) {
    Fd fd{open(png.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode)) {
        error = "Could not open PNG image for OCR";
        return false;
    }
    if (st.st_size <= 8 || static_cast<std::uint64_t>(st.st_size) > kMaxPngFileBytes) {
        error = "PNG image is empty or exceeds 64 MiB safety limit";
        return false;
    }

    FILE* fp = fdopen(fd.value, "rb");
    if (!fp) {
        error = "Could not attach FILE stream to PNG descriptor";
        return false;
    }
    fd.value = -1; // Owned by fp now.

    PngDecodeBuffer buf;
    const bool ok = libpngReadImpl(fp, &buf);
    fclose(fp);
    if (!ok || buf.width <= 0 || buf.height <= 0) {
        error = "Failed to decode PNG image";
        return false;
    }

    width = buf.width;
    height = buf.height;
    const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    bgr.resize(pixels * 3ULL);

    // If the PNG contains transparency, choose a high-contrast compositing backdrop based on
    // opaque pixel luminance so white-on-transparent and dark-on-transparent text both stay crisp.
    std::uint8_t bgLevel = 255;
    if (buf.hasAlpha) {
        std::uint64_t lumSum = 0;
        std::uint64_t opaqueCount = 0;
        bool anyTransparent = false;
        const std::size_t step = std::max<std::size_t>(1, pixels / 4096);
        for (std::size_t i = 0; i < pixels; i += step) {
            const std::uint8_t a = buf.rgba[i * 4 + 3];
            if (a < 250) anyTransparent = true;
            if (a >= 128) {
                lumSum += (77U * buf.rgba[i * 4 + 0] + 150U * buf.rgba[i * 4 + 1] + 29U * buf.rgba[i * 4 + 2]) >> 8;
                ++opaqueCount;
            }
        }
        if (anyTransparent && opaqueCount > 0 && (lumSum / opaqueCount) > 150) {
            bgLevel = 16;
        }
    }

    for (std::size_t i = 0; i < pixels; ++i) {
        const std::uint8_t r = buf.rgba[i * 4 + 0];
        const std::uint8_t g = buf.rgba[i * 4 + 1];
        const std::uint8_t b = buf.rgba[i * 4 + 2];
        const std::uint8_t a = buf.rgba[i * 4 + 3];
        if (a == 255) {
            bgr[i * 3 + 0] = b;
            bgr[i * 3 + 1] = g;
            bgr[i * 3 + 2] = r;
        } else {
            const unsigned inv = 255U - a;
            bgr[i * 3 + 0] = static_cast<std::uint8_t>((b * a + bgLevel * inv + 127U) / 255U);
            bgr[i * 3 + 1] = static_cast<std::uint8_t>((g * a + bgLevel * inv + 127U) / 255U);
            bgr[i * 3 + 2] = static_cast<std::uint8_t>((r * a + bgLevel * inv + 127U) / 255U);
        }
    }
    return true;
}

bool encodePngFile(const std::filesystem::path& path,
                   int width,
                   int height,
                   int channels,
                   const std::uint8_t* data,
                   std::size_t stride,
                   std::string& error) {
    if (!data || width <= 0 || height <= 0 || (channels != 1 && channels != 3)) {
        error = "Invalid image parameters for PNG encoding";
        return false;
    }
    Fd fd{open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600)};
    if (fd.value < 0) {
        error = "Could not create temporary PNG file";
        return false;
    }
    FILE* fp = fdopen(fd.value, "wb");
    if (!fp) {
        error = "Could not attach FILE stream for PNG encoding";
        return false;
    }
    fd.value = -1;
    std::vector<std::uint8_t> rowBuf;
    const bool ok = libpngWriteImpl(fp, width, height, channels, data, stride, &rowBuf);
    fclose(fp);
    if (!ok) {
        error = "PNG encoding failed";
        return false;
    }
    return true;
}

} // namespace detail

std::filesystem::path defaultSceneOcrModelDir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/')
        return std::filesystem::path(xdg) / "plasmacapture" / "ocr" / "models" / "scene";
    if (const char* home = std::getenv("HOME"); home && home[0] == '/')
        return std::filesystem::path(home) / ".local" / "share" / "plasmacapture" / "ocr" / "models" / "scene";
    return {};
}

SceneOcrStatus querySceneOcrStatus() {
    SceneOcrStatus st;
    const auto dir = defaultSceneOcrModelDir();
    st.activeModel = kSceneModelId;
    st.modelPath = dir.string();
    st.downloadBytes = totalSceneAssetBytes();

#if defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) && PLASMACAPTURE_HAVE_ONNXRUNTIME
    st.compiled = true;
    st.canInstallModel = !dir.empty() && !findTrustedProgram("curl").empty();
    st.modelInstalled = fastStatCheckAssets(dir);
    st.available = st.modelInstalled;
    if (st.available) {
        st.detail = "Offline PP-OCRv5 scene-text engine ready (" + st.activeModel + ")";
    } else {
        st.detail = "PP-OCRv5 scene-text model not installed yet (run: plasmacapture-ocr install-model)";
    }
#else
    st.compiled = false;
    st.canInstallModel = false;
    st.modelInstalled = fastStatCheckAssets(dir);
    st.available = false;
    st.detail = "Built without ONNX Runtime support";
#endif
    return st;
}

bool installSceneOcrModel(std::string& error,
                          SceneOcrInstallProgress progress,
                          const std::atomic_bool* cancelFlag) {
#if !defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) || !PLASMACAPTURE_HAVE_ONNXRUNTIME
    (void)progress;
    (void)cancelFlag;
    error = "PlasmaCapture was built without ONNX Runtime support";
    return false;
#else
    const auto dir = defaultSceneOcrModelDir();
    if (!ensurePrivateDirTree(dir, error)) return false;

    const std::uint64_t totalBytes = totalSceneAssetBytes();
    std::uint64_t doneBytes = 0;

    for (const auto& a : kSceneAssets) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            error = "Scene-text OCR model download cancelled";
            return false;
        }
        const auto dest = dir / a.localName;
        std::uint64_t existingSize = 0;
        if (sha256FileHex(dest, &existingSize) == a.sha256 && existingSize == a.size) {
            doneBytes += a.size;
            if (progress) progress(doneBytes, totalBytes, a.localName);
            continue;
        }

        const std::string url = std::string("https://huggingface.co/") + a.repo +
                                "/resolve/" + a.commit + "/" + a.remoteName;
        if (!downloadVerifiedFile(url, dest, a.size, a.sha256, doneBytes, totalBytes,
                                  a.localName, progress, cancelFlag, error)) {
            return false;
        }
        doneBytes += a.size;
    }

    // Clear any stale cached session so the freshly verified model loads cleanly.
    releaseOcrCache();
    return true;
#endif
}

OcrResponse runSceneOcr(const std::filesystem::path& png,
                        const OcrConfig& config,
                        std::stop_token stop) {
    (void)config;
    if (stop.stop_requested()) return {{}, "OCR cancelled"};

#if !defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) || !PLASMACAPTURE_HAVE_ONNXRUNTIME
    (void)png;
    return {{}, "Scene-text OCR is unavailable (built without ONNX Runtime)"};
#else
    std::string error;
    auto engine = loadOrGetSceneEngine(error);
    if (!engine) return {{}, std::move(error)};
    if (stop.stop_requested()) return {{}, "OCR cancelled"};

    int width = 0, height = 0;
    std::vector<std::uint8_t> bgrData;
    if (!detail::decodePngToBgr(png, width, height, bgrData, error))
        return {{}, std::move(error)};
    if (stop.stop_requested()) return {{}, "OCR cancelled"};

    cv::Mat bgrImg(height, width, CV_8UC3, bgrData.data());

    try {
        std::vector<DetQuad> quads = detectTextQuads(*engine, bgrImg, stop);
        if (stop.stop_requested()) return {{}, "OCR cancelled"};

        OcrResponse response;
        recognizeQuadsBatch(*engine, bgrImg, quads, stop, response.results);
        if (stop.stop_requested()) return {{}, "OCR cancelled"};

        // Fallback for very tight single-line region crops where DBNet finds no interior kernel
        // because text fills almost the entire frame edge-to-edge.
        if (response.results.empty() && width >= 24 && height >= 12 && height <= 160 &&
            static_cast<double>(width) / static_cast<double>(height) >= 1.2) {
            DetQuad full;
            full.pts = {{{0.0, 0.0},
                         {static_cast<double>(width), 0.0},
                         {static_cast<double>(width), static_cast<double>(height)},
                         {0.0, static_cast<double>(height)}}};
            full.minX = 0.0; full.minY = 0.0;
            full.maxX = static_cast<double>(width);
            full.maxY = static_cast<double>(height);
            full.centerY = 0.5 * full.maxY;
            full.height = full.maxY;
            full.score = 1.0f;

            std::vector<OcrResult> fallbackResults;
            recognizeQuadsBatch(*engine, bgrImg, {full}, stop, fallbackResults);
            if (!fallbackResults.empty() && fallbackResults[0].conf.value_or(0.0) >= 0.70) {
                response.results = std::move(fallbackResults);
            }
        }

        return response;
    } catch (const std::exception& e) {
        return {{}, std::string("Scene-text OCR inference failed: ") + e.what()};
    }
#endif
}

void releaseOcrCache() {
#if defined(PLASMACAPTURE_HAVE_ONNXRUNTIME) && PLASMACAPTURE_HAVE_ONNXRUNTIME
    std::lock_guard lock(g_sceneMutex);
    g_loadedEngine.reset();
#endif
}

} // namespace hyprcapture
