#pragma once

#include "shared/protocol.hpp"

#include <QObject>
#include <QSocketNotifier>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct wl_display;
struct wl_registry;
struct wl_output;
struct zxdg_output_manager_v1;
struct zxdg_output_v1;
struct kde_output_device_registry_v2;
struct kde_output_device_v2;
struct org_kde_plasma_virtual_desktop_management;
struct org_kde_plasma_virtual_desktop;
struct org_kde_plasma_window_management;
struct org_kde_plasma_window;
struct org_kde_plasma_stacking_order;
struct zkde_screencast_unstable_v1;
struct org_kde_kwin_fake_input;

namespace hyprcapture::plasma {

struct PlasmaMonitor {
    std::string name;
    Rect        logicalGeometry;
    double      scale = 1.0;
    int         transform = 0;
    bool        focused = false;
    bool        hdrCapable = false;
    bool        hdrEnabled = false;
    double      sdrBrightnessNits = 203.0;
    wl_output*  wlOutput = nullptr;
};

struct PlasmaWindow {
    std::string              uuid;
    std::string              title;
    std::string              appId;
    std::string              resourceName;
    std::uint32_t            pid = 0;
    Rect                     geometry;       // frame geometry
    Rect                     clientGeometry; // content geometry (without SSD)
    bool                     hasClientGeometry = false;
    std::uint32_t            state = 0;
    std::vector<std::string> virtualDesktops;
    bool                     initialStateDone = false;
    bool                     mapped = true;
    int                      zIndex = 0;

    [[nodiscard]] bool isActive() const;
    [[nodiscard]] bool isMinimized() const;
    [[nodiscard]] bool isFullscreen() const;
    [[nodiscard]] bool isOnAllDesktops() const;
    [[nodiscard]] bool isShaded() const;
    [[nodiscard]] bool skipTaskbar() const;
    [[nodiscard]] bool skipSwitcher() const;
    [[nodiscard]] bool excludeFromCapture() const;
};

class WaylandState final : public QObject {
    Q_OBJECT
  public:
    explicit WaylandState(QObject* parent = nullptr);
    ~WaylandState() override;

    bool connectToDisplay(std::string* errorOut = nullptr);
    void disconnectFromDisplay();

    void flush();
    void roundtrip();

    [[nodiscard]] bool                       connected() const { return m_display != nullptr; }
    [[nodiscard]] wl_display*                display() const { return m_display; }
    [[nodiscard]] zkde_screencast_unstable_v1* screencastManager() const { return m_screencast; }

    [[nodiscard]] std::vector<PlasmaMonitor>  monitors() const;
    [[nodiscard]] std::vector<PlasmaWindow>   visibleWindows() const;
    [[nodiscard]] std::vector<PlasmaWindow>   allWindows() const;
    [[nodiscard]] std::optional<PlasmaWindow> findWindow(const std::string& uuid) const;
    [[nodiscard]] wl_output*                  findWlOutput(const std::string& name) const;
    [[nodiscard]] std::string                 activeOutputName() const;

    // Scroll input injection via org_kde_kwin_fake_input for scrolling screenshots.
    bool sendFakeScrollAxis(double logicalX, double logicalY, double delta, bool horizontal = false);

  private Q_SLOTS:
    void onWaylandReadable();

  public:
    struct OutputRecord {
        WaylandState*   owner = nullptr;
        std::uint32_t   globalName = 0;
        wl_output*      wlOutput = nullptr;
        zxdg_output_v1* xdgOutput = nullptr;
        std::string     name;
        int             wlX = 0;
        int             wlY = 0;
        int             modeW = 0;
        int             modeH = 0;
        int             logicalX = 0;
        int             logicalY = 0;
        int             logicalW = 0;
        int             logicalH = 0;
        bool            hasXdgLogical = false;
        double          scale = 1.0;
        int             transform = 0;
    };

    struct OutputDeviceRecord {
        WaylandState*        owner = nullptr;
        kde_output_device_v2* device = nullptr;
        std::string          name;
        bool                 enabled = true;
        double               scale = 1.0;
        int                  transform = 0;
        bool                 hdrCapable = false;
        bool                 hdrEnabled = false;
        double               sdrBrightnessNits = 203.0;
    };

    struct VirtualDesktopRecord {
        WaylandState*                  owner = nullptr;
        org_kde_plasma_virtual_desktop* proxy = nullptr;
        std::string                    id;
        bool                           active = false;
    };

    struct WindowRecord {
        WaylandState*          owner = nullptr;
        org_kde_plasma_window* proxy = nullptr;
        PlasmaWindow           info;
    };

    struct StackingOrderRequest {
        WaylandState*                  owner = nullptr;
        org_kde_plasma_stacking_order* proxy = nullptr;
        std::vector<std::string>       uuids;
    };

    void handleGlobal(std::uint32_t name, const char* interface, std::uint32_t version);
    void handleGlobalRemove(std::uint32_t name);
    void attachXdgOutput(OutputRecord& rec);
    void handleOutputDeviceAdded(kde_output_device_v2* dev);
    void handleOutputDeviceRemoved(OutputDeviceRecord* rec);
    void handleDesktopCreated(const char* desktopId);
    void handleDesktopRemoved(const char* desktopId);
    void handleWindowWithUuid(const char* uuid);
    void handleWindowUnmapped(WindowRecord* rec);
    void handleStackingOrderChanged2();
    void handleStackingOrderUuidChanged(const char* uuids);
    void finishStackingOrderRequest(StackingOrderRequest* req);

  private:
    wl_display*                                m_display = nullptr;
    wl_registry*                               m_registry = nullptr;
    zxdg_output_manager_v1*                    m_xdgOutputMgr = nullptr;
    kde_output_device_registry_v2*             m_outputDeviceReg = nullptr;
    org_kde_plasma_virtual_desktop_management* m_vdMgr = nullptr;
    org_kde_plasma_window_management*          m_winMgr = nullptr;
    zkde_screencast_unstable_v1*               m_screencast = nullptr;
    org_kde_kwin_fake_input*                   m_fakeInput = nullptr;
    bool                                       m_fakeInputAuthenticated = false;
    std::unique_ptr<QSocketNotifier>           m_notifier;

    std::unordered_map<std::uint32_t, std::unique_ptr<OutputRecord>>     m_outputs;
    std::vector<std::unique_ptr<OutputDeviceRecord>>                     m_outputDevices;
    std::unordered_map<std::string, std::unique_ptr<VirtualDesktopRecord>> m_desktops;
    std::unordered_map<std::string, std::unique_ptr<WindowRecord>>       m_windows;
    std::vector<std::string>                                             m_stackingOrder;
    std::vector<std::unique_ptr<StackingOrderRequest>>                   m_pendingStacking;
};

} // namespace hyprcapture::plasma
