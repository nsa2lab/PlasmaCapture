#include "plasma/config_store.hpp"
#include "shared/trusted_path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprcapture::plasma {
namespace {

constexpr std::string_view kLegacyDefaultConfigContent =
    "# PlasmaCapture configuration (KDE Plasma 6 port of HyprCapture)\n"
    "# Every HyprCapture option is supported as key = value.\n\n"
    "[General]\n"
    "default_mode = region\n"
    "fullscreen_scope = all\n"
    "overlay_scope = fix\n"
    "fusion_mode = true\n"
    "window_background = follow-system\n"
    "window_border = keep\n"
    "window_shadow = keep\n"
    "save = true\n"
    "clipboard = true\n"
    "show_thumbnail = true\n"
    "screenshot_notification = true\n"
    "notification_backend = system\n"
    "include_cursor = false\n"
    "remember_settings = false\n"
    "allow_quick = true\n"
    "language = auto\n"
    "save_dir = $XDG_PICTURES_DIR/Screenshots\n"
    "filename_template = Screenshot-%Y-%m-%d-%H%M%S.png\n\n"
    "[Recording]\n"
    "record_save_dir = $XDG_VIDEOS_DIR/Screenrecords\n"
    "record_filename_template = Recording-%Y-%m-%d-%H%M%S.mp4\n"
    "record_format = mp4\n"
    "record_transparent_format = webm\n"
    "record_fps = 30\n"
    "record_codec = auto\n"
    "record_preset = veryfast\n"
    "record_audio = off\n"
    "record_countdown_seconds = 0\n\n"
    "[Thumbnail]\n"
    "thumbnail_timeout_ms = 5000\n"
    "thumbnail_monitor = active\n"
    "thumbnail_position = bottom_right\n"
    "thumbnail_animation = true\n\n"
    "[OCR]\n"
    "# ocr_mode: off, capture, text_layer, both\n"
    "ocr_mode = off\n"
    "ocr_engine = tesseract\n"
    "ocr_languages = eng+tur\n"
    "ocr_timeout = 30\n";

std::string trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
        sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
        sv.remove_suffix(1);
    return std::string(sv);
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string unquote(std::string s) {
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')))
        return s.substr(1, s.size() - 2);
    return s;
}

bool parseBool(std::string_view v, bool fallback) {
    const auto s = lower(trim(v));
    if (s == "1" || s == "true" || s == "yes" || s == "on")
        return true;
    if (s == "0" || s == "false" || s == "no" || s == "off")
        return false;
    return fallback;
}

std::int64_t parseInt(std::string_view v, std::int64_t fallback) {
    try {
        std::size_t idx = 0;
        const std::string s = trim(v);
        const long long parsed = std::stoll(s, &idx, 10);
        if (idx == s.size())
            return static_cast<std::int64_t>(parsed);
    } catch (...) {
    }
    return fallback;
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

std::optional<std::filesystem::path> findTrustedExecutable(const std::string& name) {
    for (const auto& dir : trustedSearchDirs()) {
        if (auto trusted = security::trustedExecutablePath((std::filesystem::path(dir) / name).string()))
            return std::filesystem::path(*trusted);
    }
    return std::nullopt;
}

std::set<std::string> scanTessdataDir(const std::filesystem::path& dir) {
    std::set<std::string> langs;
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec))
        return langs;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec) && !entry.is_symlink(ec))
            continue;
        const auto filename = entry.path().filename().string();
        constexpr std::string_view suffix = ".traineddata";
        if (filename.size() <= suffix.size() || !filename.ends_with(suffix))
            continue;
        const std::string lang = filename.substr(0, filename.size() - suffix.size());
        if (lang.empty() || lang == "osd" || lang == "equ" || lang == "snum")
            continue;
        langs.insert(lang);
    }
    return langs;
}

std::set<std::string> detectTessdataLanguages(const std::filesystem::path& tesseractExe) {
    if (const char* prefix = std::getenv("TESSDATA_PREFIX"); prefix && prefix[0] == '/') {
        const std::filesystem::path p(prefix);
        if (auto found = scanTessdataDir(p); !found.empty())
            return found;
        if (auto found = scanTessdataDir(p / "tessdata"); !found.empty())
            return found;
    }

    std::vector<std::filesystem::path> candidates;
    if (!tesseractExe.empty()) {
        const auto binDir = tesseractExe.parent_path();
        if (!binDir.empty() && !binDir.parent_path().empty())
            candidates.push_back(binDir.parent_path() / "share" / "tessdata");
    }
    candidates.emplace_back("/usr/share/tessdata");
    candidates.emplace_back("/usr/share/tesseract-ocr/5/tessdata");
    candidates.emplace_back("/usr/share/tesseract-ocr/4.00/tessdata");
    candidates.emplace_back("/usr/share/tesseract/tessdata");
    candidates.emplace_back("/usr/local/share/tessdata");

    for (const auto& dir : candidates) {
        if (auto found = scanTessdataDir(dir); !found.empty())
            return found;
    }
    return {};
}

std::string localeToTesseractLanguage() {
    std::string raw;
    for (const char* envName : {"HYPRCAPTURE_LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        if (const char* v = std::getenv(envName); v && *v) {
            const auto candidate = lower(trim(v));
            if (!candidate.empty() && candidate != "auto" && candidate != "system" &&
                candidate != "c" && candidate != "posix" && !candidate.starts_with("c.")) {
                raw = candidate;
                break;
            }
        }
    }
    if (raw.empty())
        return {};

    std::ranges::replace(raw, '-', '_');
    if (const auto dot = raw.find('.'); dot != std::string::npos)
        raw.resize(dot);
    if (const auto at = raw.find('@'); at != std::string::npos)
        raw.resize(at);

    const auto underscore = raw.find('_');
    const std::string base = underscore == std::string::npos ? raw : raw.substr(0, underscore);
    if (base == "zh") {
        if (raw.find("hant") != std::string::npos || raw.find("_tw") != std::string::npos ||
            raw.find("_hk") != std::string::npos || raw.find("_mo") != std::string::npos)
            return "chi_tra";
        return "chi_sim";
    }

    static constexpr std::array<std::pair<std::string_view, std::string_view>, 33> kMap{{
        {"en", "eng"}, {"tr", "tur"}, {"de", "deu"}, {"fr", "fra"}, {"es", "spa"},
        {"it", "ita"}, {"pt", "por"}, {"ru", "rus"}, {"uk", "ukr"}, {"pl", "pol"},
        {"nl", "nld"}, {"sv", "swe"}, {"da", "dan"}, {"no", "nor"}, {"nb", "nor"},
        {"nn", "nor"}, {"fi", "fin"}, {"cs", "ces"}, {"el", "ell"}, {"ar", "ara"},
        {"he", "heb"}, {"hi", "hin"}, {"ja", "jpn"}, {"ko", "kor"}, {"vi", "vie"},
        {"id", "ind"}, {"ro", "ron"}, {"hu", "hun"}, {"bg", "bul"}, {"hr", "hrv"},
        {"sr", "srp"}, {"sk", "slk"}, {"fa", "fas"},
    }};
    for (const auto& [iso, tess] : kMap) {
        if (base == iso)
            return std::string(tess);
    }
    return {};
}

std::string pickTesseractLanguages(const std::set<std::string>& installed) {
    if (installed.empty())
        return "eng";

    const bool hasEng = installed.contains("eng");
    const std::string locLang = localeToTesseractLanguage();
    std::vector<std::string> selected;

    // Put the active non-English locale language before `eng` so Tesseract LSTM
    // preserves diacritics (e.g. Turkish İĞÜŞÖÇ/ğüşöçı in `tur+eng`) instead of
    // coercing them to ASCII under `eng`'s primary model.
    if (!locLang.empty() && locLang != "eng" && installed.contains(locLang)) {
        selected.push_back(locLang);
        if (hasEng)
            selected.push_back("eng");
    } else {
        // Ignore Arch's default alphabetical tesseract-data provider `afr` when
        // choosing secondary languages automatically, unless nothing else exists.
        std::vector<std::string> extras;
        for (const auto& lang : installed) {
            if (lang != "eng" && lang != "afr")
                extras.push_back(lang);
        }
        if (!extras.empty() && extras.size() <= 2) {
            for (const auto& lang : extras)
                selected.push_back(lang);
            if (hasEng)
                selected.push_back("eng");
        } else if (hasEng) {
            selected.push_back("eng");
        } else {
            selected.push_back(*installed.begin());
        }
    }

    std::string joined;
    for (std::size_t i = 0; i < selected.size(); ++i) {
        if (i > 0)
            joined += '+';
        joined += selected[i];
    }
    return joined;
}

void applyKey(DaemonConfig& cfg, std::string_view rawKey, std::string_view rawValue, const DetectedOcrDefaults& detectedOcr) {
    const std::string key = lower(trim(rawKey));
    const std::string val = unquote(trim(rawValue));
    auto& d = cfg.defaults;

    if (key.starts_with("ocr_")) {
        if (key == "ocr_mode" && lower(val) == "auto") {
            d.ocr.mode = detectedOcr.mode;
            return;
        }
        if (key == "ocr_engine" && lower(val) == "auto") {
            d.ocr.engine = "auto";
            return;
        }
        if (key == "ocr_languages" && lower(val) == "auto") {
            d.ocr.languages = detectedOcr.languages;
            return;
        }
        std::string err;
        setOcrConfigValue(d.ocr, key, val, err);
        return;
    }

    if (key.starts_with("translate_")) {
        std::string err;
        setTranslateConfigValue(d.translate, key, val, err);
        return;
    }

    if (key == "default_mode" || key == "mode") d.mode = parseCaptureMode(val, d.mode);
    else if (key == "fullscreen_scope") d.fullscreenScope = parseFullscreenScope(val, d.fullscreenScope);
    else if (key == "overlay_scope") d.overlayScope = parseOverlayScope(val, d.overlayScope);
    else if (key == "window_background") d.windowBackground = parseWindowBackground(val, d.windowBackground);
    else if (key == "window_border") d.windowBorder = parseDecorationPolicy(val, d.windowBorder);
    else if (key == "window_shadow") d.windowShadow = parseDecorationPolicy(val, d.windowShadow);
    else if (key == "notification_backend") d.notificationBackend = parseNotificationBackend(val, d.notificationBackend);
    else if (key == "save") d.save = parseBool(val, d.save);
    else if (key == "clipboard") d.clipboard = parseBool(val, d.clipboard);
    else if (key == "show_thumbnail") d.showThumbnail = parseBool(val, d.showThumbnail);
    else if (key == "screenshot_notification") d.screenshotNotification = parseBool(val, d.screenshotNotification);
    else if (key == "include_cursor") d.includeCursor = parseBool(val, d.includeCursor);
    else if (key == "remember_settings") d.rememberSettings = parseBool(val, d.rememberSettings);
    else if (key == "allow_quick") d.allowQuick = parseBool(val, d.allowQuick);
    else if (key == "confirm_before_capture") d.confirmBeforeCapture = parseBool(val, d.confirmBeforeCapture);
    else if (key == "fusion_mode" || key == "fushion_mode") d.fushionMode = parseBool(val, d.fushionMode);
    else if (key == "capture_fullscreen_clients_as_monitor") d.captureFullscreenClientsAsMonitor = parseBool(val, d.captureFullscreenClientsAsMonitor);
    else if (key == "dynamic_window_metadata") d.dynamicWindowMetadata = parseBool(val, d.dynamicWindowMetadata);
    else if (key == "window_wheel_scroll") d.windowWheelScroll = parseBool(val, d.windowWheelScroll);
    else if (key == "window_wheel_scope") d.windowWheelScope = parseWindowWheelScope(val, d.windowWheelScope);
    else if (key == "fullscreen_preview_rounding") d.fullscreenPreviewRounding = val;
    else if (key == "language") d.language = val;
    else if (key == "save_dir") d.saveDir = val;
    else if (key == "screenshot_mode") {
        const auto m = lower(val);
        if (m == "hdr") d.screenshotFormat = "heic";
        else if (m == "sdr") d.screenshotFormat = "png";
    }
    else if (key == "screenshot_format") {
        const auto f = lower(val);
        if (f == "png" || f == "heic") d.screenshotFormat = f;
    }
    else if (key == "show_hdr_control") d.showHdrControl = parseBool(val, d.showHdrControl);
    else if (key == "hdr_save_sdr") d.hdrSaveSdr = parseBool(val, d.hdrSaveSdr);
    else if (key == "hdr_drag_format") {
        const auto f = lower(val);
        if (f == "heic" || f == "sdr") d.hdrDragFormat = f;
    }
    else if (key == "hdr_clipboard_format") {
        const auto f = lower(val);
        if (f == "heic" || f == "sdr") d.hdrClipboardFormat = f;
    }
    else if (key == "filename_template") d.filenameTemplate = val;
    else if (key == "notification_title_template") d.notificationTitleTemplate = val;
    else if (key == "notification_body_template") d.notificationBodyTemplate = val;
    else if (key == "helper") d.helper = val;
    else if (key == "record_save_dir") d.recordSaveDir = val;
    else if (key == "record_filename_template") d.recordFilenameTemplate = val;
    else if (key == "record_format") d.recordFormat = normalizeRecordFormat(val);
    else if (key == "record_transparent_format") d.recordTransparentFormat = normalizeRecordFormat(val);
    else if (key == "record_codec") d.recordCodec = val;
    else if (key == "record_transparent_codec") d.recordTransparentCodec = val;
    else if (key == "record_solid_alpha") d.recordSolidAlpha = parseBool(val, d.recordSolidAlpha);
    else if (key == "record_preset") d.recordPreset = val;
    else if (key == "record_gsr_flags") d.recordGsrFlags = val;
    else if (key == "record_audio") d.recordAudio = parseRecordAudio(val, d.recordAudio);
    else if (key == "record_audio_echo_cancellation") d.recordAudioEchoCancellation = std::clamp<std::int64_t>(parseInt(val, d.recordAudioEchoCancellation), -1, 1);
    else if (key == "record_audio_echo_backend") d.recordAudioEchoBackend = (lower(val) == "npu") ? "npu" : "cpu";
    else if (key == "record_audio_mix") {
        const auto m = lower(val);
        if (m == "manual" || m == "auto-balance" || m == "voice-priority") d.recordAudioMix = m;
    }
    else if (key == "record_audio_system_gain") d.recordAudioSystemGain = std::clamp<std::int64_t>(parseInt(val, d.recordAudioSystemGain), -61, 24);
    else if (key == "record_audio_mic_gain") d.recordAudioMicGain = std::clamp<std::int64_t>(parseInt(val, d.recordAudioMicGain), -61, 24);
    else if (key == "record_audio_output") d.recordAudioOutput = val;
    else if (key == "record_audio_input") d.recordAudioInput = val;
    else if (key == "record_window_backend") d.recordWindowBackend = parseRecordWindowBackend(val, d.recordWindowBackend);
    else if (key == "record_fps") d.recordFps = std::clamp<std::int64_t>(parseInt(val, d.recordFps), 1, 240);
    else if (key == "record_fps_options") d.recordFpsOptions = val;
    else if (key == "record_window_fps_limit") d.recordWindowFpsLimit = std::clamp<std::int64_t>(parseInt(val, d.recordWindowFpsLimit), 0, 240);
    else if (key == "record_window_real_bg_fps_limit") d.recordWindowRealBgFpsLimit = std::clamp<std::int64_t>(parseInt(val, d.recordWindowRealBgFpsLimit), 0, 240);
    else if (key == "record_max_seconds") d.recordMaxSeconds = std::clamp<std::int64_t>(parseInt(val, d.recordMaxSeconds), 0, 24 * 60 * 60);
    else if (key == "record_countdown_seconds") d.recordCountdownSeconds = std::clamp<std::int64_t>(parseInt(val, d.recordCountdownSeconds), 0, 60);
    else if (key == "thumbnail_timeout_ms") d.thumbnailTimeoutMs = std::clamp<std::int64_t>(parseInt(val, d.thumbnailTimeoutMs), 0, 60 * 60 * 1000);
    else if (key == "thumbnail_monitor") d.thumbnailMonitor = val;
    else if (key == "thumbnail_max_width") d.thumbnailMaxWidth = parseInt(val, d.thumbnailMaxWidth);
    else if (key == "thumbnail_max_height") d.thumbnailMaxHeight = parseInt(val, d.thumbnailMaxHeight);
    else if (key == "thumbnail_margin") d.thumbnailMargin = parseInt(val, d.thumbnailMargin);
    else if (key == "thumbnail_rounding") d.thumbnailRounding = parseInt(val, d.thumbnailRounding);
    else if (key == "thumbnail_opacity") d.thumbnailOpacity = parseInt(val, d.thumbnailOpacity);
    else if (key == "thumbnail_border_size") d.thumbnailBorderSize = parseInt(val, d.thumbnailBorderSize);
    else if (key == "thumbnail_position") d.thumbnailPosition = val;
    else if (key == "thumbnail_border_color") d.thumbnailBorderColor = val;
    else if (key == "thumbnail_animation") d.thumbnailAnimation = parseBool(val, d.thumbnailAnimation);
    else if (key == "watermark") d.watermark = val;
    else if (key == "watermark_position") d.watermarkPosition = parseWatermarkPosition(val, d.watermarkPosition);
    else if (key == "watermark_width") d.watermarkWidth = val;
    else if (key == "watermark_offset") d.watermarkOffset = val;
    else if (key == "timing") cfg.timing = parseBool(val, cfg.timing);
    else if (key == "timing_file") cfg.timingFile = val;
}

std::string readWholeFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open())
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool isUntouchedLegacyDefaultConfig(std::string_view content) {
    if (content == kLegacyDefaultConfigContent)
        return true;
    if (!kLegacyDefaultConfigContent.empty() && kLegacyDefaultConfigContent.back() == '\n' &&
        content == kLegacyDefaultConfigContent.substr(0, kLegacyDefaultConfigContent.size() - 1))
        return true;
    return false;
}

std::string buildDefaultConfigContent(const DetectedOcrDefaults& ocr) {
    std::ostringstream out;
    out << "# PlasmaCapture configuration (KDE Plasma 6 port of HyprCapture)\n"
        << "# Every HyprCapture option is supported as key = value.\n\n"
        << "[General]\n"
        << "default_mode = region\n"
        << "fullscreen_scope = all\n"
        << "overlay_scope = fix\n"
        << "fusion_mode = true\n"
        << "window_background = follow-system\n"
        << "window_border = keep\n"
        << "window_shadow = keep\n"
        << "save = true\n"
        << "clipboard = true\n"
        << "show_thumbnail = true\n"
        << "screenshot_notification = true\n"
        << "notification_backend = system\n"
        << "include_cursor = false\n"
        << "remember_settings = false\n"
        << "allow_quick = true\n"
        << "language = auto\n"
        << "save_dir = $XDG_PICTURES_DIR/Screenshots\n"
        << "filename_template = Screenshot-%Y-%m-%d-%H%M%S.png\n\n"
        << "[Recording]\n"
        << "record_save_dir = $XDG_VIDEOS_DIR/Screenrecords\n"
        << "record_filename_template = Recording-%Y-%m-%d-%H%M%S.mp4\n"
        << "record_format = mp4\n"
        << "record_transparent_format = webm\n"
        << "record_fps = 30\n"
        << "record_codec = auto\n"
        << "record_preset = veryfast\n"
        << "record_audio = off\n"
        << "record_countdown_seconds = 0\n\n"
        << "[Thumbnail]\n"
        << "thumbnail_timeout_ms = 5000\n"
        << "thumbnail_monitor = active\n"
        << "thumbnail_position = bottom_right\n"
        << "thumbnail_animation = true\n\n"
        << "[OCR]\n"
        << "# ocr_mode: auto, off, capture, text_layer, both (auto enables \"both\" when scene-text OCR or tesseract is installed)\n"
        << "# ocr_engine: auto, scene, tesseract, paddleocr, command (auto uses offline PP-OCRv5 scene-text OCR when installed, else tesseract)\n"
        << "ocr_mode = " << (ocr.available ? ocr.mode : "auto") << "\n"
        << "ocr_engine = " << ocr.engine << "\n"
        << "ocr_languages = " << (!ocr.availableLanguages.empty() ? ocr.languages : "auto") << "\n"
        << "ocr_timeout = 30\n\n"
        << "[Translate]\n"
        << "# translate_mode: off, on\n"
        << "translate_mode = on\n"
        << "# translate_engine: auto, google, ctranslate2, ollama, command (auto tries free Google Translate first, then falls back offline to CTranslate2 NLLB-200)\n"
        << "translate_engine = auto\n"
        << "translate_source_language = auto\n"
        << "translate_target_language = auto\n"
        << "# translate_model: nllb-600m, nllb-1.3b, or local Ollama model tag\n"
        << "translate_model = nllb-600m\n"
        << "# translate_model_dir = $XDG_DATA_HOME/plasmacapture/translate\n"
        << "translate_ollama_url = http://127.0.0.1:11434\n"
        << "translate_timeout = 30\n";
    return out.str();
}

constexpr std::string_view kTranslateUpgradeSnippet =
    "\n[Translate]\n"
    "# translate_mode: off, on\n"
    "translate_mode = on\n"
    "# translate_engine: auto, google, ctranslate2, ollama, command (auto tries free Google Translate first, then falls back offline to CTranslate2 NLLB-200)\n"
    "translate_engine = auto\n"
    "translate_source_language = auto\n"
    "translate_target_language = auto\n"
    "# translate_model: nllb-600m, nllb-1.3b, or local Ollama model tag\n"
    "translate_model = nllb-600m\n"
    "# translate_model_dir = $XDG_DATA_HOME/plasmacapture/translate\n"
    "translate_ollama_url = http://127.0.0.1:11434\n"
    "translate_timeout = 30\n";

constexpr std::string_view kOldAutoOcrSnippet =
    "# ocr_mode: auto, off, capture, text_layer, both (auto enables \"both\" when tesseract/paddleocr is installed)\n"
    "ocr_mode = both\n"
    "ocr_engine = tesseract\n";

constexpr std::string_view kNewAutoOcrSnippet =
    "# ocr_mode: auto, off, capture, text_layer, both (auto enables \"both\" when scene-text OCR or tesseract is installed)\n"
    "# ocr_engine: auto, scene, tesseract, paddleocr, command (auto uses offline PP-OCRv5 scene-text OCR when installed, else tesseract)\n"
    "ocr_mode = both\n"
    "ocr_engine = auto\n";

std::filesystem::path defaultSceneModelDir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/')
        return std::filesystem::path(xdg) / "plasmacapture" / "ocr" / "models" / "scene";
    if (const char* home = std::getenv("HOME"); home && home[0] == '/')
        return std::filesystem::path(home) / ".local" / "share" / "plasmacapture" / "ocr" / "models" / "scene";
    return {};
}

bool sceneModelPresentOnDisk(const std::filesystem::path& dir) {
    if (dir.empty())
        return false;
    static constexpr std::array<std::pair<const char*, std::uint64_t>, 4> kExpected{{
        {"det.onnx", 4826518ULL},
        {"det.yml", 903ULL},
        {"rec.onnx", 8042023ULL},
        {"rec.yml", 6817ULL},
    }};
    const uid_t me = geteuid();
    for (const auto& [name, size] : kExpected) {
        const auto p = dir / name;
        struct stat st{};
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != me ||
            static_cast<std::uint64_t>(st.st_size) != size) {
            return false;
        }
    }
    return true;
}

} // namespace

DetectedOcrDefaults detectOcrDefaults() {
    DetectedOcrDefaults out;
    const auto sceneDir = defaultSceneModelDir();
    out.sceneModelPath = sceneDir.string();
    out.sceneModelInstalled = sceneModelPresentOnDisk(sceneDir);

    bool hasTesseract = false;
    if (const auto tesseractExe = findTrustedExecutable("tesseract")) {
        const auto langs = detectTessdataLanguages(*tesseractExe);
        out.availableLanguages.assign(langs.begin(), langs.end());
        if (!langs.empty()) {
            hasTesseract = true;
            out.languages = pickTesseractLanguages(langs);
        }
    }

    if (out.sceneModelInstalled) {
        out.available = true;
        out.mode = "both";
        out.engine = "auto";
        out.resolvedEngine = "scene";
        return out;
    }

    if (hasTesseract) {
        out.available = true;
        out.mode = "both";
        out.engine = "auto";
        out.resolvedEngine = "tesseract";
        return out;
    }

    if (findTrustedExecutable("paddleocr")) {
        out.available = true;
        out.mode = "both";
        out.engine = "paddleocr";
        out.resolvedEngine = "paddleocr";
        out.languages = "eng";
        return out;
    }

    out.available = false;
    out.mode = "off";
    out.engine = "auto";
    out.resolvedEngine = "tesseract";
    out.languages = "eng";
    return out;
}

std::filesystem::path configFilePath() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] == '/')
        return std::filesystem::path(xdg) / "plasmacapture" / "config.ini";
    if (const char* home = std::getenv("HOME"); home && home[0] == '/')
        return std::filesystem::path(home) / ".config" / "plasmacapture" / "config.ini";
    return {};
}

DaemonConfig loadDaemonConfig() {
    DaemonConfig cfg;
    cfg.defaults.notificationBackend = NotificationBackend::System;
    cfg.defaults.allowQuick = true; // CLI `plasmacapture quick` works out-of-the-box on Plasma.

    const auto detectedOcr = detectOcrDefaults();
    cfg.defaults.ocr.mode = detectedOcr.mode;
    cfg.defaults.ocr.engine = detectedOcr.engine;
    cfg.defaults.ocr.languages = detectedOcr.languages;

    const auto path = configFilePath();
    if (path.empty())
        return cfg;

    const std::string raw = readWholeFile(path);
    if (raw.empty())
        return cfg;

    const bool legacyDefault = isUntouchedLegacyDefaultConfig(raw);
    std::istringstream in(raw);
    std::string line;
    while (std::getline(in, line)) {
        const auto t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[')
            continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos)
            continue;
        applyKey(cfg, std::string_view(t).substr(0, eq), std::string_view(t).substr(eq + 1), detectedOcr);
    }

    if (legacyDefault && detectedOcr.available) {
        cfg.defaults.ocr.mode = detectedOcr.mode;
        cfg.defaults.ocr.engine = detectedOcr.engine;
        cfg.defaults.ocr.languages = detectedOcr.languages;
    }
    return cfg;
}

bool ensureDefaultConfigFile() {
    const auto path = configFilePath();
    if (path.empty())
        return false;

    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    std::string content;
    if (exists) {
        const std::string existing = readWholeFile(path);
        const auto detected = detectOcrDefaults();
        if (isUntouchedLegacyDefaultConfig(existing)) {
            content = buildDefaultConfigContent(detected);
        } else {
            content = existing;
            bool modified = false;
            if (const auto pos = content.find(kOldAutoOcrSnippet); pos != std::string::npos) {
                content.replace(pos, kOldAutoOcrSnippet.size(), kNewAutoOcrSnippet);
                modified = true;
            }
            if (content.find("[Translate]") == std::string::npos &&
                content.find("translate_mode") == std::string::npos) {
                if (!content.empty() && content.back() != '\n')
                    content.push_back('\n');
                content += kTranslateUpgradeSnippet;
                modified = true;
            }
            if (!modified)
                return true;
        }
    } else {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec)
            return false;
        content = buildDefaultConfigContent(detectOcrDefaults());
    }
    const auto tmpPath = path.parent_path() / (".config.ini.tmp." + std::to_string(getpid()));
    {
        std::ofstream out(tmpPath, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out.is_open())
            return false;
        out << content;
        out.flush();
        if (!out.good()) {
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    chmod(tmpPath.c_str(), 0600);
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    chmod(path.c_str(), 0600);
    return true;
}

} // namespace hyprcapture::plasma
