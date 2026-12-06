# Synthetic RFB server library (test/diagnostic only; own MIT implementation).
add_library(rws_rfb_testserver STATIC synthetic_server.cpp)
target_include_directories(rws_rfb_testserver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(rws_rfb_testserver PUBLIC rws::rfb PRIVATE ZLIB::ZLIB OpenSSL::Crypto Threads::Threads rws::build_flags)
if(RWS_TURBOJPEG_FOUND)  # set by ../engine; lets the server emit Tight JPEG rectangles on request
  target_link_libraries(rws_rfb_testserver PRIVATE PkgConfig::RWS_TURBOJPEG)
  target_compile_definitions(rws_rfb_testserver PRIVATE RWS_RFB_HAVE_TURBOJPEG=1)
endif()
add_library(rws::rfb_testserver ALIAS rws_rfb_testserver)
