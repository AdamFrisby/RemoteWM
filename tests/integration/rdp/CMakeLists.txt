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
