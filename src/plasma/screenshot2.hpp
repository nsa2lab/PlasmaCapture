#pragma once

#include <QImage>
#include <QRect>
#include <QString>

#include <optional>
#include <string>

namespace hyprcapture::plasma {

struct CapturedImage {
    QImage      image;           // Format_RGBA8888 (straight) or Format_RGBA16FPx4 (linear HDR)
    bool        isHdr = false;
    double      scale = 1.0;
    std::string error;
};

struct RawArtifactInfo {
    std::string path;
    int         width = 0;
    int         height = 0;
    std::string format = "rgba8"; // "rgba8" or "rgba16f-linear-srgb"
    bool        topDown = true;
};

class ScreenShot2Client {
  public:
    static CapturedImage captureScreen(const QString& outputName,
                                       bool           nativeResolution = true,
                                       bool           includeCursor = false,
                                       bool           hideCallerWindows = true);

    static CapturedImage captureWorkspace(bool nativeResolution = true,
                                          bool includeCursor = false,
                                          bool hideCallerWindows = true);

    static CapturedImage captureArea(const QRect& area,
                                     bool         nativeResolution = true,
                                     bool         includeCursor = false,
                                     bool         hideCallerWindows = true);

    static CapturedImage captureWindow(const QString& windowUuid,
                                       bool           includeDecoration = true,
                                       bool           includeShadow = true,
                                       bool           nativeResolution = true,
                                       bool           includeCursor = false);

    // Writes raw headerless pixel data into the private runtime root (/dev/shm/hyprcapture-$UID)
    // matching what CaptureOverlay::loadRawRgba expects.
    static std::optional<RawArtifactInfo> writeRawArtifact(const CapturedImage& captured,
                                                           const std::string&   sessionSubdir,
                                                           const std::string&   stem);

    // Returns the shared private artifact directory (/dev/shm/hyprcapture-$UID or /tmp/hyprcapture-$UID).
    static std::string artifactRuntimeRoot();
};

} // namespace hyprcapture::plasma
