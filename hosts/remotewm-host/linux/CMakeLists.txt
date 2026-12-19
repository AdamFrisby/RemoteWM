# Linux Wayland (KDE Plasma 6 / KWin) endpoint, ADR 0015:
#   remotewm_kwin_protocols  SHARED: wayland-scanner glue of the vendored LGPL plasma-wayland-protocols XML
#   remotewm_kwin            KWin client pieces shared by the agent and remotewm-stream-host: privileged Wayland globals
#                            (zkde_screencast, fake_input), PipeWire consumer, XKB key planner, KWin script bridge
#   remotewm-wayland-agent   the seamless agent (protocol v1-v3, hosts/remotewm-host/common engine) on a KWin backend
# Built when wayland-client, wayland-scanner, libpipewire-0.3, xkbcommon and libsystemd are present.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(REMOTEWM_KWIN_DEPS IMPORTED_TARGET wayland-client libpipewire-0.3 xkbcommon libsystemd)
endif()
find_program(REMOTEWM_KWIN_SCANNER wayland-scanner)
find_package(nlohmann_json QUIET)
if(NOT REMOTEWM_KWIN_DEPS_FOUND OR NOT REMOTEWM_KWIN_SCANNER OR NOT nlohmann_json_FOUND)
  message(STATUS "remotewm-wayland-agent: skipped (needs wayland-client, wayland-scanner, libpipewire-0.3, xkbcommon, libsystemd, nlohmann_json)")
  return()
endif()

set(remotewm_kwin_xml_dir "${PROJECT_SOURCE_DIR}/third_party/plasma-wayland-protocols")
set(remotewm_kwin_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/protocols")
file(MAKE_DIRECTORY "${remotewm_kwin_gen_dir}")
set(remotewm_kwin_glue)
foreach(proto zkde-screencast-unstable-v1 fake-input)
  set(xml "${remotewm_kwin_xml_dir}/${proto}.xml")
  add_custom_command(OUTPUT "${remotewm_kwin_gen_dir}/${proto}-client-protocol.h"
    COMMAND "${REMOTEWM_KWIN_SCANNER}" client-header "${xml}" "${remotewm_kwin_gen_dir}/${proto}-client-protocol.h"
    DEPENDS "${xml}" VERBATIM)
  add_custom_command(OUTPUT "${remotewm_kwin_gen_dir}/${proto}-protocol.c"
    COMMAND "${REMOTEWM_KWIN_SCANNER}" public-code "${xml}" "${remotewm_kwin_gen_dir}/${proto}-protocol.c"
    DEPENDS "${xml}" VERBATIM)
  list(APPEND remotewm_kwin_glue "${remotewm_kwin_gen_dir}/${proto}-client-protocol.h" "${remotewm_kwin_gen_dir}/${proto}-protocol.c")
endforeach()
# LGPL-2.1+ protocol definitions: their generated interface tables live in their own shared library (relinkable).
add_library(remotewm_kwin_protocols SHARED ${remotewm_kwin_glue})
set_target_properties(remotewm_kwin_protocols PROPERTIES OUTPUT_NAME remotewm-kwin-protocols C_VISIBILITY_PRESET default
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
target_include_directories(remotewm_kwin_protocols PUBLIC "${remotewm_kwin_gen_dir}")
target_link_libraries(remotewm_kwin_protocols PUBLIC PkgConfig::REMOTEWM_KWIN_DEPS)

add_library(remotewm_kwin STATIC
  kwin/src/wayland_client.cpp kwin/src/pipewire_capture.cpp kwin/src/key_planner.cpp kwin/src/kwin_bridge.cpp
  kwin/src/window_model.cpp)
add_library(remotewm::kwin ALIAS remotewm_kwin)
target_include_directories(remotewm_kwin PUBLIC kwin/include)
target_link_libraries(remotewm_kwin PUBLIC remotewm::base remotewm::seamless PkgConfig::REMOTEWM_KWIN_DEPS
  PRIVATE remotewm_kwin_protocols nlohmann_json::nlohmann_json remotewm::build_flags)
# Binaries find the protocol library next to them (bin/../lib) or in the build tree.
set_target_properties(remotewm_kwin PROPERTIES INTERFACE_LINK_OPTIONS "-Wl,-rpath,\$ORIGIN/../lib")

remotewm_add_test(remotewm_kwin_tests SOURCES tests/key_planner_test.cpp tests/window_model_test.cpp
  tests/app_playback_test.cpp DEPS remotewm::kwin)

# Verification tool for a real KWin session (capture to PNG, typing, virtual outputs); never shipped.
add_executable(remotewm-kwin-probe tools/kwin_probe.cpp)
target_link_libraries(remotewm-kwin-probe PRIVATE remotewm::kwin remotewm::host_core remotewm::build_flags)

# The agent: Qt is used only to render themed (SVG) icons for windows and the app catalogue.
find_package(Qt6 QUIET COMPONENTS Gui)
if(NOT TARGET Qt6::Gui)
  message(STATUS "remotewm-wayland-agent: skipped (needs Qt6::Gui for icons)")
  return()
endif()
set(REMOTEWM_AGENT_DIR "${PROJECT_SOURCE_DIR}/tools/seamless-agent")
add_library(remotewm_wayland_agent_core STATIC agent/kwin_backend.cpp agent/app_playback.cpp agent/icons.cpp
  ${REMOTEWM_AGENT_DIR}/apps.cpp ${REMOTEWM_AGENT_DIR}/image.cpp ${REMOTEWM_AGENT_DIR}/stats.cpp)
set_target_properties(remotewm_wayland_agent_core PROPERTIES AUTOMOC OFF)
target_include_directories(remotewm_wayland_agent_core PUBLIC agent ${REMOTEWM_AGENT_DIR})
find_package(ZLIB REQUIRED)
target_link_libraries(remotewm_wayland_agent_core PUBLIC remotewm::kwin remotewm::host_core Qt6::Gui ${ZLIB_LIBRARIES}
  PRIVATE remotewm::build_flags)
add_executable(remotewm-wayland-agent agent/main.cpp)
target_link_libraries(remotewm-wayland-agent PRIVATE remotewm_wayland_agent_core remotewm::build_flags)
