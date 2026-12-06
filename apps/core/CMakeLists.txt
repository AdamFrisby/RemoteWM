# rws-core daemon (design §20.2): static lib rws_core_lib + thin main so tests can link it.
find_package(Qt6 REQUIRED COMPONENTS Core Network)

add_library(rws_core_lib STATIC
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
  src/stream.cpp)
add_library(rws::core_lib ALIAS rws_core_lib)
target_include_directories(rws_core_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(rws_core_lib
  PUBLIC rws::base rws::proto rws::ipc rws::domain rws::session rws::storage rws::vault rws::vault_ipc
         rws::wol rws::network rws::clipboard rws::audio rws::layout rws::companion_client
         rws::seamless rws::transfer rws::input rws::frame Qt6::Core Qt6::Network
  PRIVATE rws::build_flags)

# Optional: desktop lock / sleep signals over D-Bus (compiled out when Qt6DBus is absent).
find_package(Qt6 QUIET COMPONENTS DBus)
if(Qt6DBus_FOUND)
  target_sources(rws_core_lib PRIVATE src/lock_watcher.cpp src/lock_watcher.h)
  set_target_properties(rws_core_lib PROPERTIES AUTOMOC ON)
  target_link_libraries(rws_core_lib PRIVATE Qt6::DBus)
  target_compile_definitions(rws_core_lib PRIVATE RWS_CORE_HAVE_DBUS=1)
else()
  message(STATUS "Qt6DBus not found: rws-core builds without logind/screensaver lock signals")
endif()

add_executable(rws-core src/main.cpp)
target_link_libraries(rws-core PRIVATE rws::core_lib rws::build_flags)

# The mock worker and the core integration tests are owned by this work stream. `tools/` is
# globbed by the top-level build (the guard inside makes a second inclusion a no-op);
# tests/integration has no CMakeLists of its own, so the test directory is added from here.
if(TARGET rws::frame AND NOT TARGET rws-mock-worker)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tools/mock-worker ${CMAKE_BINARY_DIR}/tools-mock-worker)
endif()
if(RWS_BUILD_TESTS AND TARGET rws::frame AND NOT TARGET rws_core_integration_tests)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/integration/core ${CMAKE_BINARY_DIR}/tests-integration-core)
endif()
# Performance / soak sanity harness (PERF-006/007), same ownership and the same guard.
if(RWS_BUILD_TESTS AND TARGET rws::frame AND NOT TARGET rws_perf_tests)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/performance ${CMAKE_BINARY_DIR}/tests-performance)
endif()
