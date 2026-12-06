rws_add_library(rfb
  SOURCES src/apple_auth.cpp src/des.cpp src/pixel.cpp src/session.cpp src/transport.cpp src/client.cpp
  DEPS rws::base
  PRIVATE_DEPS ZLIB::ZLIB OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

# Tight JPEG (lossy): see ../CMakeLists.txt. Without libturbojpeg the engine never advertises a JPEG
# quality level, so servers stay lossless.
if(RWS_TURBOJPEG_FOUND)
  target_link_libraries(rws_rfb PRIVATE PkgConfig::RWS_TURBOJPEG)
  target_compile_definitions(rws_rfb PRIVATE RWS_RFB_HAVE_TURBOJPEG=1)
else()
  message(STATUS "rws vnc: libturbojpeg not found, Tight JPEG disabled (lossless encodings only)")
endif()
