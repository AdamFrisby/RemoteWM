# rws-seamless-agent: endpoint-side window agent for X11 endpoints (ADR 0009): window list, polite window
# requests, per-window pixel streams (XComposite/XDamage/MIT-SHM/XFixes) and input injection (XTEST).
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(RWS_AGENT_XCB IMPORTED_TARGET xcb xcb-composite xcb-damage xcb-xfixes xcb-shm xcb-xtest)
endif()
if(NOT TARGET rws::seamless OR NOT RWS_AGENT_XCB_FOUND)
  message(STATUS "rws-seamless-agent: skipped (needs rws::seamless and xcb, xcb-composite, xcb-damage, xcb-xfixes, xcb-shm, xcb-xtest dev headers)")
  return()
endif()
add_executable(rws-seamless-agent main.cpp capture.cpp input.cpp)
target_link_libraries(rws-seamless-agent PRIVATE rws::seamless PkgConfig::RWS_AGENT_XCB rws::build_flags)

rws_add_test(rws_seamless_agent_integration_tests
  SOURCES tests/agent_integration_test.cpp tests/per_window_integration_test.cpp
          tests/controllers_keys_integration_test.cpp
  DEPS rws::seamless PkgConfig::RWS_AGENT_XCB LABELS integration)
if(TARGET rws_seamless_agent_integration_tests)
  add_dependencies(rws_seamless_agent_integration_tests rws-seamless-agent)
  target_include_directories(rws_seamless_agent_integration_tests PRIVATE tests)
  target_compile_definitions(rws_seamless_agent_integration_tests PRIVATE
    RWS_AGENT_PATH="$<TARGET_FILE:rws-seamless-agent>")
  set_tests_properties(rws_seamless_agent_integration_tests PROPERTIES TIMEOUT 600)
endif()
