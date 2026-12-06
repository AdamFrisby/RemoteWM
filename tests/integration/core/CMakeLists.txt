# Core integration tests (label: integration). Needs rws-core's lib and rws-mock-worker.
if(TARGET rws_core_integration_tests OR NOT TARGET rws::core_lib OR NOT TARGET rws-mock-worker)
  return()
endif()
add_executable(rws_core_integration_tests core_test.cpp core_features_test.cpp core_transport_test.cpp core_companion_test.cpp core_rdp_features_test.cpp
  core_followup_test.cpp core_desktop_test.cpp core_agentless_test.cpp core_transfer_test.cpp core_stream_test.cpp core_fixture.h fake_seamless_agent.h private_desktop.h)
target_link_libraries(rws_core_integration_tests PRIVATE rws::core_lib rws::frame rws::wol rws::vault_ipc GTest::gtest rws::build_flags)
add_dependencies(rws_core_integration_tests rws-mock-worker rws-core)
# Optional collaborators, used when their modules are configured (tests skip otherwise):
# the real relay for relay-wake tests and the real `rws` CLI for the diagnostics bundle.
if("apps/companion" IN_LIST RWS_MODULES)
  add_dependencies(rws_core_integration_tests rws-companion)
endif()
if("apps/cli" IN_LIST RWS_MODULES)
  add_dependencies(rws_core_integration_tests rws)
endif()
# Real Qt XDND peers for the drag and drop tests (tools/seamless-agent, when built with Qt Widgets).
# ADR 0013: the native stream's worker and Linux sender (libs/stream; the rws-stream image).
foreach(helper rws-seamless-agent rws-dnd-target rws-dnd-source rws-stream-worker rws-stream-host)
  if(TARGET ${helper})
    add_dependencies(rws_core_integration_tests ${helper})
  endif()
endforeach()
# Fake logind / screensaver on a private dbus-daemon: proves the lock / sleep watcher live.
find_package(Qt6 QUIET COMPONENTS DBus)
if(Qt6DBus_FOUND)
  add_executable(rws-fake-login1 fake_login1.cpp)
  target_link_libraries(rws-fake-login1 PRIVATE Qt6::Core Qt6::DBus rws::build_flags)
  add_dependencies(rws_core_integration_tests rws-fake-login1)
endif()
add_test(NAME rws_core_integration_tests COMMAND rws_core_integration_tests)
set_tests_properties(rws_core_integration_tests PROPERTIES LABELS "integration" TIMEOUT 420)
