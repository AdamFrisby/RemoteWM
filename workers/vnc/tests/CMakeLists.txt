remotewm_add_test(remotewm_rfb_tests
  SOURCES des_test.cpp decoder_test.cpp hostile_test.cpp session_test.cpp
  DEPS remotewm::rfb ZLIB::ZLIB OpenSSL::Crypto)
if(TARGET remotewm::rfb_testserver)  # not on Windows (ADR 0016): the synthetic server and Xvnc peers are POSIX
  remotewm_add_test(remotewm_rfb_server_tests
    SOURCES synthetic_server_test.cpp
    DEPS remotewm::rfb remotewm::rfb_testserver)
  remotewm_add_test(remotewm_rfb_xvnc_integration_tests
    SOURCES xvnc_integration_test.cpp
    DEPS remotewm::rfb
    LABELS integration)
  # macOS Screen Sharing: Apple authentication (types 30/33), approval wait, synthetic-Mac end to end.
  remotewm_add_test(remotewm_rfb_apple_tests
    SOURCES apple_auth_test.cpp
    DEPS remotewm::rfb remotewm::rfb_testserver ZLIB::ZLIB OpenSSL::Crypto)
endif()
if(TARGET remotewm::input)
  # Modifier profile -> RFB keysyms for Mac endpoints (encoder level).
  remotewm_add_test(remotewm_rfb_mac_keys_tests
    SOURCES mac_keys_test.cpp
    DEPS remotewm::rfb remotewm::input ZLIB::ZLIB)
endif()
