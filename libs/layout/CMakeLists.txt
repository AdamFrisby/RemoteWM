find_package(nlohmann_json REQUIRED)
remotewm_add_library(layout
  SOURCES src/topology.cpp src/zones.cpp src/solver.cpp src/focus.cpp src/transform.cpp src/stability.cpp src/json.cpp
  DEPS remotewm::base
  PRIVATE_DEPS nlohmann_json::nlohmann_json)
remotewm_add_test(remotewm_layout_tests
  SOURCES tests/topology_test.cpp tests/zones_test.cpp tests/solver_test.cpp tests/focus_transform_test.cpp
  DEPS remotewm::layout)
