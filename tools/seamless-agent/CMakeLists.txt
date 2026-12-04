# rws-seamless-agent: endpoint-side window-list agent for X11 endpoints (ADR 0009).
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(RWS_XCB IMPORTED_TARGET xcb)
  pkg_check_modules(RWS_XCB_COMPOSITE IMPORTED_TARGET xcb-composite)
endif()
if(NOT TARGET rws::seamless OR NOT RWS_XCB_FOUND)
  message(STATUS "rws-seamless-agent: skipped (needs rws::seamless and libxcb dev headers)")
  return()
endif()
add_executable(rws-seamless-agent main.cpp)
target_link_libraries(rws-seamless-agent PRIVATE rws::seamless PkgConfig::RWS_XCB rws::build_flags)
if(RWS_XCB_COMPOSITE_FOUND)
  target_link_libraries(rws-seamless-agent PRIVATE PkgConfig::RWS_XCB_COMPOSITE)
  target_compile_definitions(rws-seamless-agent PRIVATE RWS_HAVE_XCB_COMPOSITE=1)
endif()

rws_add_test(rws_seamless_agent_integration_tests SOURCES tests/agent_integration_test.cpp
  DEPS rws::seamless LABELS integration)
if(TARGET rws_seamless_agent_integration_tests)
  add_dependencies(rws_seamless_agent_integration_tests rws-seamless-agent)
  target_compile_definitions(rws_seamless_agent_integration_tests PRIVATE
    RWS_AGENT_PATH="$<TARGET_FILE:rws-seamless-agent>")
endif()
