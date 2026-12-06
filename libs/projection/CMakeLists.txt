remotewm_add_library(projection
  SOURCES src/types.cpp src/state_machine.cpp src/identity.cpp src/manager.cpp src/fake_provider.cpp
          src/platform_stubs.cpp src/xvnc_provider.cpp
  DEPS remotewm::base)
remotewm_add_test(remotewm_projection_tests SOURCES tests/projection_test.cpp DEPS remotewm::projection)
remotewm_add_test(remotewm_projection_xvnc_integration_tests SOURCES tests/xvnc_integration_test.cpp
  DEPS remotewm::projection LABELS integration)
