set(_projection_sources src/types.cpp src/state_machine.cpp src/identity.cpp src/manager.cpp src/fake_provider.cpp
    src/platform_stubs.cpp)
if(NOT WIN32)
  list(APPEND _projection_sources src/xvnc_provider.cpp)  # endpoint side (Linux companion); the controller only drives it
endif()
remotewm_add_library(projection SOURCES ${_projection_sources} DEPS remotewm::base)
remotewm_add_test(remotewm_projection_tests SOURCES tests/projection_test.cpp DEPS remotewm::projection)
if(NOT WIN32)
  remotewm_add_test(remotewm_projection_xvnc_integration_tests SOURCES tests/xvnc_integration_test.cpp
    DEPS remotewm::projection LABELS integration)
endif()
