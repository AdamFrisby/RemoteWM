rws_add_library(base SOURCES src/log.cpp src/ids.cpp)
rws_add_test(rws_base_tests SOURCES tests/base_test.cpp DEPS rws::base)
