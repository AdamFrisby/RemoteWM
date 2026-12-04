rws_add_library(session
  SOURCES src/state_machine.cpp src/reconnect.cpp src/policy.cpp
  DEPS rws::base rws::domain)

rws_add_test(rws_session_tests
  SOURCES tests/state_machine_test.cpp tests/reconnect_test.cpp tests/policy_test.cpp
  DEPS rws::session)
