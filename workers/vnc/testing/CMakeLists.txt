# Synthetic RFB server library (test/diagnostic only; own MIT implementation).
add_library(rws_rfb_testserver STATIC synthetic_server.cpp)
target_include_directories(rws_rfb_testserver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(rws_rfb_testserver PUBLIC rws::rfb PRIVATE ZLIB::ZLIB Threads::Threads rws::build_flags)
add_library(rws::rfb_testserver ALIAS rws_rfb_testserver)
