rws_add_library(wol SOURCES src/mac.cpp src/packet.cpp src/sender.cpp DEPS rws::base)
rws_add_test(rws_wol_tests SOURCES tests/wol_test.cpp DEPS rws::wol)
