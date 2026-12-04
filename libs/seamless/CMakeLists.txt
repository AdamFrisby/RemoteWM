# rws::seamless — seamless application windows (ADR 0009). Qt-free, no third-party dependencies.
rws_add_library(seamless
  SOURCES src/types.cpp src/tracker.cpp src/host_color.cpp src/geometry.cpp src/policy.cpp src/protocol.cpp
          src/capabilities.cpp src/json_min.cpp src/agent_client.cpp
  DEPS rws::base)
rws_add_test(rws_seamless_tests
  SOURCES tests/tracker_test.cpp tests/host_color_test.cpp tests/geometry_test.cpp tests/policy_test.cpp
          tests/protocol_test.cpp tests/agent_client_test.cpp
  DEPS rws::seamless)
