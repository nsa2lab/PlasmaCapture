find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_package(PNG REQUIRED)
find_package(Threads REQUIRED)

option(PLASMACAPTURE_ENABLE_SCENE_OCR "Enable native offline ONNX Runtime PP-OCRv5 scene-text OCR engine" ON)

set(PLASMACAPTURE_HAVE_ONNXRUNTIME 0)
set(PLASMACAPTURE_ONNXRUNTIME_LIBS "")
set(PLASMACAPTURE_ONNXRUNTIME_INCLUDE_DIR "")

if(PLASMACAPTURE_ENABLE_SCENE_OCR AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  include(FetchContent)

  FetchContent_Declare(plasmacapture_onnxruntime
    URL https://github.com/microsoft/onnxruntime/releases/download/v1.32.0/onnxruntime-linux-x64-1.32.0.tgz
    URL_HASH SHA256=bb169b7e374731730d2ae406fb39de7be4b315f413a9132efe896261c31bb503)

  FetchContent_GetProperties(plasmacapture_onnxruntime)
  if(NOT plasmacapture_onnxruntime_POPULATED)
    FetchContent_Populate(plasmacapture_onnxruntime)
  endif()

  set(_ort_root "${plasmacapture_onnxruntime_SOURCE_DIR}")
  if(EXISTS "${_ort_root}/include/onnxruntime_cxx_api.h" AND EXISTS "${_ort_root}/lib/libonnxruntime.so")
    set(PLASMACAPTURE_HAVE_ONNXRUNTIME 1)
    set(PLASMACAPTURE_ONNXRUNTIME_INCLUDE_DIR "${_ort_root}/include")

    file(GLOB _ort_so_files LIST_DIRECTORIES false "${_ort_root}/lib/libonnxruntime.so*")
    file(COPY ${_ort_so_files} DESTINATION "${CMAKE_BINARY_DIR}")

    add_library(plasmacapture_onnxruntime_shared SHARED IMPORTED GLOBAL)
    set_target_properties(plasmacapture_onnxruntime_shared PROPERTIES
      IMPORTED_LOCATION "${CMAKE_BINARY_DIR}/libonnxruntime.so"
      INTERFACE_INCLUDE_DIRECTORIES "${PLASMACAPTURE_ONNXRUNTIME_INCLUDE_DIR}")
    set(PLASMACAPTURE_ONNXRUNTIME_LIBS plasmacapture_onnxruntime_shared)

    include(GNUInstallDirs)
    install(FILES ${_ort_so_files} DESTINATION ${CMAKE_INSTALL_LIBDIR}/plasmacapture)
    message(STATUS "PlasmaCapture: native offline ONNX Runtime v1.32.0 enabled for scene-text OCR")
  else()
    message(WARNING "PlasmaCapture: ONNX Runtime archive missing expected headers/libraries; scene-text OCR disabled")
  endif()
endif()

add_library(hyprcapture-ocr STATIC
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/ocr_api.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/ocr_engine.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/ocr_scene.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/ocr_result.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/ocr_refine.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/config.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/process_environment.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/supervised_process.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/trusted_path.cpp)
set_target_properties(hyprcapture-ocr PROPERTIES POSITION_INDEPENDENT_CODE ON AUTOMOC OFF)
target_include_directories(hyprcapture-ocr PUBLIC ${CMAKE_CURRENT_LIST_DIR}/../src)
target_include_directories(hyprcapture-ocr SYSTEM PRIVATE ${OpenCV_INCLUDE_DIRS})
target_link_libraries(hyprcapture-ocr PUBLIC
  nlohmann_json::nlohmann_json
  OpenSSL::Crypto
  ICU::uc
  ICU::i18n
  PRIVATE
  PNG::PNG
  ${OpenCV_LIBS}
  Threads::Threads)

if(PLASMACAPTURE_HAVE_ONNXRUNTIME)
  target_compile_definitions(hyprcapture-ocr PRIVATE PLASMACAPTURE_HAVE_ONNXRUNTIME=1)
  target_include_directories(hyprcapture-ocr SYSTEM PRIVATE "${PLASMACAPTURE_ONNXRUNTIME_INCLUDE_DIR}")
  target_link_libraries(hyprcapture-ocr PUBLIC ${PLASMACAPTURE_ONNXRUNTIME_LIBS})
endif()

add_executable(plasmacapture-ocr-cli
  ${CMAKE_CURRENT_LIST_DIR}/../src/ocr/main.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/plasma/config_store.cpp)
set_target_properties(plasmacapture-ocr-cli PROPERTIES
  OUTPUT_NAME plasmacapture-ocr
  AUTOMOC OFF
  BUILD_WITH_INSTALL_RPATH ON
  INSTALL_RPATH "\$ORIGIN:\$ORIGIN/../lib/plasmacapture")
target_include_directories(plasmacapture-ocr-cli PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../src)
target_link_libraries(plasmacapture-ocr-cli PRIVATE hyprcapture-ocr)

include(GNUInstallDirs)
install(TARGETS plasmacapture-ocr-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
