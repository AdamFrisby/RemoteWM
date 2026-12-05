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
find_package(ZLIB QUIET)
if(NOT ZLIB_FOUND)
  message(STATUS "rws-seamless-agent: skipped (needs zlib for icon files)")
  return()
endif()
# Everything but main(): also compiled into the integration tests, which exercise the catalogue / image helpers directly.
set(RWS_AGENT_PARTS capture.cpp input.cpp meta.cpp apps.cpp stats.cpp image.cpp)
add_executable(rws-seamless-agent main.cpp ${RWS_AGENT_PARTS})
target_link_libraries(rws-seamless-agent PRIVATE rws::seamless PkgConfig::RWS_AGENT_XCB ${ZLIB_LIBRARIES} rws::build_flags)
target_include_directories(rws-seamless-agent PRIVATE ${ZLIB_INCLUDE_DIRS})

rws_add_test(rws_seamless_agent_integration_tests
  SOURCES tests/agent_integration_test.cpp tests/per_window_integration_test.cpp
          tests/controllers_keys_integration_test.cpp tests/v3_integration_test.cpp
          tests/apps_test.cpp apps.cpp image.cpp
  DEPS rws::seamless PkgConfig::RWS_AGENT_XCB ${ZLIB_LIBRARIES} LABELS integration)
if(TARGET rws_seamless_agent_integration_tests)
  add_dependencies(rws_seamless_agent_integration_tests rws-seamless-agent)
  target_include_directories(rws_seamless_agent_integration_tests PRIVATE tests ${CMAKE_CURRENT_SOURCE_DIR} ${ZLIB_INCLUDE_DIRS})
  target_compile_definitions(rws_seamless_agent_integration_tests PRIVATE
    RWS_AGENT_PATH="$<TARGET_FILE:rws-seamless-agent>")
  set_tests_properties(rws_seamless_agent_integration_tests PROPERTIES TIMEOUT 600)
endif()
