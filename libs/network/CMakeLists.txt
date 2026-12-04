find_package(Threads REQUIRED)
rws_add_library(network SOURCES src/probe.cpp src/reachability.cpp src/address_selection.cpp src/async_runner.cpp
                DEPS rws::base Threads::Threads)
rws_add_test(rws_network_tests SOURCES tests/network_test.cpp DEPS rws::network)
