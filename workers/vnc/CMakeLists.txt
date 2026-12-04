# In-house RFB engine (design §21.5, §26) + diagnostics. MIT; no GPL code.
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
# Optional: libturbojpeg (BSD-style licence) for Tight JPEG rectangles. Used by the engine, the
# synthetic test server and the fuzz target.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(RWS_TURBOJPEG IMPORTED_TARGET GLOBAL libturbojpeg)
endif()
# Prefer the static archive: libturbojpeg's shared object is a -dev-time dependency that is often
# absent on controller hosts, and the worker must not fail to start because of an optional codec.
if(RWS_TURBOJPEG_FOUND)
  find_library(RWS_TURBOJPEG_STATIC NAMES libturbojpeg.a)
  if(RWS_TURBOJPEG_STATIC)
    set_target_properties(PkgConfig::RWS_TURBOJPEG PROPERTIES INTERFACE_LINK_LIBRARIES "${RWS_TURBOJPEG_STATIC}")
  endif()
endif()

add_subdirectory(engine)
add_subdirectory(testing)

add_executable(rws-rfb-dump rfb_dump.cpp)
target_link_libraries(rws-rfb-dump PRIVATE rws::rfb rws::build_flags)

if(RWS_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# tests/fuzz has no aggregating CMakeLists.txt, so the RFB fuzz unit (owned by this module)
# is pulled in from here. It guards against double inclusion.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/fuzz/rfb/CMakeLists.txt)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/fuzz/rfb ${CMAKE_BINARY_DIR}/tests/fuzz/rfb)
endif()

add_subdirectory(worker)
if(RWS_BUILD_TESTS AND TARGET rws-vnc-worker)
  # Worker-level integration test: the test plays rws-core (rws::ipc::Server) for rws-vnc-worker
  # against the synthetic RFB server and a real Xvnc.
  find_package(Qt6 REQUIRED COMPONENTS Core Network)
  add_executable(rws_vnc_worker_integration_tests tests/worker_integration_test.cpp)
  target_link_libraries(rws_vnc_worker_integration_tests PRIVATE rws::rfb rws::rfb_testserver rws::ipc rws::frame rws::vault_ipc
                        Qt6::Core Qt6::Network GTest::gtest rws::build_flags)
  add_test(NAME rws_vnc_worker_integration COMMAND rws_vnc_worker_integration_tests)
  set_tests_properties(rws_vnc_worker_integration PROPERTIES
    ENVIRONMENT "RWS_VNC_WORKER_BIN=$<TARGET_FILE:rws-vnc-worker>" LABELS "integration" TIMEOUT 180)
endif()
