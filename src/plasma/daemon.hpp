#pragma once

#include "plasma/config_store.hpp"
#include "plasma/recorder.hpp"
#include "plasma/screenshot2.hpp"
#include "plasma/scroll_session.hpp"
#include "plasma/session_lock.hpp"
#include "plasma/wayland_state.hpp"
#include "shared/protocol.hpp"
#include "shared/session_startup.hpp"

#include <QByteArray>
#include <QImage>
#include <QObject>
#include <QRect>
#include <QSocketNotifier>
#include <QString>
#include <QTimer>

#include <memory>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hyprcapture::plasma {

class PlasmaDaemon final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.plasmacapture.Daemon")

  public:
    explicit PlasmaDaemon(QObject* parent = nullptr);
    ~PlasmaDaemon() override;

    bool start(std::string* errorOut = nullptr);
    void stop();

  public Q_SLOTS:
    Q_SCRIPTABLE QString Open(const QString& mode = QString());
    Q_SCRIPTABLE QString OpenEditor(const QString& mode = QString());
    Q_SCRIPTABLE QString Ocr(const QString& mode = QString());
    Q_SCRIPTABLE QString OcrCopy(const QString& mode = QString());
    Q_SCRIPTABLE QString OcrEditor(const QString& mode = QString());
    Q_SCRIPTABLE QString Translate(const QString& mode = QString());
    Q_SCRIPTABLE QString Quick(const QString& mode = QString());
    Q_SCRIPTABLE QString Pin(const QString& imagePath);
    Q_SCRIPTABLE QString Record(const QString& mode = QString());
    Q_SCRIPTABLE QString RecordToggle(const QString& mode = QString());
    Q_SCRIPTABLE QString RecordStop();

  private Q_SLOTS:
    void onAcceptControlClient();
    void pruneFinishedSessions();

  private:
    struct ActiveOverlaySession {
        std::unique_ptr<SessionStartupChannel> channel;
        std::string                            sessionDir;
        std::string                            shotSocketPath;
    };

    struct CachedMonitorSnapshot {
        std::string name;
        QRect       logicalGeometry;
        QImage      image;
        bool        isHdr = false;
    };

    struct HostedClipboard {
        bool                                        active = false;
        std::vector<std::pair<QString, QByteArray>> entries;
    };

    std::string handleControlRequest(const std::string& jsonLine);

    bool launchCaptureSession(const std::string& modeOverride,
                              bool               editor,
                              bool               quick,
                              bool               recordMode,
                              const std::string& shotSocketPath,
                              std::string*       errorOut,
                              bool               ocrCapture = false,
                              bool               ocrLiveText = false,
                              bool               ocrTranslate = false);

    bool launchPinWindow(const std::string& imagePath, std::string* errorOut);
    bool setClipboardItems(const std::vector<std::pair<QString, QByteArray>>& items, std::string* errorOut);
    bool clearClipboard();
    std::string getClipboardDigestJson(const std::string& mimeType) const;
    std::string getClipboardJson(const std::string& mimeType, bool snapshot, bool toFile) const;

    bool handleWindowCaptureRequest(const std::string& requestPath, std::string* errorOut);
    bool cancelShotSession(const std::string& socketPath);
    std::string buildWindowsListJson() const;

    WaylandState                             m_wayland;
    SessionLockServer                        m_lockServer;
    PlasmaRecorder                           m_recorder;
    PlasmaScrollSession                      m_scrollSession;

    std::string                              m_controlSocketPath;
    int                                      m_controlListenFd = -1;
    std::unique_ptr<QSocketNotifier>         m_controlNotifier;
    std::unique_ptr<QTimer>                  m_cleanupTimer;

    std::vector<ActiveOverlaySession>        m_activeSessions;
    std::vector<pid_t>                       m_trackedChildPids;
    std::vector<CachedMonitorSnapshot>       m_lastMonitorSnapshots;
    HostedClipboard                          m_hostedClipboard;
};

} // namespace hyprcapture::plasma
