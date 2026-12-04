rws_add_library(audio SOURCES src/policy.cpp DEPS rws::base)
rws_add_test(rws_audio_tests SOURCES tests/audio_test.cpp DEPS rws::audio)
