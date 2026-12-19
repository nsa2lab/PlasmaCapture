#pragma once

#include "shared/protocol.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct wl_output;

namespace hyprcapture::plasma {

class WaylandState;

class PipeWireCapture {
  public:
    // Called on the PipeWire worker thread with tightly packed straight/premultiplied RGBA8888 pixels.
    using FrameCallback = std::function<void(const unsigned char* rgba, int width, int height, std::int64_t monotonicUs)>;
    using ClosedCallback = std::function<void(const std::string& reason)>;

    PipeWireCapture();
    ~PipeWireCapture();

    PipeWireCapture(const PipeWireCapture&) = delete;
    PipeWireCapture& operator=(const PipeWireCapture&) = delete;

    bool startOutput(WaylandState&  wayland,
                     wl_output*     output,
                     bool           includeCursor,
                     int            maxFps,
                     FrameCallback  onFrame,
                     ClosedCallback onClosed,
                     std::string*   errorOut = nullptr);

    bool startRegion(WaylandState&  wayland,
                     const Rect&    logicalRect,
                     double         scale,
                     bool           includeCursor,
                     int            maxFps,
                     FrameCallback  onFrame,
                     ClosedCallback onClosed,
                     std::string*   errorOut = nullptr);

    bool startWindow(WaylandState&      wayland,
                     const std::string& windowUuid,
                     bool               includeCursor,
                     int                maxFps,
                     FrameCallback      onFrame,
                     ClosedCallback     onClosed,
                     std::string*       errorOut = nullptr);

    void stop();
    [[nodiscard]] bool running() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace hyprcapture::plasma
