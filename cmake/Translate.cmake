find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)

option(PLASMACAPTURE_ENABLE_CTRANSLATE2 "Build native static CTranslate2 + SentencePiece offline NMT engine" ON)

if(PLASMACAPTURE_ENABLE_CTRANSLATE2)
  include(FetchContent)

  FetchContent_Declare(plasmacapture_sentencepiece
    URL https://codeload.github.com/google/sentencepiece/tar.gz/refs/tags/v0.2.1
    URL_HASH SHA256=c1a59e9259c9653ad0ade653dadff074cd31f0a6ff2a11316f67bee4189a8f1b)

  FetchContent_Declare(plasmacapture_ctranslate2
    URL https://codeload.github.com/OpenNMT/CTranslate2/tar.gz/refs/tags/v4.9.2
    URL_HASH SHA256=6254246a1aa005b037d364867cfd7905c0582dcd82375a22fa8a0029d6390653)

  FetchContent_Declare(plasmacapture_ct2_spdlog
    URL https://codeload.github.com/gabime/spdlog/tar.gz/76fb40d95455f249bd70824ecfcae7a8f0930fa3
    URL_HASH SHA256=4530d53b86d45228a5b8982a8f4fe7d95d3ba8e1944858d3f663732c7e949cb7)

  FetchContent_Declare(plasmacapture_ct2_cpu_features
    URL https://codeload.github.com/google/cpu_features/tar.gz/8a494eb1e158ec2050e5f699a504fbc9b896a43b
    URL_HASH SHA256=9b2019dae7608630ab985129a5c3263fc788e4f82e26965a8d8c33b8c035802e)

  FetchContent_Declare(plasmacapture_ct2_ruy
    URL https://codeload.github.com/google/ruy/tar.gz/363f252289fb7a1fba1703d99196524698cb884d
    URL_HASH SHA256=3c2181c9134896784d5d0494e2638c43127de4da2ddf81b3a64c06311fb17432)

  FetchContent_Declare(plasmacapture_ct2_cpuinfo
    URL https://codeload.github.com/pytorch/cpuinfo/tar.gz/082deffc80ce517f81dc2f3aebe6ba671fcd09c9
    URL_HASH SHA256=4379348ec3127b37e854a0a66f85ea1d3c606e5f3a6dce235dc9c69ce663c026)

  function(plasmacapture_build_translate_deps)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    set(CMAKE_AUTOMOC OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)

    foreach(dep IN ITEMS
      plasmacapture_sentencepiece
      plasmacapture_ctranslate2
      plasmacapture_ct2_spdlog
      plasmacapture_ct2_cpu_features
      plasmacapture_ct2_ruy
      plasmacapture_ct2_cpuinfo)
      FetchContent_GetProperties(${dep})
      if(NOT ${dep}_POPULATED)
        FetchContent_Populate(${dep})
      endif()
    endforeach()

    # Populate required CTranslate2 third_party submodules from our SHA-256-verified tarballs.
    set(_ct2_src "${plasmacapture_ctranslate2_SOURCE_DIR}")
    if(NOT EXISTS "${_ct2_src}/third_party/spdlog/CMakeLists.txt")
      file(COPY "${plasmacapture_ct2_spdlog_SOURCE_DIR}/" DESTINATION "${_ct2_src}/third_party/spdlog")
    endif()
    if(NOT EXISTS "${_ct2_src}/third_party/cpu_features/CMakeLists.txt")
      file(COPY "${plasmacapture_ct2_cpu_features_SOURCE_DIR}/" DESTINATION "${_ct2_src}/third_party/cpu_features")
    endif()
    if(NOT EXISTS "${_ct2_src}/third_party/ruy/CMakeLists.txt")
      file(COPY "${plasmacapture_ct2_ruy_SOURCE_DIR}/" DESTINATION "${_ct2_src}/third_party/ruy")
    endif()
    if(NOT EXISTS "${_ct2_src}/third_party/ruy/third_party/cpuinfo/CMakeLists.txt")
      file(COPY "${plasmacapture_ct2_cpuinfo_SOURCE_DIR}/" DESTINATION "${_ct2_src}/third_party/ruy/third_party/cpuinfo")
    endif()

    # Build static SentencePiece with internal protobuf + absl (zero external fetches).
    set(SPM_ENABLE_SHARED OFF CACHE BOOL "" FORCE)
    set(SPM_BUILD_TEST OFF CACHE BOOL "" FORCE)
    set(SPM_ENABLE_TCMALLOC OFF CACHE BOOL "" FORCE)
    set(SPM_ENABLE_NFKC_COMPILE OFF CACHE BOOL "" FORCE)
    set(SPM_PROTOBUF_PROVIDER "internal" CACHE STRING "" FORCE)
    set(SPM_ABSL_PROVIDER "internal" CACHE STRING "" FORCE)
    add_subdirectory("${plasmacapture_sentencepiece_SOURCE_DIR}" "${plasmacapture_sentencepiece_BINARY_DIR}" EXCLUDE_FROM_ALL)

    # Build static CTranslate2 with Ruy + compiler OpenMP (libgomp) + multi-ISA CPU dispatch.
    set(WITH_MKL OFF CACHE BOOL "" FORCE)
    set(WITH_DNNL OFF CACHE BOOL "" FORCE)
    set(WITH_OPENBLAS OFF CACHE BOOL "" FORCE)
    set(WITH_RUY ON CACHE BOOL "" FORCE)
    set(WITH_CUDA OFF CACHE BOOL "" FORCE)
    set(WITH_CUDNN OFF CACHE BOOL "" FORCE)
    set(WITH_HIP OFF CACHE BOOL "" FORCE)
    set(WITH_ACCELERATE OFF CACHE BOOL "" FORCE)
    set(WITH_FLASH_ATTN OFF CACHE BOOL "" FORCE)
    set(OPENMP_RUNTIME "COMP" CACHE STRING "" FORCE)
    set(BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ENABLE_CPU_DISPATCH ON CACHE BOOL "" FORCE)
    set(RUY_MINIMAL_BUILD ON CACHE BOOL "" FORCE)
    set(RUY_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_MOCK_TESTS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${_ct2_src}" "${plasmacapture_ctranslate2_BINARY_DIR}" EXCLUDE_FROM_ALL)

    set(PLASMACAPTURE_CT2_INCLUDE_DIR "${_ct2_src}/include" PARENT_SCOPE)
    set(PLASMACAPTURE_SPM_INCLUDE_DIR "${plasmacapture_sentencepiece_SOURCE_DIR}/src" PARENT_SCOPE)
  endfunction()

  plasmacapture_build_translate_deps()
endif()

add_library(hyprcapture-translate STATIC
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/translate_engine.cpp)
set_target_properties(hyprcapture-translate PROPERTIES POSITION_INDEPENDENT_CODE ON AUTOMOC OFF)
target_include_directories(hyprcapture-translate PUBLIC ${CMAKE_CURRENT_LIST_DIR}/../src)
target_link_libraries(hyprcapture-translate PUBLIC nlohmann_json::nlohmann_json OpenSSL::Crypto Threads::Threads)

if(PLASMACAPTURE_ENABLE_CTRANSLATE2)
  target_include_directories(hyprcapture-translate SYSTEM PRIVATE
    "${PLASMACAPTURE_CT2_INCLUDE_DIR}"
    "${PLASMACAPTURE_SPM_INCLUDE_DIR}")
  target_compile_definitions(hyprcapture-translate PRIVATE PLASMACAPTURE_HAVE_CTRANSLATE2=1)
  target_link_libraries(hyprcapture-translate PRIVATE ctranslate2 sentencepiece-static)
endif()

add_executable(plasmacapture-translate-cli
  ${CMAKE_CURRENT_LIST_DIR}/../src/translate/main.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/process_environment.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../src/shared/supervised_process.cpp)
set_target_properties(plasmacapture-translate-cli PROPERTIES OUTPUT_NAME plasmacapture-translate AUTOMOC OFF)
target_include_directories(plasmacapture-translate-cli PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../src)
target_link_libraries(plasmacapture-translate-cli PRIVATE hyprcapture-translate plasmacapture-ipc)
target_link_options(plasmacapture-translate-cli PRIVATE -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)

include(GNUInstallDirs)
install(TARGETS plasmacapture-translate-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
