#pragma once

#include "plasma/pipewire_capture.hpp"
#include "plugin/window_stream_sender.hpp"
#include "shared/protocol.hpp"
#include "shared/scroll_motion.hpp"

#include <QObject>
#include <QSocketNotifier>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hyprcapture::plasma {

class WaylandState;

class PlasmaScrollSession final : public QObject {
    Q_OBJECT
  public:
    explicit PlasmaScrollSession(WaylandState& wayland, QObject* parent = nullptr);
    ~PlasmaScrollSession() override;

    bool startFromRequestFile(const std::string& requestPath, std::string* errorOut = nullptr);
    void stop(const std::string& reason = {});
    [[nodiscard]] bool active() const { return m_sessionOpen.load(); }

  private Q_SLOTS:
    void onControlReadable();
    void onHeartbeat();

  private:
    struct PendingAxis {
        double x = 0.0;
        double y = 0.0;
        double delta = 0.0;
        int    discrete = 0;
        bool   finger = false;
        bool   inverted = false;
    };

    struct CachedFrame {
        std::vector<unsigned char> pixels;
        int                        width = 0;
        int                        height = 0;
        Rect                       logicalRect {};
        std::int64_t               lastSubmitUs = 0;
    };

    bool ensureCaptureStarted(std::string* errorOut = nullptr);
    void sendControlJson(const std::string& jsonLine);
    void handleControlLine(const std::string& line);
    void handleCapturedFrame(const unsigned char* rgba, int width, int height, std::int64_t monotonicUs);
    bool submitFramePayload(std::vector<unsigned char> payload, int width, int height, const Rect& logicalOut, std::int64_t monotonicUs);
    void flushPendingAxes();

    WaylandState&                        m_wayland;
    std::atomic_bool                     m_sessionOpen {false};
    std::atomic_bool                     m_scrollingActive {false};
    std::atomic_bool                     m_paused {false};
    std::atomic_bool                     m_baselineSubmitted {false};
    std::atomic_bool                     m_baselineAcked {false};
    std::atomic_bool                     m_inputReady {false};
    std::atomic_bool                     m_inputFallbackElapsed {false};
    std::atomic<std::uint64_t>           m_sequence {0};

    bool                                 m_motionMetadata = false;
    std::chrono::steady_clock::time_point m_startedAt {};

    int                                  m_controlFd = -1;
    std::unique_ptr<QSocketNotifier>     m_controlNotifier;
    std::unique_ptr<QTimer>              m_heartbeatTimer;
    std::unique_ptr<QTimer>              m_inputFallbackTimer;
    std::string                          m_controlRx;

    std::string                          m_windowUuid;
    bool                                 m_croppingWindow = false;
    Rect                                 m_windowLogicalRect {};
    std::mutex                           m_targetMutex;
    Rect                                 m_targetRect {};

    std::mutex                           m_motionMutex;
    ScrollMotionSnapshot                 m_motionTotals {};

    std::mutex                           m_frameMutex;
    CachedFrame                          m_lastFrame;

    std::deque<PendingAxis>              m_pendingAxes;

    std::unique_ptr<WindowStreamSender>  m_sender;
    std::unique_ptr<PipeWireCapture>     m_capture;
};

} // namespace hyprcapture::plasma
