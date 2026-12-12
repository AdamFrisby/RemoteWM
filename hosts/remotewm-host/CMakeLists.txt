# remotewm-host (ADR 0011 tier 1): one installed per-user program per OS = the companion server side (enrolment, mTLS
# pins, scopes, tunnels: apps/companion) + the seamless agent protocol v3 engine (libs/seamless), on a platform
# backend (common/include/remotewm/host/backend.h).
#
#   Linux dev build : the portable core + tests (fake backend end to end) + remotewm-host-probe (verification client).
#   Windows (mingw) : remotewm-host.exe, static. scripts/winhost.sh build, i.e.
#     cmake -DCMAKE_TOOLCHAIN_FILE=docker/mingw-w64.cmake -DREMOTEWM_BUILD_TESTS=OFF \
#           -DREMOTEWM_MODULES="libs/base;libs/seamless;apps/companion;hosts"
if(NOT TARGET remotewm::seamless OR NOT TARGET remotewm_companion_state)
  message(STATUS "hosts/remotewm-host: skipped (needs libs/seamless and apps/companion in REMOTEWM_MODULES)")
  return()
endif()
find_package(ZLIB REQUIRED)

add_library(remotewm_host_core STATIC
  common/src/net.cpp common/src/image.cpp common/src/capture_manager.cpp common/src/engine.cpp common/src/file_channel.cpp
  common/src/companion_host.cpp)
add_library(remotewm::host_core ALIAS remotewm_host_core)
target_include_directories(remotewm_host_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common/include)
target_include_directories(remotewm_host_core PRIVATE ${ZLIB_INCLUDE_DIRS})
target_link_libraries(remotewm_host_core PUBLIC remotewm::seamless remotewm::base remotewm_companion_state remotewm_companion_common remotewm_companion_stream
                      PRIVATE remotewm_companion_proto remotewm_companion_state_proto ${ZLIB_LIBRARIES} remotewm::build_flags)
if(WIN32)
  target_link_libraries(remotewm_host_core PUBLIC ws2_32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(remotewm_host_core PUBLIC Threads::Threads)
endif()

if(WIN32)
  add_subdirectory(windows)
  return()
endif()

# macOS backend: its portable helpers + Linux unit tests everywhere else, the app bundle on APPLE (macos/).
add_subdirectory(macos)

# Linux Wayland backend (KDE Plasma / KWin, ADR 0015): remotewm-wayland-agent + the KWin pieces remotewm-stream-host uses.
if(NOT APPLE)
  add_subdirectory(linux)
endif()

# The Windows backend's pure key-injection decisions (windows/key_plan.h), unit-tested here.
remotewm_add_test(remotewm_host_win_key_plan_tests SOURCES windows/tests/key_plan_test.cpp)
if(TARGET remotewm_host_win_key_plan_tests)
  target_include_directories(remotewm_host_win_key_plan_tests PRIVATE windows)
endif()

if(TARGET remotewm::companion_client)
  remotewm_add_test(remotewm_host_tests
    SOURCES common/tests/host_e2e_test.cpp common/tests/core_test.cpp
    DEPS remotewm::host_core remotewm::companion_client remotewm::seamless LABELS integration)
  if(TARGET remotewm_host_tests)
    target_include_directories(remotewm_host_tests PRIVATE common/tests)
    set_tests_properties(remotewm_host_tests PROPERTIES TIMEOUT 300)
  endif()
  # Verification client for real hosts (enrol, tunnel, protocol v3 script, PNG evidence); see tools/probe.cpp.
  add_executable(remotewm-host-probe tools/probe.cpp)
  target_link_libraries(remotewm-host-probe PRIVATE remotewm::host_core remotewm::companion_client remotewm::seamless remotewm::build_flags)
endif()
