rws_add_library(frame SOURCES src/dirty_rects.cpp src/frame_ring.cpp DEPS rws::base)
find_library(RWS_LIBRT rt)
if(RWS_LIBRT)
  target_link_libraries(rws_frame PUBLIC ${RWS_LIBRT})
endif()
find_package(Threads REQUIRED)
rws_add_test(rws_frame_tests SOURCES tests/dirty_rects_test.cpp tests/frame_ring_test.cpp
             DEPS rws::frame Threads::Threads)
