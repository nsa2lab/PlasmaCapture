#include "plasma/wayland_state.hpp"

#include "fake-input-client.h"
#include "kde-output-device-v2-client.h"
#include "org-kde-plasma-virtual-desktop-client.h"
#include "plasma-window-management-client.h"
#include "xdg-output-client.h"
#include "zkde-screencast-unstable-v1-client.h"

#include <wayland-client.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sstream>
#include <unistd.h>

namespace hyprcapture::plasma {
namespace {

bool isWindowOnCurrentDesktop(const PlasmaWindow& w, const std::unordered_set<std::string>& activeDesktops) {
    if (w.isOnAllDesktops() || w.virtualDesktops.empty() || activeDesktops.empty())
        return true;
    for (const auto& d : w.virtualDesktops) {
        if (activeDesktops.contains(d))
            return true;
    }
    return false;
}

bool isIgnoredAppWindow(const PlasmaWindow& w) {
    if (w.pid == static_cast<std::uint32_t>(getpid()))
        return true;
    if (w.appId == "plasmacapture-ui" || w.appId == "hyprcapture-ui" ||
        w.appId == "org.plasmacapture.PlasmaCapture")
        return true;
    if (w.appId == "org.kde.plasmashell" && (w.skipTaskbar() || w.skipSwitcher()))
        return true;
    if (w.skipTaskbar() && w.skipSwitcher())
        return true;
    return false;
}

// --- wl_output listener ---
const wl_output_listener kWlOutputListener = {
    .geometry = [](void* data, wl_output*, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char*, const char*, int32_t transform) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        rec->wlX = x;
        rec->wlY = y;
        rec->transform = transform;
    },
    .mode = [](void* data, wl_output*, uint32_t flags, int32_t width, int32_t height, int32_t) {
        if (flags & WL_OUTPUT_MODE_CURRENT) {
            auto* rec = static_cast<WaylandState::OutputRecord*>(data);
            rec->modeW = width;
            rec->modeH = height;
        }
    },
    .done = [](void*, wl_output*) {},
    .scale = [](void* data, wl_output*, int32_t factor) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        if (factor > 0)
            rec->scale = static_cast<double>(factor);
    },
    .name = [](void* data, wl_output*, const char* name) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        if (name)
            rec->name = name;
    },
    .description = [](void*, wl_output*, const char*) {},
};

// --- zxdg_output_v1 listener ---
const zxdg_output_v1_listener kXdgOutputListener = {
    .logical_position = [](void* data, zxdg_output_v1*, int32_t x, int32_t y) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        rec->logicalX = x;
        rec->logicalY = y;
        rec->hasXdgLogical = true;
    },
    .logical_size = [](void* data, zxdg_output_v1*, int32_t width, int32_t height) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        rec->logicalW = width;
        rec->logicalH = height;
        rec->hasXdgLogical = true;
    },
    .done = [](void*, zxdg_output_v1*) {},
    .name = [](void* data, zxdg_output_v1*, const char* name) {
        auto* rec = static_cast<WaylandState::OutputRecord*>(data);
        if (name && rec->name.empty())
            rec->name = name;
    },
    .description = [](void*, zxdg_output_v1*, const char*) {},
};

// --- kde_output_device_v2 listener (all callbacks populated to avoid null deref) ---
const kde_output_device_v2_listener kOutputDeviceListener = {
    .geometry = [](void* data, kde_output_device_v2*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t transform) {
        static_cast<WaylandState::OutputDeviceRecord*>(data)->transform = transform;
    },
    .current_mode = [](void*, kde_output_device_v2*, kde_output_device_mode_v2*) {},
    .mode = [](void*, kde_output_device_v2*, kde_output_device_mode_v2*) {},
    .done = [](void*, kde_output_device_v2*) {},
    .scale = [](void* data, kde_output_device_v2*, wl_fixed_t factor) {
        const double s = wl_fixed_to_double(factor);
        if (s > 0.0)
            static_cast<WaylandState::OutputDeviceRecord*>(data)->scale = s;
    },
    .edid = [](void*, kde_output_device_v2*, const char*) {},
    .enabled = [](void* data, kde_output_device_v2*, int32_t enabled) {
        static_cast<WaylandState::OutputDeviceRecord*>(data)->enabled = (enabled != 0);
    },
    .uuid = [](void*, kde_output_device_v2*, const char*) {},
    .serial_number = [](void*, kde_output_device_v2*, const char*) {},
    .eisa_id = [](void*, kde_output_device_v2*, const char*) {},
    .capabilities = [](void* data, kde_output_device_v2*, uint32_t flags) {
        static_cast<WaylandState::OutputDeviceRecord*>(data)->hdrCapable =
            (flags & KDE_OUTPUT_DEVICE_V2_CAPABILITY_HIGH_DYNAMIC_RANGE) != 0;
    },
    .overscan = [](void*, kde_output_device_v2*, uint32_t) {},
    .vrr_policy = [](void*, kde_output_device_v2*, uint32_t) {},
    .rgb_range = [](void*, kde_output_device_v2*, uint32_t) {},
    .name = [](void* data, kde_output_device_v2*, const char* name) {
        if (name)
            static_cast<WaylandState::OutputDeviceRecord*>(data)->name = name;
    },
    .high_dynamic_range = [](void* data, kde_output_device_v2*, uint32_t hdrEnabled) {
        static_cast<WaylandState::OutputDeviceRecord*>(data)->hdrEnabled = (hdrEnabled != 0);
    },
    .sdr_brightness = [](void* data, kde_output_device_v2*, uint32_t nits) {
        if (nits > 0)
            static_cast<WaylandState::OutputDeviceRecord*>(data)->sdrBrightnessNits = static_cast<double>(nits);
    },
    .wide_color_gamut = [](void*, kde_output_device_v2*, uint32_t) {},
    .auto_rotate_policy = [](void*, kde_output_device_v2*, uint32_t) {},
    .icc_profile_path = [](void*, kde_output_device_v2*, const char*) {},
    .brightness_metadata = [](void*, kde_output_device_v2*, uint32_t, uint32_t, uint32_t) {},
    .brightness_overrides = [](void*, kde_output_device_v2*, int32_t, int32_t, int32_t) {},
    .sdr_gamut_wideness = [](void*, kde_output_device_v2*, uint32_t) {},
    .color_profile_source = [](void*, kde_output_device_v2*, uint32_t) {},
    .brightness = [](void*, kde_output_device_v2*, uint32_t) {},
    .color_power_tradeoff = [](void*, kde_output_device_v2*, uint32_t) {},
    .dimming = [](void*, kde_output_device_v2*, uint32_t) {},
    .replication_source = [](void*, kde_output_device_v2*, const char*) {},
    .ddc_ci_allowed = [](void*, kde_output_device_v2*, uint32_t) {},
    .max_bits_per_color = [](void*, kde_output_device_v2*, uint32_t) {},
    .max_bits_per_color_range = [](void*, kde_output_device_v2*, uint32_t, uint32_t) {},
    .automatic_max_bits_per_color_limit = [](void*, kde_output_device_v2*, uint32_t) {},
    .edr_policy = [](void*, kde_output_device_v2*, uint32_t) {},
    .sharpness = [](void*, kde_output_device_v2*, uint32_t) {},
    .priority = [](void*, kde_output_device_v2*, uint32_t) {},
    .auto_brightness = [](void*, kde_output_device_v2*, uint32_t) {},
    .removed = [](void* data, kde_output_device_v2*) {
        auto* rec = static_cast<WaylandState::OutputDeviceRecord*>(data);
        rec->owner->handleOutputDeviceRemoved(rec);
    },
    .hdr_icc_profile_path = [](void*, kde_output_device_v2*, const char*) {},
    .hdr_color_profile_source = [](void*, kde_output_device_v2*, uint32_t) {},
    .abm_level = [](void*, kde_output_device_v2*, uint32_t) {},
};

const kde_output_device_registry_v2_listener kOutputDeviceRegListener = {
    .finished = [](void*, kde_output_device_registry_v2*) {},
    .output = [](void* data, kde_output_device_registry_v2*, kde_output_device_v2* dev) {
        static_cast<WaylandState*>(data)->handleOutputDeviceAdded(dev);
    },
};

// --- virtual desktop listeners ---
const org_kde_plasma_virtual_desktop_listener kVirtualDesktopListener = {
    .desktop_id = [](void* data, org_kde_plasma_virtual_desktop*, const char* id) {
        if (id)
            static_cast<WaylandState::VirtualDesktopRecord*>(data)->id = id;
    },
    .name = [](void*, org_kde_plasma_virtual_desktop*, const char*) {},
    .activated = [](void* data, org_kde_plasma_virtual_desktop*) {
        static_cast<WaylandState::VirtualDesktopRecord*>(data)->active = true;
    },
    .deactivated = [](void* data, org_kde_plasma_virtual_desktop*) {
        static_cast<WaylandState::VirtualDesktopRecord*>(data)->active = false;
    },
    .done = [](void*, org_kde_plasma_virtual_desktop*) {},
    .removed = [](void* data, org_kde_plasma_virtual_desktop*) {
        auto* rec = static_cast<WaylandState::VirtualDesktopRecord*>(data);
        rec->owner->handleDesktopRemoved(rec->id.c_str());
    },
    .position = [](void*, org_kde_plasma_virtual_desktop*, uint32_t) {},
    .output_entered = [](void* data, org_kde_plasma_virtual_desktop*, const char*) {
        static_cast<WaylandState::VirtualDesktopRecord*>(data)->active = true;
    },
};

const org_kde_plasma_virtual_desktop_management_listener kVirtualDesktopMgrListener = {
    .desktop_created = [](void* data, org_kde_plasma_virtual_desktop_management*, const char* id, uint32_t) {
        static_cast<WaylandState*>(data)->handleDesktopCreated(id);
    },
    .desktop_removed = [](void* data, org_kde_plasma_virtual_desktop_management*, const char* id) {
        static_cast<WaylandState*>(data)->handleDesktopRemoved(id);
    },
    .done = [](void*, org_kde_plasma_virtual_desktop_management*) {},
    .rows = [](void*, org_kde_plasma_virtual_desktop_management*, uint32_t) {},
};

// --- plasma window management listeners ---
const org_kde_plasma_window_listener kPlasmaWindowListener = {
    .title_changed = [](void* data, org_kde_plasma_window*, const char* title) {
        static_cast<WaylandState::WindowRecord*>(data)->info.title = title ? title : "";
    },
    .app_id_changed = [](void* data, org_kde_plasma_window*, const char* appId) {
        static_cast<WaylandState::WindowRecord*>(data)->info.appId = appId ? appId : "";
    },
    .state_changed = [](void* data, org_kde_plasma_window*, uint32_t flags) {
        static_cast<WaylandState::WindowRecord*>(data)->info.state = flags;
    },
    .virtual_desktop_changed = [](void*, org_kde_plasma_window*, int32_t) {},
    .themed_icon_name_changed = [](void*, org_kde_plasma_window*, const char*) {},
    .unmapped = [](void* data, org_kde_plasma_window*) {
        auto* rec = static_cast<WaylandState::WindowRecord*>(data);
        rec->owner->handleWindowUnmapped(rec);
    },
    .initial_state = [](void* data, org_kde_plasma_window*) {
        static_cast<WaylandState::WindowRecord*>(data)->info.initialStateDone = true;
    },
    .parent_window = [](void*, org_kde_plasma_window*, org_kde_plasma_window*) {},
    .geometry = [](void* data, org_kde_plasma_window*, int32_t x, int32_t y, uint32_t w, uint32_t h) {
        auto& g = static_cast<WaylandState::WindowRecord*>(data)->info.geometry;
        g = {.x = static_cast<double>(x), .y = static_cast<double>(y),
             .width = static_cast<double>(w), .height = static_cast<double>(h)};
    },
    .icon_changed = [](void*, org_kde_plasma_window*) {},
    .pid_changed = [](void* data, org_kde_plasma_window*, uint32_t pid) {
        static_cast<WaylandState::WindowRecord*>(data)->info.pid = pid;
    },
    .virtual_desktop_entered = [](void* data, org_kde_plasma_window*, const char* id) {
        if (!id) return;
        auto& vds = static_cast<WaylandState::WindowRecord*>(data)->info.virtualDesktops;
        if (std::find(vds.begin(), vds.end(), id) == vds.end())
            vds.emplace_back(id);
    },
    .virtual_desktop_left = [](void* data, org_kde_plasma_window*, const char* id) {
        if (!id) return;
        auto& vds = static_cast<WaylandState::WindowRecord*>(data)->info.virtualDesktops;
        std::erase(vds, std::string(id));
    },
    .application_menu = [](void*, org_kde_plasma_window*, const char*, const char*) {},
    .activity_entered = [](void*, org_kde_plasma_window*, const char*) {},
    .activity_left = [](void*, org_kde_plasma_window*, const char*) {},
    .resource_name_changed = [](void* data, org_kde_plasma_window*, const char* name) {
        static_cast<WaylandState::WindowRecord*>(data)->info.resourceName = name ? name : "";
    },
    .client_geometry = [](void* data, org_kde_plasma_window*, int32_t x, int32_t y, uint32_t w, uint32_t h) {
        auto& info = static_cast<WaylandState::WindowRecord*>(data)->info;
        info.clientGeometry = {.x = static_cast<double>(x), .y = static_cast<double>(y),
                               .width = static_cast<double>(w), .height = static_cast<double>(h)};
        info.hasClientGeometry = (w > 0 && h > 0);
    },
    .mapped = [](void* data, org_kde_plasma_window*) {
        static_cast<WaylandState::WindowRecord*>(data)->info.mapped = true;
    },
    .resource_class_changed = [](void*, org_kde_plasma_window*, const char*) {},
};

const org_kde_plasma_stacking_order_listener kStackingOrderListener = {
    .window = [](void* data, org_kde_plasma_stacking_order*, const char* uuid) {
        if (uuid)
            static_cast<WaylandState::StackingOrderRequest*>(data)->uuids.emplace_back(uuid);
    },
    .done = [](void* data, org_kde_plasma_stacking_order*) {
        auto* req = static_cast<WaylandState::StackingOrderRequest*>(data);
        req->owner->finishStackingOrderRequest(req);
    },
};

const org_kde_plasma_window_management_listener kWindowMgrListener = {
    .show_desktop_changed = [](void*, org_kde_plasma_window_management*, uint32_t) {},
    .window = [](void*, org_kde_plasma_window_management*, uint32_t) {},
    .stacking_order_changed = [](void*, org_kde_plasma_window_management*, wl_array*) {},
    .stacking_order_uuid_changed = [](void* data, org_kde_plasma_window_management*, const char* uuids) {
        static_cast<WaylandState*>(data)->handleStackingOrderUuidChanged(uuids);
    },
    .window_with_uuid = [](void* data, org_kde_plasma_window_management*, uint32_t, const char* uuid) {
        static_cast<WaylandState*>(data)->handleWindowWithUuid(uuid);
    },
    .stacking_order_changed_2 = [](void* data, org_kde_plasma_window_management*) {
        static_cast<WaylandState*>(data)->handleStackingOrderChanged2();
    },
};

const wl_registry_listener kRegistryListener = {
    .global = [](void* data, wl_registry*, uint32_t name, const char* interface, uint32_t version) {
        static_cast<WaylandState*>(data)->handleGlobal(name, interface, version);
    },
    .global_remove = [](void* data, wl_registry*, uint32_t name) {
        static_cast<WaylandState*>(data)->handleGlobalRemove(name);
    },
};

} // namespace

bool PlasmaWindow::isActive() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE) != 0; }
bool PlasmaWindow::isMinimized() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_MINIMIZED) != 0; }
bool PlasmaWindow::isFullscreen() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_FULLSCREEN) != 0; }
bool PlasmaWindow::isOnAllDesktops() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ON_ALL_DESKTOPS) != 0; }
bool PlasmaWindow::isShaded() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SHADED) != 0; }
bool PlasmaWindow::skipTaskbar() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPTASKBAR) != 0; }
bool PlasmaWindow::skipSwitcher() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_SKIPSWITCHER) != 0; }
bool PlasmaWindow::excludeFromCapture() const { return (state & ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_EXCLUDE_FROM_CAPTURE) != 0; }

WaylandState::WaylandState(QObject* parent) : QObject(parent) {}

WaylandState::~WaylandState() {
    disconnectFromDisplay();
}

bool WaylandState::connectToDisplay(std::string* errorOut) {
    disconnectFromDisplay();

    m_display = wl_display_connect(nullptr);
    if (!m_display) {
        if (errorOut) *errorOut = "could not connect to Wayland display";
        return false;
    }

    m_registry = wl_display_get_registry(m_display);
    wl_registry_add_listener(m_registry, &kRegistryListener, this);

    // Three roundtrips: 1) discover globals, 2) receive outputs/windows/desktops, 3) receive properties & stacking order.
    wl_display_roundtrip(m_display);
    wl_display_roundtrip(m_display);
    wl_display_roundtrip(m_display);

    const int fd = wl_display_get_fd(m_display);
    if (fd >= 0) {
        m_notifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read, this);
        connect(m_notifier.get(), &QSocketNotifier::activated, this, &WaylandState::onWaylandReadable);
    }
    return true;
}

void WaylandState::disconnectFromDisplay() {
    m_notifier.reset();
    for (auto& req : m_pendingStacking) {
        if (req && req->proxy)
            org_kde_plasma_stacking_order_destroy(req->proxy);
    }
    m_pendingStacking.clear();

    for (auto& [_, w] : m_windows) {
        if (w && w->proxy)
            org_kde_plasma_window_destroy(w->proxy);
    }
    m_windows.clear();

    for (auto& [_, d] : m_desktops) {
        if (d && d->proxy)
            org_kde_plasma_virtual_desktop_destroy(d->proxy);
    }
    m_desktops.clear();

    for (auto& dev : m_outputDevices) {
        if (dev && dev->device)
            kde_output_device_v2_release(dev->device);
    }
    m_outputDevices.clear();

    for (auto& [_, out] : m_outputs) {
        if (out && out->xdgOutput)
            zxdg_output_v1_destroy(out->xdgOutput);
        if (out && out->wlOutput)
            wl_output_destroy(out->wlOutput);
    }
    m_outputs.clear();

    if (m_fakeInput) {
        org_kde_kwin_fake_input_destroy(m_fakeInput);
        m_fakeInput = nullptr;
        m_fakeInputAuthenticated = false;
    }
    if (m_screencast) {
        zkde_screencast_unstable_v1_destroy(m_screencast);
        m_screencast = nullptr;
    }
    if (m_winMgr) {
        org_kde_plasma_window_management_destroy(m_winMgr);
        m_winMgr = nullptr;
    }
    if (m_vdMgr) {
        org_kde_plasma_virtual_desktop_management_destroy(m_vdMgr);
        m_vdMgr = nullptr;
    }
    if (m_outputDeviceReg) {
        kde_output_device_registry_v2_stop(m_outputDeviceReg);
        m_outputDeviceReg = nullptr;
    }
    if (m_xdgOutputMgr) {
        zxdg_output_manager_v1_destroy(m_xdgOutputMgr);
        m_xdgOutputMgr = nullptr;
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
    if (m_display) {
        wl_display_disconnect(m_display);
        m_display = nullptr;
    }
}

void WaylandState::flush() {
    if (m_display)
        wl_display_flush(m_display);
}

void WaylandState::roundtrip() {
    if (m_display)
        wl_display_roundtrip(m_display);
}

void WaylandState::onWaylandReadable() {
    if (!m_display)
        return;
    while (wl_display_prepare_read(m_display) != 0) {
        if (wl_display_dispatch_pending(m_display) < 0) {
            if (m_notifier)
                m_notifier->setEnabled(false);
            return;
        }
    }
    if (wl_display_flush(m_display) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(m_display);
        if (m_notifier)
            m_notifier->setEnabled(false);
        return;
    }
    pollfd pfd {wl_display_get_fd(m_display), POLLIN, 0};
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        if (wl_display_read_events(m_display) < 0) {
            if (m_notifier)
                m_notifier->setEnabled(false);
            return;
        }
    } else {
        wl_display_cancel_read(m_display);
    }
    if (wl_display_dispatch_pending(m_display) < 0) {
        if (m_notifier)
            m_notifier->setEnabled(false);
    }
}

void WaylandState::handleGlobal(std::uint32_t name, const char* interface, std::uint32_t version) {
    if (!interface)
        return;

    if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto rec = std::make_unique<OutputRecord>();
        rec->owner = this;
        rec->globalName = name;
        rec->wlOutput = static_cast<wl_output*>(wl_registry_bind(m_registry, name, &wl_output_interface, std::min(version, 4u)));
        wl_output_add_listener(rec->wlOutput, &kWlOutputListener, rec.get());
        if (m_xdgOutputMgr)
            attachXdgOutput(*rec);
        m_outputs.emplace(name, std::move(rec));
    } else if (std::strcmp(interface, zxdg_output_manager_v1_interface.name) == 0 && !m_xdgOutputMgr) {
        m_xdgOutputMgr = static_cast<zxdg_output_manager_v1*>(
            wl_registry_bind(m_registry, name, &zxdg_output_manager_v1_interface, std::min(version, 3u)));
        for (auto& [_, out] : m_outputs) {
            if (out && !out->xdgOutput)
                attachXdgOutput(*out);
        }
    } else if (std::strcmp(interface, kde_output_device_registry_v2_interface.name) == 0 && !m_outputDeviceReg && version >= 21) {
        m_outputDeviceReg = static_cast<kde_output_device_registry_v2*>(
            wl_registry_bind(m_registry, name, &kde_output_device_registry_v2_interface, std::min(version, 21u)));
        kde_output_device_registry_v2_add_listener(m_outputDeviceReg, &kOutputDeviceRegListener, this);
    } else if (std::strcmp(interface, org_kde_plasma_virtual_desktop_management_interface.name) == 0 && !m_vdMgr) {
        m_vdMgr = static_cast<org_kde_plasma_virtual_desktop_management*>(
            wl_registry_bind(m_registry, name, &org_kde_plasma_virtual_desktop_management_interface, std::min(version, 4u)));
        org_kde_plasma_virtual_desktop_management_add_listener(m_vdMgr, &kVirtualDesktopMgrListener, this);
    } else if (std::strcmp(interface, org_kde_plasma_window_management_interface.name) == 0 && !m_winMgr && version >= 17) {
        m_winMgr = static_cast<org_kde_plasma_window_management*>(
            wl_registry_bind(m_registry, name, &org_kde_plasma_window_management_interface, std::min(version, 21u)));
        org_kde_plasma_window_management_add_listener(m_winMgr, &kWindowMgrListener, this);
    } else if (std::strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0 && !m_screencast) {
        m_screencast = static_cast<zkde_screencast_unstable_v1*>(
            wl_registry_bind(m_registry, name, &zkde_screencast_unstable_v1_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, org_kde_kwin_fake_input_interface.name) == 0 && !m_fakeInput && version >= 5) {
        m_fakeInput = static_cast<org_kde_kwin_fake_input*>(
            wl_registry_bind(m_registry, name, &org_kde_kwin_fake_input_interface, std::min(version, 6u)));
    }
}

void WaylandState::handleGlobalRemove(std::uint32_t name) {
    if (auto it = m_outputs.find(name); it != m_outputs.end()) {
        if (it->second->xdgOutput)
            zxdg_output_v1_destroy(it->second->xdgOutput);
        if (it->second->wlOutput)
            wl_output_destroy(it->second->wlOutput);
        m_outputs.erase(it);
    }
}

void WaylandState::attachXdgOutput(OutputRecord& rec) {
    if (!m_xdgOutputMgr || !rec.wlOutput || rec.xdgOutput)
        return;
    rec.xdgOutput = zxdg_output_manager_v1_get_xdg_output(m_xdgOutputMgr, rec.wlOutput);
    zxdg_output_v1_add_listener(rec.xdgOutput, &kXdgOutputListener, &rec);
}

void WaylandState::handleOutputDeviceAdded(kde_output_device_v2* dev) {
    auto rec = std::make_unique<OutputDeviceRecord>();
    rec->owner = this;
    rec->device = dev;
    kde_output_device_v2_add_listener(dev, &kOutputDeviceListener, rec.get());
    m_outputDevices.push_back(std::move(rec));
}

void WaylandState::handleOutputDeviceRemoved(OutputDeviceRecord* rec) {
    std::erase_if(m_outputDevices, [rec](const auto& item) {
        if (item.get() != rec)
            return false;
        if (item->device)
            kde_output_device_v2_release(item->device);
        return true;
    });
}

void WaylandState::handleDesktopCreated(const char* desktopId) {
    if (!desktopId || !*desktopId || !m_vdMgr)
        return;
    const std::string id(desktopId);
    if (m_desktops.contains(id))
        return;
    auto rec = std::make_unique<VirtualDesktopRecord>();
    rec->owner = this;
    rec->id = id;
    rec->proxy = org_kde_plasma_virtual_desktop_management_get_virtual_desktop(m_vdMgr, desktopId);
    org_kde_plasma_virtual_desktop_add_listener(rec->proxy, &kVirtualDesktopListener, rec.get());
    m_desktops.emplace(id, std::move(rec));
}

void WaylandState::handleDesktopRemoved(const char* desktopId) {
    if (!desktopId)
        return;
    if (auto it = m_desktops.find(desktopId); it != m_desktops.end()) {
        if (it->second->proxy)
            org_kde_plasma_virtual_desktop_destroy(it->second->proxy);
        m_desktops.erase(it);
    }
}

void WaylandState::handleWindowWithUuid(const char* uuid) {
    if (!uuid || !*uuid || !m_winMgr)
        return;
    const std::string key(uuid);
    if (m_windows.contains(key))
        return;
    auto rec = std::make_unique<WindowRecord>();
    rec->owner = this;
    rec->info.uuid = key;
    rec->proxy = org_kde_plasma_window_management_get_window_by_uuid(m_winMgr, uuid);
    org_kde_plasma_window_add_listener(rec->proxy, &kPlasmaWindowListener, rec.get());
    m_windows.emplace(key, std::move(rec));
}

void WaylandState::handleWindowUnmapped(WindowRecord* rec) {
    const std::string uuid = rec->info.uuid;
    if (auto it = m_windows.find(uuid); it != m_windows.end()) {
        if (it->second->proxy)
            org_kde_plasma_window_destroy(it->second->proxy);
        m_windows.erase(it);
    }
    std::erase(m_stackingOrder, uuid);
}

void WaylandState::handleStackingOrderChanged2() {
    if (!m_winMgr)
        return;
    auto req = std::make_unique<StackingOrderRequest>();
    req->owner = this;
    req->proxy = org_kde_plasma_window_management_get_stacking_order(m_winMgr);
    org_kde_plasma_stacking_order_add_listener(req->proxy, &kStackingOrderListener, req.get());
    m_pendingStacking.push_back(std::move(req));
}

void WaylandState::handleStackingOrderUuidChanged(const char* uuids) {
    if (!uuids)
        return;
    std::vector<std::string> parsed;
    std::istringstream iss(uuids);
    std::string token;
    while (std::getline(iss, token, ';')) {
        if (!token.empty())
            parsed.push_back(std::move(token));
    }
    m_stackingOrder = std::move(parsed);
}

void WaylandState::finishStackingOrderRequest(StackingOrderRequest* req) {
    m_stackingOrder = std::move(req->uuids);
    std::erase_if(m_pendingStacking, [req](const auto& item) {
        if (item.get() != req)
            return false;
        if (item->proxy)
            org_kde_plasma_stacking_order_destroy(item->proxy);
        return true;
    });
}

std::string WaylandState::activeOutputName() const {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return {};
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/KWin"),
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("activeOutputName"));
    const QDBusReply<QString> reply = bus.call(call, QDBus::Block, 500);
    return reply.isValid() ? reply.value().toStdString() : std::string{};
}

std::vector<PlasmaMonitor> WaylandState::monitors() const {
    const std::string activeName = activeOutputName();

    std::unordered_map<std::string, const OutputDeviceRecord*> devByName;
    for (const auto& dev : m_outputDevices) {
        if (dev && !dev->name.empty())
            devByName[dev->name] = dev.get();
    }

    std::vector<PlasmaMonitor> out;
    out.reserve(m_outputs.size());
    for (const auto& [_, rec] : m_outputs) {
        if (!rec || rec->name.empty())
            continue;
        PlasmaMonitor m;
        m.name = rec->name;
        m.wlOutput = rec->wlOutput;
        m.scale = rec->scale;
        m.transform = rec->transform;
        if (rec->hasXdgLogical && rec->logicalW > 0 && rec->logicalH > 0) {
            m.logicalGeometry = {
                .x = static_cast<double>(rec->logicalX),
                .y = static_cast<double>(rec->logicalY),
                .width = static_cast<double>(rec->logicalW),
                .height = static_cast<double>(rec->logicalH),
            };
        } else {
            const double inv = rec->scale > 0.0 ? (1.0 / rec->scale) : 1.0;
            m.logicalGeometry = {
                .x = static_cast<double>(rec->wlX),
                .y = static_cast<double>(rec->wlY),
                .width = static_cast<double>(rec->modeW) * inv,
                .height = static_cast<double>(rec->modeH) * inv,
            };
        }
        if (auto it = devByName.find(m.name); it != devByName.end()) {
            const auto* dev = it->second;
            if (!dev->enabled)
                continue;
            if (dev->scale > 0.0)
                m.scale = dev->scale;
            m.transform = dev->transform;
            m.hdrCapable = dev->hdrCapable;
            m.hdrEnabled = dev->hdrEnabled;
            m.sdrBrightnessNits = dev->sdrBrightnessNits;
        }
        m.focused = (!activeName.empty() && m.name == activeName);
        if (m.logicalGeometry.width > 0 && m.logicalGeometry.height > 0)
            out.push_back(std::move(m));
    }

    if (!out.empty() && std::none_of(out.begin(), out.end(), [](const auto& m) { return m.focused; }))
        out.front().focused = true;

    return out;
}

std::vector<PlasmaWindow> WaylandState::visibleWindows() const {
    std::unordered_set<std::string> activeDesktops;
    for (const auto& [id, d] : m_desktops) {
        if (d && d->active)
            activeDesktops.insert(id);
    }

    std::unordered_map<std::string, int> zRank;
    for (std::size_t i = 0; i < m_stackingOrder.size(); ++i)
        zRank[m_stackingOrder[i]] = static_cast<int>(i) + 1;

    std::vector<PlasmaWindow> result;
    result.reserve(m_windows.size());
    for (const auto& [uuid, rec] : m_windows) {
        if (!rec)
            continue;
        const auto& w = rec->info;
        if (!w.mapped || w.isMinimized() || w.isShaded() || w.excludeFromCapture())
            continue;
        if (isIgnoredAppWindow(w))
            continue;
        if (!isWindowOnCurrentDesktop(w, activeDesktops))
            continue;
        if (w.geometry.width <= 0.0 || w.geometry.height <= 0.0)
            continue;

        PlasmaWindow copy = w;
        if (auto it = zRank.find(uuid); it != zRank.end())
            copy.zIndex = it->second;
        result.push_back(std::move(copy));
    }

    // Sort bottom-to-top by zIndex (matching HyprCapture convention where higher zIndex is on top).
    std::sort(result.begin(), result.end(), [](const PlasmaWindow& a, const PlasmaWindow& b) {
        return a.zIndex < b.zIndex;
    });
    return result;
}

std::vector<PlasmaWindow> WaylandState::allWindows() const {
    std::vector<PlasmaWindow> result;
    result.reserve(m_windows.size());
    for (const auto& [_, rec] : m_windows) {
        if (!rec || !rec->info.mapped || isIgnoredAppWindow(rec->info))
            continue;
        result.push_back(rec->info);
    }
    return result;
}

std::optional<PlasmaWindow> WaylandState::findWindow(const std::string& uuid) const {
    if (auto it = m_windows.find(uuid); it != m_windows.end() && it->second)
        return it->second->info;
    return std::nullopt;
}

wl_output* WaylandState::findWlOutput(const std::string& name) const {
    for (const auto& [_, rec] : m_outputs) {
        if (rec && rec->name == name)
            return rec->wlOutput;
    }
    return nullptr;
}

bool WaylandState::sendFakeScrollAxis(double logicalX, double logicalY, double delta, bool horizontal) {
    if (!m_fakeInput || !m_display)
        return false;
    if (!m_fakeInputAuthenticated) {
        org_kde_kwin_fake_input_authenticate(m_fakeInput, "PlasmaCapture", "Scrolling screenshot input forwarding");
        m_fakeInputAuthenticated = true;
    }
    org_kde_kwin_fake_input_pointer_motion_absolute(m_fakeInput, wl_fixed_from_double(logicalX), wl_fixed_from_double(logicalY));
    // wl_pointer::axis: 0 = vertical_scroll, 1 = horizontal_scroll
    org_kde_kwin_fake_input_axis(m_fakeInput, horizontal ? 1u : 0u, wl_fixed_from_double(delta));
    wl_display_flush(m_display);
    return true;
}

} // namespace hyprcapture::plasma
