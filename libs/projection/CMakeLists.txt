rws_add_library(projection
  SOURCES src/types.cpp src/state_machine.cpp src/identity.cpp src/manager.cpp src/fake_provider.cpp
          src/platform_stubs.cpp src/xvnc_provider.cpp
  DEPS rws::base)
rws_add_test(rws_projection_tests SOURCES tests/projection_test.cpp DEPS rws::projection)
rws_add_test(rws_projection_xvnc_integration_tests SOURCES tests/xvnc_integration_test.cpp
  DEPS rws::projection LABELS integration)
