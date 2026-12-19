#pragma once

#include "shared/config.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace hyprcapture {

struct TranslateLanguageInfo {
    std::string code;        // "auto", "tur", "eng", "deu", "fra", "spa", "ita", "rus", "ara", "jpn", "kor", "zho", "por", "nld", "pol", "ukr"
    std::string nllbCode;    // e.g. "tur_Latn", "eng_Latn", ...
    std::string englishName;
    std::string nativeName;
};

struct TranslateEngineStatus {
    bool available = false;
    bool modelInstalled = false;
    bool canInstallModel = true;
    std::string resolvedEngine;  // "google", "ctranslate2", "ollama", "command", or ""
    std::string activeModel;
    std::string modelPath;
    std::uint64_t downloadBytes = 0;
    std::string detail;
};

struct TranslateRequest {
    std::vector<std::string> texts;
    std::string sourceLanguage;
    std::string targetLanguage;
    std::string uiLocale;
};

struct TranslateResponse {
    bool ok = false;
    std::vector<std::string> translations;
    std::string detectedSourceLanguage;
    std::string resolvedTargetLanguage;
    std::string engineUsed;
    std::int64_t elapsedMs = 0;
    bool modelMissing = false;
    std::string error;
};

using TranslateInstallProgress = std::function<void(std::uint64_t downloadedBytes, std::uint64_t totalBytes, std::string_view currentFile)>;

const std::vector<TranslateLanguageInfo>& supportedTranslateLanguages();
std::string normalizeTranslateLanguage(std::string_view code, bool allowAuto = true);
std::string detectTextLanguage(std::string_view text, std::string_view ocrLanguagesHint = {});
std::string resolveTargetTranslateLanguage(std::string_view configuredTarget, std::string_view detectedSource, std::string_view uiLocale);
TranslateEngineStatus queryTranslateStatus(const TranslateConfig& config);
TranslateResponse runTranslation(const TranslateConfig& config, const TranslateRequest& request, const std::atomic_bool* cancelFlag = nullptr);
bool installTranslateModel(const TranslateConfig& config, std::string& error, TranslateInstallProgress progress = {}, const std::atomic_bool* cancelFlag = nullptr);
void releaseTranslateCache();

} // namespace hyprcapture
