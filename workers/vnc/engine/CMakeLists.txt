rws_add_library(rfb
  SOURCES src/des.cpp src/pixel.cpp src/session.cpp src/transport.cpp src/client.cpp
  DEPS rws::base
  PRIVATE_DEPS ZLIB::ZLIB OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
