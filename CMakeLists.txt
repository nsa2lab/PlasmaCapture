cmake_minimum_required(VERSION 3.19)
project(PlasmaCapture VERSION "0.1.0" LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

option(BUILD_TESTING "Build optional tests" OFF)
include(CTest)
include(GNUInstallDirs)

set(HYPRCAPTURE_DEFAULT_HELPER_PATH "" CACHE FILEPATH "Optional trusted default path to plasmacapture-ui")
set(HYPRCAPTURE_TRUSTED_BIN_DIRS "" CACHE STRING "Colon-separated extra trusted program directories")

include(cmake/Dependencies.cmake)
include(cmake/OpenCV.cmake)

if(HYPRCAPTURE_DEFAULT_HELPER_PATH)
  add_compile_definitions(HYPRCAPTURE_DEFAULT_HELPER_PATH="${HYPRCAPTURE_DEFAULT_HELPER_PATH}")
endif()
if(HYPRCAPTURE_TRUSTED_BIN_DIRS)
  add_compile_definitions(HYPRCAPTURE_TRUSTED_BIN_DIRS="${HYPRCAPTURE_TRUSTED_BIN_DIRS}")
endif()

add_compile_options(
  -g
  -Wall
  -Wextra
  -Wno-unused-parameter
  -Wno-unused-value
  -Wno-missing-field-initializers
  -Wno-pointer-arith
)

# Helper function to locate Wayland protocol XMLs from system wayland-protocols or Qt6 Wayland protocols.
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
function(plasmacapture_find_wayland_xml out_var)
  set(${out_var} "" PARENT_SCOPE)
  foreach(candidate IN LISTS ARGN)
    if(EXISTS "${candidate}")
      set(${out_var} "${candidate}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
endfunction()

function(plasmacapture_add_wayland_protocol target name xml_path)
  set(hdr "${CMAKE_CURRENT_BINARY_DIR}/${name}-client.h")
  set(src "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c")
  add_custom_command(
    OUTPUT "${hdr}" "${src}"
    COMMAND ${WAYLAND_SCANNER} client-header "${xml_path}" "${hdr}"
    COMMAND ${WAYLAND_SCANNER} private-code "${xml_path}" "${src}"
    DEPENDS "${xml_path}"
    VERBATIM)
  target_sources(${target} PRIVATE "${hdr}" "${src}")
endfunction()

# Shared Plasma IPC & config library (Qt-free).
add_library(plasmacapture-ipc STATIC
  src/plasma/ipc.cpp
  src/plasma/config_store.cpp
  src/shared/config.cpp
  src/shared/trusted_path.cpp)
set_target_properties(plasmacapture-ipc PROPERTIES AUTOMOC OFF POSITION_INDEPENDENT_CODE ON)
target_include_directories(plasmacapture-ipc PUBLIC src)
target_link_libraries(plasmacapture-ipc PUBLIC nlohmann_json::nlohmann_json)

# Blocking shell pipeline CLI: plasmacapture-shot
add_executable(plasmacapture-shot src/shot/main.cpp)
set_target_properties(plasmacapture-shot PROPERTIES AUTOMOC OFF)
target_include_directories(plasmacapture-shot PRIVATE src)
target_link_libraries(plasmacapture-shot PRIVATE plasmacapture-ipc Threads::Threads)
install(TARGETS plasmacapture-shot RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

include(cmake/Ocr.cmake)
include(cmake/Translate.cmake)

# Native HDR presentation backdrop (standard Wayland color-management-v1, works natively on KWin 6!).
add_library(hyprcapture-hdr-backdrop STATIC
  src/ui/hdr_backdrop.cpp
  src/ui/hdr_gpu.cpp
  src/ui/hdr_shm.cpp
  src/ui/clipboard_utils.cpp
  src/shared/process_environment.cpp
  src/shared/trusted_path.cpp)
target_include_directories(hyprcapture-hdr-backdrop PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(hyprcapture-hdr-backdrop PUBLIC Qt6::Gui Threads::Threads PRIVATE plasmacapture-ipc)

find_package(Qt6GuiPrivate QUIET)
plasmacapture_find_wayland_xml(XML_COLOR_MGMT
  "${WAYLAND_PROTOCOLS_DIR}/staging/color-management/color-management-v1.xml"
  "/usr/share/qt6/wayland/protocols/color-management/color-management-v1.xml")
plasmacapture_find_wayland_xml(XML_VIEWPORTER
  "${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml"
  "/usr/share/qt6/wayland/protocols/viewporter/viewporter.xml")
plasmacapture_find_wayland_xml(XML_LINUX_DMABUF
  "${WAYLAND_PROTOCOLS_DIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml"
  "/usr/share/qt6/wayland/protocols/linux-dmabuf/linux-dmabuf-v1.xml")
plasmacapture_find_wayland_xml(XML_PRESENTATION
  "${WAYLAND_PROTOCOLS_DIR}/stable/presentation-time/presentation-time.xml"
  "/usr/share/qt6/wayland/protocols/presentation-time/presentation-time.xml")
plasmacapture_find_wayland_xml(XML_XDG_OUTPUT
  "${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
  "/usr/share/qt6/wayland/protocols/xdg-output/xdg-output-unstable-v1.xml")

if(NOT XML_XDG_OUTPUT)
  message(FATAL_ERROR "PlasmaCapture: xdg-output-unstable-v1.xml not found (install wayland-protocols or qt6-wayland)")
endif()

if(WAYLAND_CLIENT_FOUND AND WAYLAND_SCANNER AND TARGET Qt6::GuiPrivate AND
   XML_COLOR_MGMT AND XML_VIEWPORTER AND XML_LINUX_DMABUF AND XML_PRESENTATION)
  plasmacapture_add_wayland_protocol(hyprcapture-hdr-backdrop color-management "${XML_COLOR_MGMT}")
  plasmacapture_add_wayland_protocol(hyprcapture-hdr-backdrop viewporter "${XML_VIEWPORTER}")
  plasmacapture_add_wayland_protocol(hyprcapture-hdr-backdrop linux-dmabuf "${XML_LINUX_DMABUF}")
  plasmacapture_add_wayland_protocol(hyprcapture-hdr-backdrop presentation-time "${XML_PRESENTATION}")
  target_include_directories(hyprcapture-hdr-backdrop PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(hyprcapture-hdr-backdrop PRIVATE HYPRCAPTURE_HDR_WAYLAND=1)
  target_link_libraries(hyprcapture-hdr-backdrop PRIVATE Qt6::GuiPrivate PkgConfig::WAYLAND_CLIENT)
  pkg_check_modules(HDR_GPU QUIET IMPORTED_TARGET gbm libdrm egl glesv2)
  if(HDR_GPU_FOUND)
    target_compile_definitions(hyprcapture-hdr-backdrop PRIVATE HYPRCAPTURE_HDR_DMABUF=1)
    target_link_libraries(hyprcapture-hdr-backdrop PRIVATE PkgConfig::HDR_GPU)
  endif()
else()
  message(WARNING "Wayland HDR presentation unavailable; overlay uses an SDR fallback")
endif()

option(HYPRCAPTURE_GAINMAP_HEIC "Build SDR-compatible HDR HEIC with ISO gain maps" ON)
add_library(hyprcapture-hdr STATIC src/ui/hdr_image.cpp)
target_include_directories(hyprcapture-hdr PUBLIC src)
target_link_libraries(hyprcapture-hdr PUBLIC Qt6::Gui)
if(HYPRCAPTURE_GAINMAP_HEIC)
  include(cmake/UltraHDR.cmake)
  target_compile_definitions(hyprcapture-hdr PRIVATE HYPRCAPTURE_HAVE_ULTRAHDR=1)
  target_link_libraries(hyprcapture-hdr PRIVATE ${HYPRCAPTURE_ULTRAHDR_TARGET})
endif()
target_link_libraries(hyprcapture-hdr-backdrop PRIVATE hyprcapture-hdr)

include_directories(${OpenCV_INCLUDE_DIRS})

# Live OCR text overlay library shared by annotation editor.
add_library(hyprcapture-live-text STATIC
  src/ui/live_text_layer.cpp
  src/ui/live_text_layout.cpp
  src/ui/clipboard_utils.cpp
  src/ui/screenshot_notification.cpp
  src/ui/i18n.cpp)
target_include_directories(hyprcapture-live-text PUBLIC src)
target_link_libraries(hyprcapture-live-text PUBLIC hyprcapture-ocr hyprcapture-translate hyprcapture-hdr Qt6::Widgets Qt6::Svg Threads::Threads PRIVATE plasmacapture-ipc)

# Main KDE Plasma 6 daemon + CLI: plasmacapture
add_executable(plasmacapture
  src/plasma/cli_main.cpp
  src/plasma/daemon.cpp
  src/plasma/wayland_state.cpp
  src/plasma/screenshot2.cpp
  src/plasma/session_lock.cpp
  src/plasma/pipewire_capture.cpp
  src/plasma/recorder.cpp
  src/plasma/scroll_session.cpp
  src/plugin/audio_session.cpp
  src/plugin/recording_state.cpp
  src/plugin/timestamped_rgba.cpp
  src/plugin/timing.cpp
  src/plugin/window_stream.cpp
  src/plugin/window_stream_sender.cpp
  src/shared/process_environment.cpp
  src/shared/protocol.cpp
  src/shared/supervised_process.cpp
)
plasmacapture_add_wayland_protocol(plasmacapture xdg-output "${XML_XDG_OUTPUT}")
plasmacapture_add_wayland_protocol(plasmacapture plasma-window-management "${CMAKE_CURRENT_SOURCE_DIR}/protocols/plasma-window-management.xml")
plasmacapture_add_wayland_protocol(plasmacapture org-kde-plasma-virtual-desktop "${CMAKE_CURRENT_SOURCE_DIR}/protocols/org-kde-plasma-virtual-desktop.xml")
plasmacapture_add_wayland_protocol(plasmacapture zkde-screencast-unstable-v1 "${CMAKE_CURRENT_SOURCE_DIR}/protocols/zkde-screencast-unstable-v1.xml")
plasmacapture_add_wayland_protocol(plasmacapture kde-output-device-v2 "${CMAKE_CURRENT_SOURCE_DIR}/protocols/kde-output-device-v2.xml")
plasmacapture_add_wayland_protocol(plasmacapture fake-input "${CMAKE_CURRENT_SOURCE_DIR}/protocols/fake-input.xml")

target_include_directories(plasmacapture PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(plasmacapture PRIVATE
  plasmacapture-ipc
  hyprcapture-translate
  Qt6::Core
  Qt6::Gui
  Qt6::DBus
  PkgConfig::WAYLAND_CLIENT
  PkgConfig::PIPEWIRE
  PkgConfig::FFMPEG_MUX
  nlohmann_json::nlohmann_json
  Threads::Threads)
find_package(KF6GuiAddons QUIET)
if(KF6GuiAddons_FOUND)
  target_compile_definitions(plasmacapture PRIVATE PLASMACAPTURE_HAVE_KGUIADDONS=1)
  target_link_libraries(plasmacapture PRIVATE KF6::GuiAddons)
  message(STATUS "PlasmaCapture: persistent Wayland clipboard enabled via KF6::GuiAddons (KSystemClipboard)")
else()
  message(WARNING "KF6GuiAddons not found; daemon clipboard will use QClipboard fallback")
endif()
target_link_options(plasmacapture PRIVATE -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)

# Interactive Qt6 + LayerShellQt overlay, editor, pin, thumbnail, scroll stitcher & audio helper: plasmacapture-ui
add_executable(plasmacapture-ui
  src/audio/helper.cpp
  src/audio/echo_source.cpp
  src/audio/aec_policy.cpp
  src/ui/main.cpp
  src/ui/session_lock_guard.cpp
  src/ui/clipboard_utils.cpp
  src/ui/capture_overlay.cpp
  src/ui/capture_output.cpp
  src/ui/shot_result.cpp
  src/ui/scroll_stitcher.cpp
  src/plugin/window_stream.cpp
  src/ui/scroll_capture.cpp
  src/ui/annotation_editor.cpp
  src/ui/pinned_image.cpp
  src/ui/i18n.cpp
  src/ui/remembered_settings.cpp
  src/ui/overlay_paint.cpp
  src/ui/result_thumbnail.cpp
  src/ui/screenshot_notification.cpp
  src/ui/watermark.cpp
  src/shared/process_environment.cpp
  src/shared/protocol.cpp
)
target_include_directories(plasmacapture-ui PRIVATE src ${GIO_INCLUDE_DIRS})
target_link_directories(plasmacapture-ui PRIVATE ${GIO_LIBRARY_DIRS})
target_link_libraries(plasmacapture-ui PRIVATE
  plasmacapture-ipc
  hyprcapture-hdr
  hyprcapture-hdr-backdrop
  hyprcapture-live-text
  ${OpenCV_LIBS}
  Qt6::Network
  Qt6::Core
  Qt6::Gui
  Qt6::Widgets
  Qt6::Svg
  Qt6::DBus
  LayerShellQt::Interface
  nlohmann_json::nlohmann_json
  ${GIO_LIBRARIES}
  PkgConfig::PULSE
  PkgConfig::PIPEWIRE)
target_link_options(plasmacapture-ui PRIVATE -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
set_target_properties(plasmacapture-ui PROPERTIES
  BUILD_WITH_INSTALL_RPATH ON
  INSTALL_RPATH "\$ORIGIN:\$ORIGIN/../lib/plasmacapture")

# Optional DTLN-AEC PipeWire acoustic echo cancellation worker.
add_library(hyprcapture-dtln STATIC src/audio/dtln.cpp src/audio/dtln_stream.cpp)
set_target_properties(hyprcapture-dtln PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(hyprcapture-dtln PUBLIC src)
target_link_libraries(hyprcapture-dtln PUBLIC PkgConfig::FFTW PkgConfig::SWRESAMPLE ${CMAKE_DL_LIBS})

add_library(spa-aec-dtln SHARED src/audio/dtln_spa.cpp)
target_link_libraries(spa-aec-dtln PRIVATE hyprcapture-dtln PkgConfig::PIPEWIRE)

add_executable(plasmacapture-aec src/audio/aec_worker.cpp src/audio/aec_policy.cpp)
pkg_get_variable(HYPRCAPTURE_SPA_PLUGIN_DIR libspa-0.2 plugindir)
target_compile_definitions(plasmacapture-aec PRIVATE HYPRCAPTURE_SPA_PLUGIN_DIR="${HYPRCAPTURE_SPA_PLUGIN_DIR}")
target_link_libraries(plasmacapture-aec PRIVATE hyprcapture-dtln Qt6::Core Qt6::Network PkgConfig::PIPEWIRE)
qt_add_resources(plasmacapture-aec "aec-golden" PREFIX "/aec" BASE "resources/aec"
  FILES resources/aec/golden-256.qz resources/aec/golden-512.qz)

install(TARGETS plasmacapture plasmacapture-ui plasmacapture-aec RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS spa-aec-dtln LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/plasmacapture)
install(FILES packaging/org.plasmacapture.PlasmaCapture.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES packaging/plasmacapture.service DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/user)
install(DIRECTORY resources/licenses/ DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/plasmacapture)
