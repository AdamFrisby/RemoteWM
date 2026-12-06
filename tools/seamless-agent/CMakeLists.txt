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
# Protocol v4 lazy drops (ADR 0012): a read-only FUSE view of incoming transfers when libfuse3 is available.
if(PkgConfig_FOUND)
  pkg_check_modules(RWS_AGENT_FUSE IMPORTED_TARGET fuse3>=3.12)
endif()
# Everything but main(): also compiled into the integration tests, which exercise the catalogue / image helpers directly.
set(RWS_AGENT_PARTS capture.cpp input.cpp meta.cpp apps.cpp stats.cpp image.cpp dnd.cpp transfers.cpp lazy_fs.cpp window_filter.cpp)
add_executable(rws-seamless-agent main.cpp ${RWS_AGENT_PARTS})
target_link_libraries(rws-seamless-agent PRIVATE rws::seamless rws::transfer PkgConfig::RWS_AGENT_XCB ${ZLIB_LIBRARIES} rws::build_flags)
target_include_directories(rws-seamless-agent PRIVATE ${ZLIB_INCLUDE_DIRS})
if(RWS_AGENT_FUSE_FOUND)
  target_link_libraries(rws-seamless-agent PRIVATE PkgConfig::RWS_AGENT_FUSE)
  target_compile_definitions(rws-seamless-agent PRIVATE RWS_AGENT_FUSE=1)
else()
  message(STATUS "rws-seamless-agent: no libfuse3 >= 3.12: lazy drops (lazy_tree) disabled, drops wait until staged")
endif()

rws_add_test(rws_seamless_agent_integration_tests
  SOURCES tests/agent_integration_test.cpp tests/per_window_integration_test.cpp
          tests/controllers_keys_integration_test.cpp tests/v3_integration_test.cpp tests/dnd_integration_test.cpp
          tests/apps_test.cpp tests/window_filter_test.cpp apps.cpp image.cpp window_filter.cpp
  DEPS rws::seamless PkgConfig::RWS_AGENT_XCB ${ZLIB_LIBRARIES} LABELS integration)
# Protocol v4 test peers: real Qt (xcb) windows using Qt's own XDND source / target (test-only helpers, never shipped).
find_package(Qt6 QUIET COMPONENTS Widgets)
if(TARGET Qt6::Widgets AND RWS_BUILD_TESTS)
  add_executable(rws-dnd-target tests/dnd_apps/dnd_target.cpp)
  add_executable(rws-dnd-source tests/dnd_apps/dnd_source.cpp)
  target_link_libraries(rws-dnd-target PRIVATE Qt6::Widgets)
  target_link_libraries(rws-dnd-source PRIVATE Qt6::Widgets)
endif()
# The lazy FUSE view against a real mount (skips where /dev/fuse or fusermount3 is unusable, e.g. in containers).
if(RWS_AGENT_FUSE_FOUND)
  rws_add_test(rws_seamless_agent_lazy_fs_tests SOURCES tests/lazy_fs_test.cpp lazy_fs.cpp DEPS rws::transfer PkgConfig::RWS_AGENT_FUSE)
  if(TARGET rws_seamless_agent_lazy_fs_tests)
    target_include_directories(rws_seamless_agent_lazy_fs_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(rws_seamless_agent_lazy_fs_tests PRIVATE RWS_AGENT_FUSE=1)
  endif()
endif()
if(TARGET rws_seamless_agent_integration_tests)
  add_dependencies(rws_seamless_agent_integration_tests rws-seamless-agent)
  if(TARGET rws-dnd-target)
    add_dependencies(rws_seamless_agent_integration_tests rws-dnd-target rws-dnd-source)
  endif()
  target_include_directories(rws_seamless_agent_integration_tests PRIVATE tests ${CMAKE_CURRENT_SOURCE_DIR} ${ZLIB_INCLUDE_DIRS})
  target_compile_definitions(rws_seamless_agent_integration_tests PRIVATE
    RWS_AGENT_PATH="$<TARGET_FILE:rws-seamless-agent>"
    RWS_DND_TARGET_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/rws-dnd-target"
    RWS_DND_SOURCE_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/rws-dnd-source")
  set_tests_properties(rws_seamless_agent_integration_tests PROPERTIES TIMEOUT 600)
endif()
