remotewm_add_library(input
  SOURCES src/keymap.cpp src/encoders.cpp src/modifier_profile.cpp src/leader.cpp src/pointer.cpp src/router.cpp
          src/platform_adapter.cpp src/key_state.cpp
  DEPS remotewm::base)
remotewm_add_test(remotewm_input_tests
  SOURCES tests/keymap_test.cpp tests/leader_test.cpp tests/router_test.cpp tests/profile_encoder_test.cpp
  DEPS remotewm::input)
