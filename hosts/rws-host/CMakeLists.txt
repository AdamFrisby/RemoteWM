# rws-host (ADR 0011 tier 1): one installed per-user program per OS = the companion server side (enrolment, mTLS
# pins, scopes, tunnels: apps/companion) + the seamless agent protocol v3 engine (libs/seamless), on a platform
# backend (common/include/rws/host/backend.h).
#
#   Linux dev build : the portable core + tests (fake backend end to end) + rws-host-probe (verification client).
#   Windows (mingw) : rws-host.exe, static. scripts/winhost.sh build, i.e.
#     cmake -DCMAKE_TOOLCHAIN_FILE=docker/mingw-w64.cmake -DRWS_BUILD_TESTS=OFF \
#           -DRWS_MODULES="libs/base;libs/seamless;apps/companion;hosts"
if(NOT TARGET rws::seamless OR NOT TARGET rws_companion_state)
  message(STATUS "hosts/rws-host: skipped (needs libs/seamless and apps/companion in RWS_MODULES)")
  return()
endif()
find_package(ZLIB REQUIRED)

add_library(rws_host_core STATIC
  common/src/net.cpp common/src/image.cpp common/src/capture_manager.cpp common/src/engine.cpp
  common/src/companion_host.cpp)
add_library(rws::host_core ALIAS rws_host_core)
target_include_directories(rws_host_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common/include)
target_include_directories(rws_host_core PRIVATE ${ZLIB_INCLUDE_DIRS})
target_link_libraries(rws_host_core PUBLIC rws::seamless rws::base rws_companion_state rws_companion_common rws_companion_stream
                      PRIVATE rws_companion_proto rws_companion_state_proto ${ZLIB_LIBRARIES} rws::build_flags)
if(WIN32)
  target_link_libraries(rws_host_core PUBLIC ws2_32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(rws_host_core PUBLIC Threads::Threads)
endif()

if(WIN32)
  add_subdirectory(windows)
  return()
endif()

# macOS backend: its portable helpers + Linux unit tests everywhere else, the app bundle on APPLE (macos/).
add_subdirectory(macos)

# The Windows backend's pure key-injection decisions (windows/key_plan.h), unit-tested here.
rws_add_test(rws_host_win_key_plan_tests SOURCES windows/tests/key_plan_test.cpp)
if(TARGET rws_host_win_key_plan_tests)
  target_include_directories(rws_host_win_key_plan_tests PRIVATE windows)
endif()

if(TARGET rws::companion_client)
  rws_add_test(rws_host_tests
    SOURCES common/tests/host_e2e_test.cpp common/tests/core_test.cpp
    DEPS rws::host_core rws::companion_client rws::seamless LABELS integration)
  if(TARGET rws_host_tests)
    target_include_directories(rws_host_tests PRIVATE common/tests)
    set_tests_properties(rws_host_tests PROPERTIES TIMEOUT 300)
  endif()
  # Verification client for real hosts (enrol, tunnel, protocol v3 script, PNG evidence); see tools/probe.cpp.
  add_executable(rws-host-probe tools/probe.cpp)
  target_link_libraries(rws-host-probe PRIVATE rws::host_core rws::companion_client rws::seamless rws::build_flags)
endif()
