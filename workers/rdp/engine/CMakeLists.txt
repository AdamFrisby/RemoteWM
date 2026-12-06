# Optional dependencies: both compile out cleanly (capability false / "not built" state).
pkg_check_modules(REMOTEWM_RDP_PULSE IMPORTED_TARGET libpulse-simple)
pkg_check_modules(REMOTEWM_RDP_PNG IMPORTED_TARGET libpng)
option(REMOTEWM_RDP_AUDIO_PULSE "Build the PulseAudio/PipeWire-pulse playback backend of the RDP worker" ON)
option(REMOTEWM_RDP_CLIPBOARD_PNG "Build clipboard image support (libpng) into the RDP worker" ON)

remotewm_add_library(rdp_engine
  SOURCES src/logic.cpp src/rail.cpp src/error_map.cpp src/engine.cpp src/settings_apply.cpp src/clip_convert.cpp src/png_codec.cpp src/file_clip.cpp
          src/audio_player.cpp src/audio_pulse.cpp
  DEPS remotewm::base
  PRIVATE_DEPS PkgConfig::REMOTEWM_FREERDP)
find_package(Threads REQUIRED)
target_link_libraries(remotewm_rdp_engine PUBLIC Threads::Threads)
if(WIN32)  # WASAPI playback (ADR 0016); the static libpng needs zlib spelled out
  target_sources(remotewm_rdp_engine PRIVATE src/audio_wasapi.cpp)
  find_package(ZLIB REQUIRED)
  target_link_libraries(remotewm_rdp_engine PRIVATE ole32 ZLIB::ZLIB)
endif()
if(REMOTEWM_RDP_PULSE_FOUND AND REMOTEWM_RDP_AUDIO_PULSE)
  target_compile_definitions(remotewm_rdp_engine PRIVATE REMOTEWM_RDP_HAVE_PULSE=1)
  target_link_libraries(remotewm_rdp_engine PRIVATE PkgConfig::REMOTEWM_RDP_PULSE)
  message(STATUS "remotewm rdp: audio playback backend = libpulse-simple ${REMOTEWM_RDP_PULSE_VERSION}")
else()
  message(STATUS "remotewm rdp: no audio playback backend (libpulse-simple not found or disabled)")
endif()
if(REMOTEWM_RDP_PNG_FOUND AND REMOTEWM_RDP_CLIPBOARD_PNG)
  target_compile_definitions(remotewm_rdp_engine PRIVATE REMOTEWM_RDP_HAVE_PNG=1)
  target_link_libraries(remotewm_rdp_engine PRIVATE PkgConfig::REMOTEWM_RDP_PNG)
else()
  message(STATUS "remotewm rdp: clipboard images disabled (libpng not found or disabled)")
endif()
remotewm_add_test(remotewm_rdp_engine_tests
  SOURCES tests/logic_test.cpp tests/rich_test.cpp tests/audio_test.cpp tests/rail_test.cpp tests/file_clip_test.cpp
  DEPS remotewm::rdp_engine PkgConfig::REMOTEWM_FREERDP)
# Clipboard files (ADR 0012) through the engine's real cliprdr callbacks against a fake server. The test TU
# compiles src/engine.cpp itself (RdpEngine::Impl is private to it); the static library's engine.o is then not linked.
remotewm_add_test(remotewm_rdp_cliprdr_tests
  SOURCES tests/cliprdr_files_test.cpp
  DEPS remotewm::rdp_engine PkgConfig::REMOTEWM_FREERDP)
target_include_directories(remotewm_rdp_cliprdr_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
