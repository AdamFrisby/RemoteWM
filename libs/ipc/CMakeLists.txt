find_package(Qt6 REQUIRED COMPONENTS Core Network)

remotewm_add_library(ipc
  SOURCES
    src/framing.cpp
    src/auth.cpp
    src/paths.cpp
    src/fd_passing.cpp
    src/connection.cpp
    src/server.cpp
    src/client.cpp
    include/remotewm/ipc/connection.h
    include/remotewm/ipc/server.h
    include/remotewm/ipc/client.h
  DEPS remotewm::base remotewm::proto Qt6::Core Qt6::Network)
set_target_properties(remotewm_ipc PROPERTIES AUTOMOC ON)

if(REMOTEWM_BUILD_TESTS)
  # Own main(): tests need a QCoreApplication, so do not use gtest_main.
  add_executable(remotewm_ipc_tests tests/ipc_tests.cpp)
  target_link_libraries(remotewm_ipc_tests PRIVATE remotewm::ipc GTest::gtest remotewm::build_flags)
  add_test(NAME remotewm_ipc_tests COMMAND remotewm_ipc_tests)
  set_tests_properties(remotewm_ipc_tests PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
