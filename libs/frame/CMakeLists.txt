remotewm_add_library(frame SOURCES src/dirty_rects.cpp src/frame_ring.cpp DEPS remotewm::base)
find_library(REMOTEWM_LIBRT rt)
if(REMOTEWM_LIBRT)
  target_link_libraries(remotewm_frame PUBLIC ${REMOTEWM_LIBRT})
endif()
find_package(Threads REQUIRED)
remotewm_add_test(remotewm_frame_tests SOURCES tests/dirty_rects_test.cpp tests/frame_ring_test.cpp
             DEPS remotewm::frame Threads::Threads)
