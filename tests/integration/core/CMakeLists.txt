# Core integration tests (label: integration). Needs remotewm-core's lib and remotewm-mock-worker.
# Not on Windows yet (ADR 0016 phase 2: they drive POSIX helpers and X11/Xvfb peers).
if(TARGET remotewm_core_integration_tests OR NOT TARGET remotewm::core_lib OR NOT TARGET remotewm-mock-worker OR WIN32)
  return()
endif()
add_executable(remotewm_core_integration_tests core_test.cpp core_features_test.cpp core_transport_test.cpp core_companion_test.cpp core_rdp_features_test.cpp
  core_followup_test.cpp core_desktop_test.cpp core_agentless_test.cpp core_transfer_test.cpp core_stream_test.cpp core_fixture.h fake_seamless_agent.h private_desktop.h)
target_link_libraries(remotewm_core_integration_tests PRIVATE remotewm::core_lib remotewm::frame remotewm::wol remotewm::vault_ipc GTest::gtest remotewm::build_flags)
add_dependencies(remotewm_core_integration_tests remotewm-mock-worker remotewm-core)
# Optional collaborators, used when their modules are configured (tests skip otherwise):
# the real relay for relay-wake tests and the real `remotewm` CLI for the diagnostics bundle.
if("apps/companion" IN_LIST REMOTEWM_MODULES)
  add_dependencies(remotewm_core_integration_tests remotewm-companion)
endif()
if("apps/cli" IN_LIST REMOTEWM_MODULES)
  add_dependencies(remotewm_core_integration_tests remotewm)
endif()
# Real Qt XDND peers for the drag and drop tests (tools/seamless-agent, when built with Qt Widgets).
# ADR 0013: the native stream's worker and Linux sender (libs/stream; the remotewm-stream image).
foreach(helper remotewm-seamless-agent remotewm-dnd-target remotewm-dnd-source remotewm-stream-worker remotewm-stream-host)
  if(TARGET ${helper})
    add_dependencies(remotewm_core_integration_tests ${helper})
  endif()
endforeach()
# Fake logind / screensaver on a private dbus-daemon: proves the lock / sleep watcher live.
find_package(Qt6 QUIET COMPONENTS DBus)
if(Qt6DBus_FOUND)
  add_executable(remotewm-fake-login1 fake_login1.cpp)
  target_link_libraries(remotewm-fake-login1 PRIVATE Qt6::Core Qt6::DBus remotewm::build_flags)
  add_dependencies(remotewm_core_integration_tests remotewm-fake-login1)
endif()
add_test(NAME remotewm_core_integration_tests COMMAND remotewm_core_integration_tests)
set_tests_properties(remotewm_core_integration_tests PROPERTIES LABELS "integration" TIMEOUT 420)
