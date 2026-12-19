#include "plasma/screenshot2.hpp"
#include "shared/shot_channel.hpp"

#include <QByteArray>
#include <QColorSpace>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QVariantMap>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace hyprcapture::plasma {
namespace {

constexpr std::size_t kMaxRawScreenshotBytes = 512ULL * 1024ULL * 1024ULL;
constexpr int         kMaxDimension = 32768;

CapturedImage invokeScreenShot2(const QString& method, const QVariantList& extraArgs, const QVariantMap& options) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return {.error = "session D-Bus unavailable"};

    int fds[2] = {-1, -1};
    if (pipe2(fds, O_CLOEXEC) != 0)
        return {.error = "pipe2 failed"};

    const int readFd = fds[0];
    const int writeFd = fds[1];

    // Drain pipe concurrently on a worker thread so KWin's ScreenShotWriter2 never blocks
    // on the 64KB kernel pipe buffer while we wait for the D-Bus reply.
    std::vector<unsigned char> rawData;
    std::atomic_bool           overflow {false};
    std::thread reader([readFd, &rawData, &overflow] {
        unsigned char chunk[65536];
        for (;;) {
            const ssize_t n = read(readFd, chunk, sizeof(chunk));
            if (n > 0) {
                if (rawData.size() + static_cast<std::size_t>(n) > kMaxRawScreenshotBytes) {
                    overflow.store(true);
                    break;
                }
                rawData.insert(rawData.end(), chunk, chunk + n);
            } else if (n == 0) {
                break;
            } else if (errno != EINTR) {
                break;
            }
        }
        close(readFd);
    });

    bool        dbusError = false;
    std::string dbusErrorText;
    QVariantMap meta;
    {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.kde.KWin"),
            QStringLiteral("/org/kde/KWin/ScreenShot2"),
            QStringLiteral("org.kde.KWin.ScreenShot2"),
            method);

        QVariantList args = extraArgs;
        args.push_back(options);
        args.push_back(QVariant::fromValue(QDBusUnixFileDescriptor(writeFd)));
        call.setArguments(args);

        QDBusPendingCall pending = bus.asyncCall(call, 15000);
        close(writeFd);
        pending.waitForFinished();
        const QDBusPendingReply<QVariantMap> reply = pending;
        if (reply.isError()) {
            dbusError = true;
            dbusErrorText = reply.error().message().toStdString();
        } else {
            meta = reply.value();
        }
    }

    if (reader.joinable())
        reader.join();

    if (dbusError) {
        return {.error = dbusErrorText};
    }
    if (overflow.load()) {
        return {.error = "screenshot exceeded size limit"};
    }
    const int width = static_cast<int>(meta.value(QStringLiteral("width")).toUInt());
    const int height = static_cast<int>(meta.value(QStringLiteral("height")).toUInt());
    const int stride = static_cast<int>(meta.value(QStringLiteral("stride")).toUInt());
    const auto qtFormat = static_cast<QImage::Format>(meta.value(QStringLiteral("format")).toUInt());
    const double scale = meta.value(QStringLiteral("scale"), 1.0).toDouble();

    if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension || stride <= 0) {
        return {.error = "invalid screenshot metadata from KWin"};
    }
    const std::size_t needed = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
    if (rawData.size() < needed) {
        return {.error = "truncated screenshot data from KWin"};
    }

    QImage wrapped(rawData.data(), width, height, stride, qtFormat);
    if (wrapped.isNull()) {
        return {.error = "unsupported screenshot pixel format from KWin"};
    }

    const bool isFp16 = (qtFormat == QImage::Format_RGBA16FPx4 ||
                         qtFormat == QImage::Format_RGBA16FPx4_Premultiplied ||
                         qtFormat == QImage::Format_RGBX16FPx4);

    QImage converted;
    if (isFp16) {
        converted = wrapped.convertToFormat(QImage::Format_RGBA16FPx4);
        converted.setColorSpace(QColorSpace::SRgbLinear);
    } else {
        converted = wrapped.convertToFormat(QImage::Format_RGBA8888);
        converted.setColorSpace(QColorSpace::SRgb);
    }

    if (converted.isNull())
        return {.error = "failed to convert screenshot pixel format"};

    return CapturedImage{
        .image = std::move(converted),
        .isHdr = isFp16,
        .scale = scale > 0.0 ? scale : 1.0,
        .error = {},
    };
}

} // namespace

CapturedImage ScreenShot2Client::captureScreen(const QString& outputName,
                                               bool           nativeResolution,
                                               bool           includeCursor,
                                               bool           hideCallerWindows) {
    QVariantMap options;
    options.insert(QStringLiteral("native-resolution"), nativeResolution);
    options.insert(QStringLiteral("include-cursor"), includeCursor);
    options.insert(QStringLiteral("hide-caller-windows"), hideCallerWindows);
    return invokeScreenShot2(QStringLiteral("CaptureScreen"), {outputName}, options);
}

CapturedImage ScreenShot2Client::captureWorkspace(bool nativeResolution,
                                                  bool includeCursor,
                                                  bool hideCallerWindows) {
    QVariantMap options;
    options.insert(QStringLiteral("native-resolution"), nativeResolution);
    options.insert(QStringLiteral("include-cursor"), includeCursor);
    options.insert(QStringLiteral("hide-caller-windows"), hideCallerWindows);
    return invokeScreenShot2(QStringLiteral("CaptureWorkspace"), {}, options);
}

CapturedImage ScreenShot2Client::captureArea(const QRect& area,
                                             bool         nativeResolution,
                                             bool         includeCursor,
                                             bool         hideCallerWindows) {
    if (!area.isValid())
        return {.error = "invalid capture area"};
    QVariantMap options;
    options.insert(QStringLiteral("native-resolution"), nativeResolution);
    options.insert(QStringLiteral("include-cursor"), includeCursor);
    options.insert(QStringLiteral("hide-caller-windows"), hideCallerWindows);
    return invokeScreenShot2(QStringLiteral("CaptureArea"),
                             {area.x(), area.y(), static_cast<quint32>(area.width()), static_cast<quint32>(area.height())},
                             options);
}

CapturedImage ScreenShot2Client::captureWindow(const QString& windowUuid,
                                               bool           includeDecoration,
                                               bool           includeShadow,
                                               bool           nativeResolution,
                                               bool           includeCursor) {
    if (windowUuid.isEmpty())
        return {.error = "empty window uuid"};
    QVariantMap options;
    options.insert(QStringLiteral("include-decoration"), includeDecoration);
    options.insert(QStringLiteral("include-shadow"), includeShadow);
    options.insert(QStringLiteral("native-resolution"), nativeResolution);
    options.insert(QStringLiteral("include-cursor"), includeCursor);
    return invokeScreenShot2(QStringLiteral("CaptureWindow"), {windowUuid}, options);
}

std::string ScreenShot2Client::artifactRuntimeRoot() {
    return hyprcapture::shot::runtimeRoot();
}

std::optional<RawArtifactInfo> ScreenShot2Client::writeRawArtifact(const CapturedImage& captured,
                                                                   const std::string&   sessionSubdir,
                                                                   const std::string&   stem) {
    if (captured.image.isNull())
        return std::nullopt;

    const std::string root = artifactRuntimeRoot();
    if (root.empty())
        return std::nullopt;

    const std::filesystem::path dir = sessionSubdir.empty() ? std::filesystem::path(root) : (std::filesystem::path(root) / sessionSubdir);
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
        return std::nullopt;
    chmod(dir.c_str(), 0700);

    const std::string ext = captured.isHdr ? ".rgba16f" : ".rgba";
    const std::filesystem::path path = dir / (stem + ext);
    unlink(path.c_str());

    const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return std::nullopt;

    const QImage& img = captured.image;
    const int width = img.width();
    const int height = img.height();
    const int rowBytes = width * (captured.isHdr ? 8 : 4);

    bool ok = true;
    for (int y = 0; y < height && ok; ++y) {
        const unsigned char* row = img.constScanLine(y);
        int written = 0;
        while (written < rowBytes) {
            const ssize_t n = write(fd, row + written, static_cast<std::size_t>(rowBytes - written));
            if (n < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            written += static_cast<int>(n);
        }
    }
    close(fd);

    if (!ok) {
        unlink(path.c_str());
        return std::nullopt;
    }

    return RawArtifactInfo{
        .path = path.string(),
        .width = width,
        .height = height,
        .format = captured.isHdr ? "rgba16f-linear-srgb" : "rgba8",
        .topDown = true,
    };
}

} // namespace hyprcapture::plasma
