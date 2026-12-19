#pragma once

#include "shared/config.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace hyprcapture::plasma {

struct DetectedOcrDefaults {
    std::string              mode = "off";
    std::string              engine = "auto";
    std::string              resolvedEngine = "tesseract";
    std::string              languages = "eng";
    std::vector<std::string> availableLanguages;
    std::string              sceneModelPath;
    bool                     sceneModelInstalled = false;
    bool                     available = false;
};

struct DaemonConfig {
    CaptureDefaults defaults;
    bool            timing = false;
    std::string     timingFile;
};

// Auto-detects installed OCR tools (tesseract + tessdata languages, or paddleocr).
DetectedOcrDefaults detectOcrDefaults();

// Returns ~/.config/plasmacapture/config.ini (respecting $XDG_CONFIG_HOME).
std::filesystem::path configFilePath();

// Loads configuration from configFilePath(); missing keys use sensible Plasma defaults.
DaemonConfig loadDaemonConfig();

// Creates a commented default config.ini if one does not already exist,
// and cleanly upgrades an untouched legacy default config that left OCR off.
bool ensureDefaultConfigFile();

} // namespace hyprcapture::plasma
