remotewm_add_library(session
  SOURCES src/state_machine.cpp src/reconnect.cpp src/policy.cpp
  DEPS remotewm::base remotewm::domain)

remotewm_add_test(remotewm_session_tests
  SOURCES tests/state_machine_test.cpp tests/reconnect_test.cpp tests/policy_test.cpp
  DEPS remotewm::session)
