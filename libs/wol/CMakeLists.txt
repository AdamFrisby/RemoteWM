remotewm_add_library(wol SOURCES src/mac.cpp src/packet.cpp src/sender.cpp DEPS remotewm::base)
remotewm_add_test(remotewm_wol_tests SOURCES tests/wol_test.cpp DEPS remotewm::wol)
