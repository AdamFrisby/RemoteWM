find_package(Threads REQUIRED)
remotewm_add_library(network SOURCES src/probe.cpp src/reachability.cpp src/address_selection.cpp src/async_runner.cpp
                DEPS remotewm::base Threads::Threads)
remotewm_add_test(remotewm_network_tests SOURCES tests/network_test.cpp DEPS remotewm::network)
