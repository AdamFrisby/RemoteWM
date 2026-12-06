# Synthetic RFB server library (test/diagnostic only; own MIT implementation).
add_library(remotewm_rfb_testserver STATIC synthetic_server.cpp)
target_include_directories(remotewm_rfb_testserver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(remotewm_rfb_testserver PUBLIC remotewm::rfb PRIVATE ZLIB::ZLIB OpenSSL::Crypto Threads::Threads remotewm::build_flags)
if(REMOTEWM_TURBOJPEG_FOUND)  # set by ../engine; lets the server emit Tight JPEG rectangles on request
  target_link_libraries(remotewm_rfb_testserver PRIVATE PkgConfig::REMOTEWM_TURBOJPEG)
  target_compile_definitions(remotewm_rfb_testserver PRIVATE REMOTEWM_RFB_HAVE_TURBOJPEG=1)
endif()
add_library(remotewm::rfb_testserver ALIAS remotewm_rfb_testserver)
