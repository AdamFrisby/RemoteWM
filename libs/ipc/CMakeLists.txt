find_package(Qt6 REQUIRED COMPONENTS Core Network)

rws_add_library(ipc
  SOURCES
    src/framing.cpp
    src/auth.cpp
    src/paths.cpp
    src/fd_passing.cpp
    src/connection.cpp
    src/server.cpp
    src/client.cpp
    include/rws/ipc/connection.h
    include/rws/ipc/server.h
    include/rws/ipc/client.h
  DEPS rws::base rws::proto Qt6::Core Qt6::Network)
set_target_properties(rws_ipc PROPERTIES AUTOMOC ON)

if(RWS_BUILD_TESTS)
  # Own main(): tests need a QCoreApplication, so do not use gtest_main.
  add_executable(rws_ipc_tests tests/ipc_tests.cpp)
  target_link_libraries(rws_ipc_tests PRIVATE rws::ipc GTest::gtest rws::build_flags)
  add_test(NAME rws_ipc_tests COMMAND rws_ipc_tests)
  set_tests_properties(rws_ipc_tests PROPERTIES LABELS "unit" TIMEOUT 120)
endif()
