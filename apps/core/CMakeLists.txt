# remotewm-core daemon (design §20.2): static lib remotewm_core_lib + thin main so tests can link it.
find_package(Qt6 REQUIRED COMPONENTS Core Network)

add_library(remotewm_core_lib STATIC
  src/core.cpp
  src/sessions.cpp
  src/wake.cpp
  src/companions.cpp
  src/projection.cpp
  src/policy.cpp
  src/audio.cpp
  src/clipboard.cpp
  src/topology.cpp
  src/diagnostics.cpp
  src/persist.cpp
  src/dev_sealer.cpp
  src/seamless_agent.cpp
  src/desktop.cpp
  src/agentless.cpp
  src/surfaces.cpp
  src/rdp_features.cpp
  src/transfers.cpp
  src/stream.cpp
  src/worker_sandbox.cpp)
add_library(remotewm::core_lib ALIAS remotewm_core_lib)
target_include_directories(remotewm_core_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(remotewm_core_lib
  PUBLIC remotewm::base remotewm::proto remotewm::ipc remotewm::domain remotewm::session remotewm::storage remotewm::vault remotewm::vault_ipc
         remotewm::wol remotewm::network remotewm::clipboard remotewm::audio remotewm::layout remotewm::companion_client
         remotewm::seamless remotewm::transfer remotewm::input remotewm::frame Qt6::Core Qt6::Network
  PRIVATE remotewm::build_flags)

# Native Hosts and RDP use the same bounded PCM sink. These files have no FreeRDP dependency.
set(_pcm_engine "${CMAKE_CURRENT_SOURCE_DIR}/../../workers/rdp/engine")
target_sources(remotewm_core_lib PRIVATE src/desktop_channel.cpp
  ${_pcm_engine}/src/audio_player.cpp ${_pcm_engine}/src/audio_pulse.cpp)
target_include_directories(remotewm_core_lib PRIVATE ${_pcm_engine}/include)
if(WIN32)
  target_sources(remotewm_core_lib PRIVATE ${_pcm_engine}/src/audio_wasapi.cpp)
  target_link_libraries(remotewm_core_lib PRIVATE ole32)
else()
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(REMOTEWM_CORE_PULSE QUIET IMPORTED_TARGET libpulse-simple)
    if(REMOTEWM_CORE_PULSE_FOUND)
      target_compile_definitions(remotewm_core_lib PRIVATE REMOTEWM_RDP_HAVE_PULSE=1)
      target_link_libraries(remotewm_core_lib PRIVATE PkgConfig::REMOTEWM_CORE_PULSE)
    endif()
  endif()
endif()

# Desktop lock / sleep signals: WTS session + power notifications on Windows (ADR 0016); over D-Bus elsewhere
# (compiled out when Qt6DBus is absent).
find_package(Qt6 QUIET COMPONENTS DBus)
if(WIN32)
  target_sources(remotewm_core_lib PRIVATE src/lock_watcher_win.cpp src/lock_watcher.h)
  set_target_properties(remotewm_core_lib PROPERTIES AUTOMOC ON)
  target_link_libraries(remotewm_core_lib PRIVATE wtsapi32 user32)
  target_compile_definitions(remotewm_core_lib PRIVATE REMOTEWM_CORE_HAVE_LOCK_WATCHER=1)
elseif(Qt6DBus_FOUND)
  target_sources(remotewm_core_lib PRIVATE src/lock_watcher.cpp src/lock_watcher.h)
  set_target_properties(remotewm_core_lib PROPERTIES AUTOMOC ON)
  target_link_libraries(remotewm_core_lib PRIVATE Qt6::DBus)
  target_compile_definitions(remotewm_core_lib PRIVATE REMOTEWM_CORE_HAVE_LOCK_WATCHER=1)
else()
  message(STATUS "Qt6DBus not found: remotewm-core builds without logind/screensaver lock signals")
endif()

add_executable(remotewm-core src/main.cpp)
target_link_libraries(remotewm-core PRIVATE remotewm::core_lib remotewm::build_flags)
remotewm_windows_executable(remotewm-core "RemoteWM core" GUI)

# The mock worker and the core integration tests are owned by this work stream. `tools/` is
# globbed by the top-level build (the guard inside makes a second inclusion a no-op);
# tests/integration has no CMakeLists of its own, so the test directory is added from here.
if(TARGET remotewm::frame AND NOT TARGET remotewm-mock-worker)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tools/mock-worker ${CMAKE_BINARY_DIR}/tools-mock-worker)
endif()
if(REMOTEWM_BUILD_TESTS AND TARGET remotewm::frame AND NOT TARGET remotewm_core_integration_tests)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/integration/core ${CMAKE_BINARY_DIR}/tests-integration-core)
endif()
# Performance / soak sanity harness (PERF-006/007), same ownership and the same guard.
if(REMOTEWM_BUILD_TESTS AND TARGET remotewm::frame AND NOT TARGET remotewm_perf_tests AND NOT WIN32)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/performance ${CMAKE_BINARY_DIR}/tests-performance)
endif()
