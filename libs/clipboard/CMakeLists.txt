remotewm_add_library(clipboard SOURCES src/trust.cpp src/broker.cpp DEPS remotewm::base)
remotewm_add_test(remotewm_clipboard_tests SOURCES tests/clipboard_test.cpp DEPS remotewm::clipboard)
