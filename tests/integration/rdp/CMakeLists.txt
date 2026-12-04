# Real-server integration test for the RDP engine: Xvfb + freerdp-shadow-cli (FreeRDP's own
# Apache-licensed server, separate process) with NLA against a throwaway SAM file.
if(NOT TARGET rws::rdp_engine OR NOT RWS_BUILD_TESTS OR TARGET rws_rdp_integration_tests)
  return()
endif()
find_package(X11)
if(NOT X11_FOUND)
  message(STATUS "rws rdp integration: Xlib not found, test not built")
  return()
endif()
add_executable(rws_x11_solid_root x11_solid_root.c)
target_link_libraries(rws_x11_solid_root PRIVATE X11::X11)
add_executable(rws_rdp_integration_tests rdp_integration_test.cpp)
target_link_libraries(rws_rdp_integration_tests PRIVATE rws::rdp_engine GTest::gtest GTest::gtest_main rws::build_flags)
add_test(NAME rws_rdp_integration
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_rdp_integration.sh $<TARGET_FILE:rws_rdp_integration_tests>)
set_tests_properties(rws_rdp_integration PROPERTIES ENVIRONMENT "RWS_X11_SOLID_ROOT=$<TARGET_FILE:rws_x11_solid_root>" LABELS "integration" TIMEOUT 180 RUN_SERIAL TRUE)

# Worker-level test: this test plays rws-core (rws::ipc::Server) for rws-rdp-worker.
if(TARGET rws-rdp-worker AND TARGET rws::ipc AND TARGET rws::frame AND TARGET rws::vault_ipc)
  find_package(Qt6 REQUIRED COMPONENTS Core Network)
  add_executable(rws_rdp_worker_integration_tests rdp_worker_integration_test.cpp)
  target_link_libraries(rws_rdp_worker_integration_tests PRIVATE rws::ipc rws::frame rws::vault_ipc Qt6::Core Qt6::Network
                        GTest::gtest rws::build_flags)
  add_test(NAME rws_rdp_worker_integration
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_rdp_integration.sh $<TARGET_FILE:rws_rdp_worker_integration_tests>)
  set_tests_properties(rws_rdp_worker_integration PROPERTIES
    ENVIRONMENT "RWS_X11_SOLID_ROOT=$<TARGET_FILE:rws_x11_solid_root>;RWS_RDP_WORKER_BIN=$<TARGET_FILE:rws-rdp-worker>"
    LABELS "integration" TIMEOUT 180 RUN_SERIAL TRUE)
endif()

# Rich-feature tests (audio, dynamic resolution, multi-monitor, clipboard, drive redirection) against a
# private xrdp + Xvnc + xrdp-chansrv stack (GPL programs as separate processes, tests only). Needs a
# writable /run/xrdp; skipped (77) otherwise:
#   RWS_DOCKER_ARGS="--tmpfs /run/xrdp:rw,mode=1777" scripts/dev.sh ctest --test-dir <build> -R rws_rdp_rich
if(TARGET rws-rdp-worker AND TARGET rws::ipc AND TARGET rws::frame AND TARGET rws::vault_ipc)
  find_package(Qt6 QUIET COMPONENTS Gui)
  if(TARGET Qt6::Gui)
    add_executable(rws_x11_clip x11_clip.cpp)
    target_link_libraries(rws_x11_clip PRIVATE Qt6::Gui)
  endif()
  add_executable(rws_rdp_rich_integration_tests rdp_rich_integration_test.cpp)
  target_link_libraries(rws_rdp_rich_integration_tests PRIVATE rws::rdp_engine rws::ipc rws::frame rws::vault_ipc Qt6::Core Qt6::Network
                        GTest::gtest rws::build_flags)
  add_test(NAME rws_rdp_rich_integration
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_xrdp_stack.sh $<TARGET_FILE:rws_rdp_rich_integration_tests>)
  set(_rws_rich_env "RWS_X11_SOLID_ROOT=$<TARGET_FILE:rws_x11_solid_root>;RWS_RDP_WORKER_BIN=$<TARGET_FILE:rws-rdp-worker>")
  if(TARGET rws_x11_clip)
    list(APPEND _rws_rich_env "RWS_X11_CLIP=$<TARGET_FILE:rws_x11_clip>")
  endif()
  set_tests_properties(rws_rdp_rich_integration PROPERTIES ENVIRONMENT "${_rws_rich_env}"
    LABELS "integration" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  # The whole suite again with the fd transport selected through the environment (sealed memfd rings;
  # docs/protocol/fd-transport-migration.md), and once with the legacy named rings forced, so both stay
  # covered whichever way rws-rdp-worker's default points.
  add_test(NAME rws_rdp_rich_integration_fd
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_xrdp_stack.sh $<TARGET_FILE:rws_rdp_rich_integration_tests>)
  set_tests_properties(rws_rdp_rich_integration_fd PROPERTIES ENVIRONMENT "${_rws_rich_env};RWS_FD_RINGS=1"
    LABELS "integration" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  add_test(NAME rws_rdp_rich_integration_shm
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_xrdp_stack.sh $<TARGET_FILE:rws_rdp_rich_integration_tests>
            --gtest_filter=RdpRich.A_*:RdpRich.B_*)
  set_tests_properties(rws_rdp_rich_integration_shm PROPERTIES ENVIRONMENT "${_rws_rich_env};RWS_FD_RINGS=0"
    LABELS "integration" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  # Same stack with an X server that refuses resizes: timeout + recovery path of 25.4.
  add_test(NAME rws_rdp_rich_fixed_size
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_xrdp_stack.sh $<TARGET_FILE:rws_rdp_rich_integration_tests>
            --gtest_filter=RdpRich.H_*)
  set_tests_properties(rws_rdp_rich_fixed_size PROPERTIES
    ENVIRONMENT "${_rws_rich_env};RWS_XRDP_FIXED_SIZE=1;RWS_XRDP_NO_PULSE=1"
    LABELS "integration" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
endif()
