#include "plasma/pipewire_capture.hpp"
#include "plasma/wayland_state.hpp"
#include "shared/audio_timeline.hpp"

#include "zkde-screencast-unstable-v1-client.h"

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
#include <wayland-client.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <vector>

namespace hyprcapture::plasma {
namespace {

std::int64_t monotonicNowUs() {
    return hyprcapture::audio::monotonicUs();
}

void ensurePipeWireInit() {
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

void convertRowToRgba(const unsigned char* src, unsigned char* dst, int width, uint32_t spaFormat) {
    if (spaFormat == SPA_VIDEO_FORMAT_RGBA) {
        std::memcpy(dst, src, static_cast<std::size_t>(width) * 4);
    } else if (spaFormat == SPA_VIDEO_FORMAT_RGBx) {
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 0];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 2];
            dst[x * 4 + 3] = 255;
        }
    } else if (spaFormat == SPA_VIDEO_FORMAT_BGRA) {
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = src[x * 4 + 3];
        }
    } else if (spaFormat == SPA_VIDEO_FORMAT_BGRx) {
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
}

} // namespace

struct PipeWireCapture::Impl {
    WaylandState*                     wayland = nullptr;
    zkde_screencast_stream_unstable_v1* wlStream = nullptr;

    bool        streamReady = false;
    bool        streamFailed = false;
    bool        streamClosed = false;
    uint32_t    nodeId = 0;
    uint64_t    objectSerial = 0;
    std::string streamError;

    pw_thread_loop* loop = nullptr;
    pw_context*     context = nullptr;
    pw_core*        core = nullptr;
    pw_stream*      pwStream = nullptr;
    spa_hook        streamListener {};

    spa_video_info_raw videoFormat {};
    bool               formatReady = false;

    FrameCallback      onFrame;
    ClosedCallback     onClosed;
    std::vector<unsigned char> rgbaScratch;
    std::atomic_bool   active {false};
    std::atomic_bool   closedNotified {false};

    void notifyClosed(const std::string& reason) {
        if (!closedNotified.exchange(true) && onClosed)
            onClosed(reason);
    }

    bool waitForNodeId(int timeoutMs, std::string* errorOut) {
        wl_display* display = wayland->display();
        wl_display_flush(display);
        const int fd = wl_display_get_fd(display);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        while (!streamReady && !streamFailed && !streamClosed) {
            if (wl_display_dispatch_pending(display) < 0) {
                if (errorOut) *errorOut = "Wayland display error while starting screencast";
                return false;
            }
            if (streamReady || streamFailed || streamClosed)
                break;
            if (wl_display_prepare_read(display) != 0)
                continue;
            wl_display_flush(display);
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now())
                                       .count();
            if (remaining <= 0) {
                wl_display_cancel_read(display);
                if (errorOut) *errorOut = "timed out waiting for KWin screencast stream";
                return false;
            }
            pollfd pfd {fd, POLLIN, 0};
            const int pr = poll(&pfd, 1, static_cast<int>(remaining));
            if (pr <= 0) {
                wl_display_cancel_read(display);
                if (pr < 0 && errno == EINTR)
                    continue;
                if (errorOut) *errorOut = "timed out waiting for KWin screencast stream";
                return false;
            }
            if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0) {
                if (errorOut) *errorOut = "Wayland dispatch failed while starting screencast";
                return false;
            }
        }

        if (streamFailed || !streamReady || (nodeId == 0 && objectSerial == 0)) {
            if (errorOut) *errorOut = streamError.empty() ? "KWin screencast stream failed" : streamError;
            return false;
        }
        return true;
    }

    bool connectPipeWire(int maxFps, std::string* errorOut) {
        ensurePipeWireInit();

        loop = pw_thread_loop_new("plasmacapture-pw", nullptr);
        if (!loop) {
            if (errorOut) *errorOut = "pw_thread_loop_new failed";
            return false;
        }

        pw_thread_loop_lock(loop);

        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (!context) {
            pw_thread_loop_unlock(loop);
            if (errorOut) *errorOut = "pw_context_new failed";
            return false;
        }

        core = pw_context_connect(context, nullptr, 0);
        if (!core) {
            pw_thread_loop_unlock(loop);
            if (errorOut) *errorOut = "pw_context_connect failed";
            return false;
        }

        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Screen",
            nullptr);
        if (objectSerial != 0 && nodeId == 0)
            pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%llu", static_cast<unsigned long long>(objectSerial));

        pwStream = pw_stream_new(core, "PlasmaCapture", props);
        if (!pwStream) {
            pw_thread_loop_unlock(loop);
            if (errorOut) *errorOut = "pw_stream_new failed";
            return false;
        }

        static const pw_stream_events kStreamEvents = {
            .version = PW_VERSION_STREAM_EVENTS,
            .state_changed = [](void* data, pw_stream_state oldState, pw_stream_state state, const char* err) {
                auto* self = static_cast<Impl*>(data);
                if (state == PW_STREAM_STATE_ERROR) {
                    std::fprintf(stderr, "plasmacapture: pipewire stream error: %s\n", err ? err : "(unknown)");
                    self->notifyClosed(err ? err : "PipeWire stream error");
                }
            },
            .param_changed = [](void* data, uint32_t id, const spa_pod* param) {
                auto* self = static_cast<Impl*>(data);
                if (!param || id != SPA_PARAM_Format)
                    return;
                if (spa_format_video_raw_parse(param, &self->videoFormat) < 0)
                    return;
                self->formatReady = (self->videoFormat.size.width > 0 && self->videoFormat.size.height > 0);

                // Request CPU-mappable buffers (MemFd / MemPtr) so KWin delivers readable frames.
                uint8_t buffer[1024];
                spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
                const spa_pod* params[1];
                const int32_t dataTypes = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
                params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
                    &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                    SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 2, 16),
                    SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(dataTypes)));
                pw_stream_update_params(self->pwStream, params, 1);
            },
            .process = [](void* data) {
                auto* self = static_cast<Impl*>(data);
                if (!self->active.load() || !self->formatReady)
                    return;

                pw_buffer* latest = nullptr;
                while (pw_buffer* candidate = pw_stream_dequeue_buffer(self->pwStream)) {
                    if (latest)
                        pw_stream_queue_buffer(self->pwStream, latest);
                    latest = candidate;
                }
                if (!latest)
                    return;

                spa_buffer* buf = latest->buffer;
                if (buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk && buf->datas[0].chunk->size > 0 &&
                    (buf->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) == 0) {
                    const int w = static_cast<int>(self->videoFormat.size.width);
                    const int h = static_cast<int>(self->videoFormat.size.height);
                    const uint32_t offset = buf->datas[0].chunk->offset;
                    const uint32_t maxsize = buf->datas[0].maxsize;
                    const uint32_t chunkSize = buf->datas[0].chunk->size;
                    const int stride = buf->datas[0].chunk->stride > 0 ? buf->datas[0].chunk->stride : (w * 4);
                    const std::size_t requiredBytes = (w > 0 && h > 0 && stride >= w * 4)
                        ? (static_cast<std::size_t>(stride) * static_cast<std::size_t>(h - 1) + static_cast<std::size_t>(w) * 4)
                        : 0;
                    if (requiredBytes > 0 && offset <= maxsize && chunkSize <= maxsize - offset && requiredBytes <= chunkSize) {
                        const auto* base = static_cast<const unsigned char*>(buf->datas[0].data) + offset;
                        self->rgbaScratch.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
                        for (int y = 0; y < h; ++y) {
                            convertRowToRgba(base + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride),
                                             self->rgbaScratch.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4,
                                             w, self->videoFormat.format);
                        }
                        if (self->onFrame)
                            self->onFrame(self->rgbaScratch.data(), w, h, monotonicNowUs());
                    }
                }
                pw_stream_queue_buffer(self->pwStream, latest);
            },
        };

        pw_stream_add_listener(pwStream, &streamListener, &kStreamEvents, this);

        uint8_t podBuf[2048];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuf, sizeof(podBuf));
        const int fps = std::clamp(maxFps > 0 ? maxFps : 60, 1, 240);
        spa_rectangle defRect = SPA_RECTANGLE(1920, 1080);
        spa_rectangle minRect = SPA_RECTANGLE(1, 1);
        spa_rectangle maxRect = SPA_RECTANGLE(16384, 16384);
        spa_fraction defRate = SPA_FRACTION(static_cast<uint32_t>(fps), 1);
        spa_fraction minRate = SPA_FRACTION(0, 1);
        spa_fraction maxRate = SPA_FRACTION(static_cast<uint32_t>(fps), 1);

        const spa_pod* params[1];
        params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_RGBA,
                SPA_VIDEO_FORMAT_RGBx),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defRect, &minRect, &maxRect),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defRate, &minRate, &maxRate)));

        const int rc = pw_stream_connect(
            pwStream,
            PW_DIRECTION_INPUT,
            nodeId != 0 ? nodeId : PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params, 1);

        active.store(rc >= 0);
        pw_thread_loop_unlock(loop);

        if (rc < 0) {
            if (errorOut) *errorOut = "pw_stream_connect failed";
            return false;
        }
        if (pw_thread_loop_start(loop) < 0) {
            if (errorOut) *errorOut = "pw_thread_loop_start failed";
            return false;
        }
        return true;
    }

    void teardown() {
        closedNotified.store(true);
        active.store(false);
        if (loop) {
            pw_thread_loop_stop(loop);
            if (pwStream) {
                pw_stream_destroy(pwStream);
                pwStream = nullptr;
            }
            if (core) {
                pw_core_disconnect(core);
                core = nullptr;
            }
            if (context) {
                pw_context_destroy(context);
                context = nullptr;
            }
            pw_thread_loop_destroy(loop);
            loop = nullptr;
        }
        if (wlStream) {
            zkde_screencast_stream_unstable_v1_close(wlStream);
            wlStream = nullptr;
            if (wayland)
                wayland->flush();
        }
    }

    static const zkde_screencast_stream_unstable_v1_listener& screencastListener() {
        static const zkde_screencast_stream_unstable_v1_listener kListener = {
            .closed = [](void* data, zkde_screencast_stream_unstable_v1*) {
                auto* impl = static_cast<Impl*>(data);
                std::fprintf(stderr, "plasmacapture: kwin screencast stream closed\n");
                impl->streamClosed = true;
                impl->notifyClosed("screencast stream closed by compositor");
            },
            .created = [](void* data, zkde_screencast_stream_unstable_v1*, uint32_t node) {
                auto* impl = static_cast<Impl*>(data);
                impl->nodeId = node;
                impl->streamReady = true;
            },
            .failed = [](void* data, zkde_screencast_stream_unstable_v1*, const char* error) {
                auto* impl = static_cast<Impl*>(data);
                impl->streamFailed = true;
                impl->streamError = error ? error : "screencast failed";
            },
            .serial = [](void* data, zkde_screencast_stream_unstable_v1*, uint32_t hi, uint32_t lo) {
                auto* impl = static_cast<Impl*>(data);
                impl->objectSerial = (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
            },
        };
        return kListener;
    }
};

PipeWireCapture::PipeWireCapture() = default;
PipeWireCapture::~PipeWireCapture() { stop(); }

bool PipeWireCapture::startOutput(WaylandState& wayland, wl_output* output, bool includeCursor, int maxFps,
                                  FrameCallback onFrame, ClosedCallback onClosed, std::string* errorOut) {
    stop();
    if (!wayland.screencastManager() || !output) {
        if (errorOut) *errorOut = "KWin screencast interface or output unavailable";
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->wayland = &wayland;
    impl->onFrame = std::move(onFrame);
    impl->onClosed = std::move(onClosed);

    const uint32_t ptrMode = includeCursor ? ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
                                           : ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN;
    impl->wlStream = zkde_screencast_unstable_v1_stream_output(wayland.screencastManager(), output, ptrMode);
    zkde_screencast_stream_unstable_v1_add_listener(impl->wlStream, &Impl::screencastListener(), impl.get());

    if (!impl->waitForNodeId(3000, errorOut) || !impl->connectPipeWire(maxFps, errorOut)) {
        impl->teardown();
        return false;
    }
    m_impl = std::move(impl);
    return true;
}

bool PipeWireCapture::startRegion(WaylandState& wayland, const Rect& logicalRect, double scale, bool includeCursor, int maxFps,
                                  FrameCallback onFrame, ClosedCallback onClosed, std::string* errorOut) {
    stop();
    if (!wayland.screencastManager() || logicalRect.width <= 0 || logicalRect.height <= 0) {
        if (errorOut) *errorOut = "KWin screencast interface unavailable or invalid region";
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->wayland = &wayland;
    impl->onFrame = std::move(onFrame);
    impl->onClosed = std::move(onClosed);

    const uint32_t ptrMode = includeCursor ? ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
                                           : ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN;
    impl->wlStream = zkde_screencast_unstable_v1_stream_region(
        wayland.screencastManager(),
        static_cast<int32_t>(std::lround(logicalRect.x)),
        static_cast<int32_t>(std::lround(logicalRect.y)),
        static_cast<uint32_t>(std::max<long>(1, std::lround(logicalRect.width))),
        static_cast<uint32_t>(std::max<long>(1, std::lround(logicalRect.height))),
        wl_fixed_from_double(scale),
        ptrMode);
    zkde_screencast_stream_unstable_v1_add_listener(impl->wlStream, &Impl::screencastListener(), impl.get());

    if (!impl->waitForNodeId(3000, errorOut) || !impl->connectPipeWire(maxFps, errorOut)) {
        impl->teardown();
        return false;
    }
    m_impl = std::move(impl);
    return true;
}

bool PipeWireCapture::startWindow(WaylandState& wayland, const std::string& windowUuid, bool includeCursor, int maxFps,
                                  FrameCallback onFrame, ClosedCallback onClosed, std::string* errorOut) {
    stop();
    if (!wayland.screencastManager() || windowUuid.empty()) {
        if (errorOut) *errorOut = "KWin screencast interface unavailable or empty window UUID";
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->wayland = &wayland;
    impl->onFrame = std::move(onFrame);
    impl->onClosed = std::move(onClosed);

    const uint32_t ptrMode = includeCursor ? ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
                                           : ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN;
    impl->wlStream = zkde_screencast_unstable_v1_stream_window(wayland.screencastManager(), windowUuid.c_str(), ptrMode);
    zkde_screencast_stream_unstable_v1_add_listener(impl->wlStream, &Impl::screencastListener(), impl.get());

    if (!impl->waitForNodeId(3000, errorOut) || !impl->connectPipeWire(maxFps, errorOut)) {
        impl->teardown();
        return false;
    }
    m_impl = std::move(impl);
    return true;
}

void PipeWireCapture::stop() {
    if (m_impl) {
        m_impl->teardown();
        m_impl.reset();
    }
}

bool PipeWireCapture::running() const {
    return m_impl && m_impl->active.load();
}

} // namespace hyprcapture::plasma
