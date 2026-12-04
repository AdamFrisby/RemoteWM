rws_add_library(clipboard SOURCES src/trust.cpp src/broker.cpp DEPS rws::base)
rws_add_test(rws_clipboard_tests SOURCES tests/clipboard_test.cpp DEPS rws::clipboard)
