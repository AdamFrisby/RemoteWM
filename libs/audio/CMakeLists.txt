remotewm_add_library(audio SOURCES src/policy.cpp DEPS remotewm::base)
remotewm_add_test(remotewm_audio_tests SOURCES tests/audio_test.cpp DEPS remotewm::audio)
