#pragma once

#include "shared/config.hpp"
#include "shared/ocr_result.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace hyprcapture {

struct SceneOcrStatus {
    bool compiled = false;
    bool available = false;
    bool modelInstalled = false;
    bool canInstallModel = false;
    std::string activeModel;
    std::string modelPath;
    std::uint64_t downloadBytes = 0;
    std::string detail;
};

using SceneOcrInstallProgress = std::function<void(std::uint64_t doneBytes, std::uint64_t totalBytes, std::string_view currentFile)>;

// Default user-private model directory: $XDG_DATA_HOME/plasmacapture/ocr/models/scene
std::filesystem::path defaultSceneOcrModelDir();

// Fast, zero-network status probe for the native offline PP-OCRv5 scene-text engine.
SceneOcrStatus querySceneOcrStatus();

// Explicit user-initiated downloader for the immutable SHA-256-pinned PP-OCRv5 mobile
// detector + Latin recognizer (supports Turkish çğıöşüÇĞİÖŞÜ + English + European Latin).
// Never called implicitly by runSceneOcr() or runOcrEngine().
bool installSceneOcrModel(std::string& error,
                          SceneOcrInstallProgress progress = {},
                          const std::atomic_bool* cancelFlag = nullptr);

// Runs fully offline ONNX Runtime DBNet++ detection + PP-OCRv5 CTC recognition with
// per-word polygon mapping. Returns error immediately if models are not installed.
OcrResponse runSceneOcr(const std::filesystem::path& png,
                        const OcrConfig& config,
                        std::stop_token stop = {});

// Releases cached ONNX Runtime sessions from RAM.
void releaseOcrCache();

namespace detail {

// Pure libpng helpers shared between neural scene-text OCR and Tesseract fallback preprocessing.
bool decodePngToBgr(const std::filesystem::path& png,
                    int& width,
                    int& height,
                    std::vector<std::uint8_t>& bgr,
                    std::string& error);

bool encodePngFile(const std::filesystem::path& path,
                   int width,
                   int height,
                   int channels, // 1 (gray) or 3 (BGR)
                   const std::uint8_t* data,
                   std::size_t stride,
                   std::string& error);

} // namespace detail
} // namespace hyprcapture
