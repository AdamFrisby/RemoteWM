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
