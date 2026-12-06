# remotewm-seamless-agent: endpoint-side window agent for X11 endpoints (ADR 0009): window list, polite window
# requests, per-window pixel streams (XComposite/XDamage/MIT-SHM/XFixes) and input injection (XTEST).
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(REMOTEWM_AGENT_XCB IMPORTED_TARGET xcb xcb-composite xcb-damage xcb-xfixes xcb-shm xcb-xtest)
endif()
if(NOT TARGET remotewm::seamless OR NOT REMOTEWM_AGENT_XCB_FOUND)
  message(STATUS "remotewm-seamless-agent: skipped (needs remotewm::seamless and xcb, xcb-composite, xcb-damage, xcb-xfixes, xcb-shm, xcb-xtest dev headers)")
  return()
endif()
find_package(ZLIB QUIET)
if(NOT ZLIB_FOUND)
  message(STATUS "remotewm-seamless-agent: skipped (needs zlib for icon files)")
  return()
endif()
# Protocol v4 lazy drops (ADR 0012): a read-only FUSE view of incoming transfers when libfuse3 is available.
if(PkgConfig_FOUND)
  pkg_check_modules(REMOTEWM_AGENT_FUSE IMPORTED_TARGET fuse3>=3.12)
endif()
# Everything but main(): also compiled into the integration tests, which exercise the catalogue / image helpers directly.
set(REMOTEWM_AGENT_PARTS capture.cpp input.cpp meta.cpp apps.cpp stats.cpp image.cpp dnd.cpp transfers.cpp lazy_fs.cpp window_filter.cpp)
add_executable(remotewm-seamless-agent main.cpp ${REMOTEWM_AGENT_PARTS})
target_link_libraries(remotewm-seamless-agent PRIVATE remotewm::seamless remotewm::transfer PkgConfig::REMOTEWM_AGENT_XCB ${ZLIB_LIBRARIES} remotewm::build_flags)
target_include_directories(remotewm-seamless-agent PRIVATE ${ZLIB_INCLUDE_DIRS})
if(REMOTEWM_AGENT_FUSE_FOUND)
  target_link_libraries(remotewm-seamless-agent PRIVATE PkgConfig::REMOTEWM_AGENT_FUSE)
  target_compile_definitions(remotewm-seamless-agent PRIVATE REMOTEWM_AGENT_FUSE=1)
else()
  message(STATUS "remotewm-seamless-agent: no libfuse3 >= 3.12: lazy drops (lazy_tree) disabled, drops wait until staged")
endif()

remotewm_add_test(remotewm_seamless_agent_integration_tests
  SOURCES tests/agent_integration_test.cpp tests/per_window_integration_test.cpp
          tests/controllers_keys_integration_test.cpp tests/v3_integration_test.cpp tests/dnd_integration_test.cpp
          tests/apps_test.cpp tests/window_filter_test.cpp apps.cpp image.cpp window_filter.cpp
  DEPS remotewm::seamless PkgConfig::REMOTEWM_AGENT_XCB ${ZLIB_LIBRARIES} LABELS integration)
# Protocol v4 test peers: real Qt (xcb) windows using Qt's own XDND source / target (test-only helpers, never shipped).
find_package(Qt6 QUIET COMPONENTS Widgets)
if(TARGET Qt6::Widgets AND REMOTEWM_BUILD_TESTS)
  add_executable(remotewm-dnd-target tests/dnd_apps/dnd_target.cpp)
  add_executable(remotewm-dnd-source tests/dnd_apps/dnd_source.cpp)
  target_link_libraries(remotewm-dnd-target PRIVATE Qt6::Widgets)
  target_link_libraries(remotewm-dnd-source PRIVATE Qt6::Widgets)
endif()
# The lazy FUSE view against a real mount (skips where /dev/fuse or fusermount3 is unusable, e.g. in containers).
if(REMOTEWM_AGENT_FUSE_FOUND)
  remotewm_add_test(remotewm_seamless_agent_lazy_fs_tests SOURCES tests/lazy_fs_test.cpp lazy_fs.cpp DEPS remotewm::transfer PkgConfig::REMOTEWM_AGENT_FUSE)
  if(TARGET remotewm_seamless_agent_lazy_fs_tests)
    target_include_directories(remotewm_seamless_agent_lazy_fs_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(remotewm_seamless_agent_lazy_fs_tests PRIVATE REMOTEWM_AGENT_FUSE=1)
  endif()
endif()
if(TARGET remotewm_seamless_agent_integration_tests)
  add_dependencies(remotewm_seamless_agent_integration_tests remotewm-seamless-agent)
  if(TARGET remotewm-dnd-target)
    add_dependencies(remotewm_seamless_agent_integration_tests remotewm-dnd-target remotewm-dnd-source)
  endif()
  target_include_directories(remotewm_seamless_agent_integration_tests PRIVATE tests ${CMAKE_CURRENT_SOURCE_DIR} ${ZLIB_INCLUDE_DIRS})
  target_compile_definitions(remotewm_seamless_agent_integration_tests PRIVATE
    REMOTEWM_AGENT_PATH="$<TARGET_FILE:remotewm-seamless-agent>"
    REMOTEWM_DND_TARGET_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/remotewm-dnd-target"
    REMOTEWM_DND_SOURCE_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/remotewm-dnd-source")
  set_tests_properties(remotewm_seamless_agent_integration_tests PROPERTIES TIMEOUT 600)
endif()
