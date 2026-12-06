remotewm_add_library(base SOURCES src/log.cpp src/ids.cpp src/legacy_paths.cpp)
remotewm_add_test(remotewm_base_tests SOURCES tests/base_test.cpp DEPS remotewm::base)
