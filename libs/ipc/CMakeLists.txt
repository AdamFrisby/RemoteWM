find_package(Qt6 REQUIRED COMPONENTS Core Network)

if(WIN32)
  set(_ipc_platform_sources src/connection_win.cpp src/win_peer.cpp)  # named pipes, brokered handles (ADR 0016)
else()
  set(_ipc_platform_sources src/fd_passing.cpp src/connection.cpp)
endif()
remotewm_add_library(ipc
  SOURCES
    src/framing.cpp
    src/auth.cpp
    src/paths.cpp
    ${_ipc_platform_sources}
    src/server.cpp
    src/client.cpp
    include/remotewm/ipc/connection.h
    include/remotewm/ipc/server.h
    include/remotewm/ipc/client.h
  DEPS remotewm::base remotewm::proto Qt6::Core Qt6::Network)
set_target_properties(remotewm_ipc PROPERTIES AUTOMOC ON)

if(REMOTEWM_BUILD_TESTS)
  # Own main(): tests need a QCoreApplication, so do not use gtest_main.
  if(WIN32)
    add_executable(remotewm_ipc_tests tests/ipc_win_tests.cpp)  # named pipes + brokered handles (ADR 0016)
  else()
    add_executable(remotewm_ipc_tests tests/ipc_tests.cpp)
  endif()
  target_link_libraries(remotewm_ipc_tests PRIVATE remotewm::ipc GTest::gtest remotewm::build_flags)
  add_test(NAME remotewm_ipc_tests COMMAND remotewm_ipc_tests)
  set_tests_properties(remotewm_ipc_tests PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
