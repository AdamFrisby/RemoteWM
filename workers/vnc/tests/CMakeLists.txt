rws_add_test(rws_rfb_tests
  SOURCES des_test.cpp decoder_test.cpp hostile_test.cpp session_test.cpp
  DEPS rws::rfb ZLIB::ZLIB OpenSSL::Crypto)
rws_add_test(rws_rfb_server_tests
  SOURCES synthetic_server_test.cpp
  DEPS rws::rfb rws::rfb_testserver)
rws_add_test(rws_rfb_xvnc_integration_tests
  SOURCES xvnc_integration_test.cpp
  DEPS rws::rfb
  LABELS integration)
# macOS Screen Sharing: Apple authentication (types 30/33), approval wait, synthetic-Mac end to end.
rws_add_test(rws_rfb_apple_tests
  SOURCES apple_auth_test.cpp
  DEPS rws::rfb rws::rfb_testserver ZLIB::ZLIB OpenSSL::Crypto)
if(TARGET rws::input)
  # Modifier profile -> RFB keysyms for Mac endpoints (encoder level).
  rws_add_test(rws_rfb_mac_keys_tests
    SOURCES mac_keys_test.cpp
    DEPS rws::rfb rws::input ZLIB::ZLIB)
endif()
