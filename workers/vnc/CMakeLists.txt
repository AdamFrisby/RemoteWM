# In-house RFB engine (design §21.5, §26) + diagnostics. MIT; no GPL code.
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
# Optional: libturbojpeg (BSD-style licence) for Tight JPEG rectangles. Used by the engine, the
# synthetic test server and the fuzz target.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(REMOTEWM_TURBOJPEG IMPORTED_TARGET GLOBAL libturbojpeg)
endif()
# Prefer the static archive: libturbojpeg's shared object is a -dev-time dependency that is often
# absent on controller hosts, and the worker must not fail to start because of an optional codec.
if(REMOTEWM_TURBOJPEG_FOUND)
  find_library(REMOTEWM_TURBOJPEG_STATIC NAMES libturbojpeg.a)
  if(REMOTEWM_TURBOJPEG_STATIC)
    set_target_properties(PkgConfig::REMOTEWM_TURBOJPEG PROPERTIES INTERFACE_LINK_LIBRARIES "${REMOTEWM_TURBOJPEG_STATIC}")
  endif()
endif()

add_subdirectory(engine)
if(NOT WIN32)  # test / diagnostic tools (POSIX sockets); the Windows controller builds the engine + worker (ADR 0016)
  add_subdirectory(testing)
  add_executable(remotewm-rfb-dump rfb_dump.cpp)
  target_link_libraries(remotewm-rfb-dump PRIVATE remotewm::rfb remotewm::build_flags)
endif()

if(REMOTEWM_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# tests/fuzz has no aggregating CMakeLists.txt, so the RFB fuzz unit (owned by this module)
# is pulled in from here. It guards against double inclusion.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/fuzz/rfb/CMakeLists.txt)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/fuzz/rfb ${CMAKE_BINARY_DIR}/tests/fuzz/rfb)
endif()

add_subdirectory(worker)
if(REMOTEWM_BUILD_TESTS AND TARGET remotewm-vnc-worker AND TARGET remotewm::rfb_testserver)
  # Worker-level integration test: the test plays remotewm-core (remotewm::ipc::Server) for remotewm-vnc-worker
  # against the synthetic RFB server and a real Xvnc.
  find_package(Qt6 REQUIRED COMPONENTS Core Network)
  add_executable(remotewm_vnc_worker_integration_tests tests/worker_integration_test.cpp)
  target_link_libraries(remotewm_vnc_worker_integration_tests PRIVATE remotewm::rfb remotewm::rfb_testserver remotewm::ipc remotewm::frame remotewm::vault_ipc
                        Qt6::Core Qt6::Network GTest::gtest remotewm::build_flags)
  add_test(NAME remotewm_vnc_worker_integration COMMAND remotewm_vnc_worker_integration_tests)
  remotewm_worker_test_binary(remotewm-vnc-worker vnc_test_worker)
  add_dependencies(remotewm_vnc_worker_integration_tests ${vnc_test_worker})
  set_tests_properties(remotewm_vnc_worker_integration PROPERTIES
    ENVIRONMENT "REMOTEWM_VNC_WORKER_BIN=$<TARGET_FILE:${vnc_test_worker}>" LABELS "integration" TIMEOUT 180)
endif()
