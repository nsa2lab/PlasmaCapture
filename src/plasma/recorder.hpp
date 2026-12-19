#pragma once

#include "plasma/pipewire_capture.hpp"
#include "plugin/audio_session.hpp"
#include "plugin/recording_state.hpp"
#include "shared/protocol.hpp"

#include <QObject>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hyprcapture::plasma {

class WaylandState;

class PlasmaRecorder final : public QObject {
    Q_OBJECT
  public:
    explicit PlasmaRecorder(WaylandState& wayland, QObject* parent = nullptr);
    ~PlasmaRecorder() override;

    bool startStateServer(std::string* errorOut = nullptr);
    void stopStateServer();

    bool startFromRequestFile(const std::string& requestPath,
                              const std::string& helperPath,
                              const std::string& lockGeneration = {},
                              std::string*       errorOut = nullptr);

    bool stopRecording(std::string* errorOut = nullptr);

    [[nodiscard]] bool        isRecording() const { return m_active.load(); }
    [[nodiscard]] std::string statusJson() const { return m_stateServer.snapshotJson(); }

  private:
    struct QueuedFrame {
        std::vector<unsigned char> rgba;
        int                        width = 0;
        int                        height = 0;
        std::int64_t               monotonicUs = 0;
    };

    void onCapturedFrame(const unsigned char* rgba, int width, int height, std::int64_t monotonicUs);
    void encoderThreadMain(std::stop_token stopToken);
    void drainAudioMessages();
    void finishSessionOnMainThread(bool ok, const std::string& errorText);
    void launchHelperPostAction(const std::string& flag, const std::vector<std::string>& extraArgs);

    WaylandState&                   m_wayland;
    RecordingStateServer            m_stateServer;

    std::atomic_bool                m_active {false};
    std::atomic_bool                m_stopping {false};
    std::atomic_bool                m_finalizing {false};

    RecordingRequest                m_request;
    std::string                     m_helperPath;
    std::string                     m_lockGeneration;
    std::string                     m_format;
    bool                            m_isAnimation = false;
    bool                            m_isApng = false;
    bool                            m_needsAlpha = false;
    bool                            m_compositeSolidBg = false;
    unsigned char                   m_bgR = 24;
    unsigned char                   m_bgG = 24;
    unsigned char                   m_bgB = 28;
    int                             m_targetFps = 30;
    int                             m_maxSeconds = 0;

    std::filesystem::path           m_finalOutputPath;
    std::filesystem::path           m_encodeOutputPath;

    std::unique_ptr<PipeWireCapture> m_capture;
    std::unique_ptr<AudioSession>    m_audio;
    std::unique_ptr<QTimer>          m_maxDurationTimer;

    std::mutex                      m_queueMutex;
    std::condition_variable_any     m_queueCv;
    std::deque<QueuedFrame>         m_queue;
    std::jthread                    m_encoderThread;

    std::int64_t                    m_firstFrameUs = -1;
    std::int64_t                    m_lastFrameUs = -1;
};

} // namespace hyprcapture::plasma
