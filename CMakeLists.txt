cmake_minimum_required(VERSION 3.28)

project(streamguard VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(STREAMGUARD_BUILD_PLUGIN "Build the OBS plugin (needs libobs, obs-frontend-api, Qt 6, FFmpeg)" ON)
option(STREAMGUARD_BUILD_TESTS "Build the core unit tests (no external dependencies)" ON)
option(STREAMGUARD_WITH_WHISPER "Speech recognition with whisper.cpp (downloaded at configure time)" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()

# --- Core: delay buffer, edit model, output scheduler (pure C++20) ---------
add_library(streamguard_core STATIC
  src/core/types.hpp
  src/core/clock.hpp
  src/core/packet_buffer.hpp
  src/core/packet_buffer.cpp
  src/core/spill_store.hpp
  src/core/spill_store.cpp
  src/core/processing.hpp
  src/core/processing.cpp
  src/core/rules.hpp
  src/core/rules.cpp
  src/core/output_pump.hpp
  src/core/output_pump.cpp
  src/core/edit_list.hpp
  src/core/edit_list.cpp
  src/core/delay_engine.hpp
  src/core/delay_engine.cpp)
target_include_directories(streamguard_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(streamguard_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- Tests -------------------------------------------------------------------
if(STREAMGUARD_BUILD_TESTS)
  enable_testing()
  add_executable(streamguard_tests tests/test_main.cpp tests/test_features.cpp tests/mini_test.hpp tests/sim_stream.hpp)
  target_link_libraries(streamguard_tests PRIVATE streamguard_core)
  target_include_directories(streamguard_tests PRIVATE tests)
  add_test(NAME streamguard_core_tests COMMAND streamguard_tests)
endif()

# --- OBS plugin --------------------------------------------------------------
if(STREAMGUARD_BUILD_PLUGIN)
  find_package(libobs REQUIRED)
  find_package(obs-frontend-api REQUIRED)
  find_package(Qt6 REQUIRED COMPONENTS Core Widgets)
  find_package(FFmpeg REQUIRED COMPONENTS avformat avcodec avutil swresample swscale)
  find_package(CURL REQUIRED) # OBS ships libcurl; used to download speech models

  add_library(streamguard MODULE
    src/plugin/plugin-main.cpp
    src/plugin/controller.hpp
    src/plugin/controller.cpp
    src/plugin/streamguard-output.cpp
    src/plugin/ffmpeg-sink.hpp
    src/plugin/ffmpeg-sink.cpp
    src/plugin/av-tools.hpp
    src/plugin/av-tools.cpp
    src/plugin/transcriber.hpp
    src/plugin/transcriber.cpp
    src/plugin/settings-dialog.hpp
    src/plugin/settings-dialog.cpp
    src/plugin/model-downloader.hpp
    src/plugin/model-downloader.cpp
    src/plugin/timeline-widget.hpp
    src/plugin/timeline-widget.cpp
    src/plugin/moderation-dock.hpp
    src/plugin/moderation-dock.cpp)

  set_target_properties(streamguard PROPERTIES AUTOMOC ON PREFIX "")
  target_compile_definitions(streamguard PRIVATE STREAMGUARD_VERSION="${PROJECT_VERSION}")
  target_link_libraries(streamguard PRIVATE
    streamguard_core
    OBS::libobs
    OBS::obs-frontend-api
    Qt6::Core
    Qt6::Widgets
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil
    FFmpeg::swresample
    FFmpeg::swscale
    CURL::libcurl)

  if(STREAMGUARD_WITH_WHISPER)
    include(FetchContent)
    set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_SERVER OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    # Released builds must run on any user's CPU, not just the build
    # machine's: target the common AVX2 baseline instead of "native".
    set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
    set(GGML_AVX2 ON CACHE BOOL "" FORCE)
    set(GGML_FMA ON CACHE BOOL "" FORCE)
    set(GGML_F16C ON CACHE BOOL "" FORCE)
    FetchContent_Declare(whisper
      URL https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v1.9.6.tar.gz
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(whisper)
    target_link_libraries(streamguard PRIVATE whisper)
    target_compile_definitions(streamguard PRIVATE STREAMGUARD_HAVE_WHISPER)

    # Manual check of speech recognition + keyword rules (no OBS needed).
    add_executable(streamguard_asr_check tests/asr_check.cpp src/plugin/transcriber.cpp src/plugin/av-tools.cpp)
    target_link_libraries(streamguard_asr_check PRIVATE streamguard_core whisper
      FFmpeg::avcodec FFmpeg::avutil FFmpeg::swresample FFmpeg::swscale)
    target_include_directories(streamguard_asr_check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(streamguard_asr_check PRIVATE STREAMGUARD_HAVE_WHISPER)
  endif()

  # FFmpeg-backed helpers (silent/bleep AAC frames, decoding) get their own
  # small test program.
  if(STREAMGUARD_BUILD_TESTS)
    add_executable(streamguard_av_tests tests/av_tests.cpp src/plugin/av-tools.cpp tests/mini_test.hpp)
    target_link_libraries(streamguard_av_tests PRIVATE streamguard_core
      FFmpeg::avcodec FFmpeg::avutil FFmpeg::swresample FFmpeg::swscale)
    target_include_directories(streamguard_av_tests PRIVATE tests "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME streamguard_av_tests COMMAND streamguard_av_tests)

    # Manual check of the speech-model downloader against the real server.
    add_executable(streamguard_model_fetch tests/model_fetch.cpp src/plugin/model-downloader.cpp)
    target_link_libraries(streamguard_model_fetch PRIVATE Qt6::Core CURL::libcurl)
    target_include_directories(streamguard_model_fetch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

    # Manual end-to-end check against a real RTMP ingest (see tests/rtmp_e2e_check.py).
    add_executable(streamguard_rtmp_e2e tests/rtmp_e2e.cpp src/plugin/av-tools.cpp src/plugin/ffmpeg-sink.cpp)
    target_link_libraries(streamguard_rtmp_e2e PRIVATE streamguard_core
      FFmpeg::avformat FFmpeg::avcodec FFmpeg::avutil FFmpeg::swresample FFmpeg::swscale)
    target_include_directories(streamguard_rtmp_e2e PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  endif()

  # Layout OBS expects. On Windows, install into the OBS folder or a portable
  # copy: <prefix>/obs-plugins/64bit/streamguard.dll and
  # <prefix>/data/obs-plugins/streamguard/locale/*.ini
  if(WIN32)
    install(TARGETS streamguard LIBRARY DESTINATION obs-plugins/64bit RUNTIME DESTINATION obs-plugins/64bit)
    install(FILES $<TARGET_PDB_FILE:streamguard> DESTINATION obs-plugins/64bit OPTIONAL CONFIGURATIONS Debug RelWithDebInfo)
    install(DIRECTORY data/ DESTINATION data/obs-plugins/streamguard)
    install(FILES LICENSE THIRD-PARTY-NOTICES.md DESTINATION data/obs-plugins/streamguard)
  elseif(APPLE)
    message(WARNING "macOS packaging is not set up yet (see docs/ROADMAP.md)")
  else()
    include(GNUInstallDirs)
    install(TARGETS streamguard LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins")
    install(DIRECTORY data/ DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/obs/obs-plugins/streamguard")
    install(FILES LICENSE THIRD-PARTY-NOTICES.md DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/obs/obs-plugins/streamguard")
  endif()
endif()
