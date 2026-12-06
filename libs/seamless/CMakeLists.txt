# rws::seamless — seamless application windows (ADR 0009). Qt-free; zlib (frame channel compression) is the only
# third-party dependency. Linked by path, not by the ZLIB::ZLIB imported target, so consumers in other
# directories do not need their own find_package(ZLIB).
find_package(ZLIB REQUIRED)
# Protocol v4 (ADR 0012) uses rws::transfer; pulled in here when RWS_MODULES does not list libs/transfer.
if(NOT TARGET rws::transfer)
  add_subdirectory(${CMAKE_SOURCE_DIR}/libs/transfer ${CMAKE_BINARY_DIR}/libs/transfer)
endif()
set(RWS_SEAMLESS_SOURCES src/types.cpp src/tracker.cpp src/host_color.cpp src/geometry.cpp src/policy.cpp src/protocol.cpp
    src/capabilities.cpp src/json_min.cpp src/frame_codec.cpp)
if(NOT WIN32)
  # AgentClient and its transfer connection (POSIX sockets). rws-host for Windows only needs the protocol codecs.
  list(APPEND RWS_SEAMLESS_SOURCES src/agent_client.cpp src/agent_transfer.cpp)
endif()
rws_add_library(seamless
  SOURCES ${RWS_SEAMLESS_SOURCES}
  DEPS rws::base rws::transfer
  PRIVATE_DEPS ${ZLIB_LIBRARIES})
target_include_directories(rws_seamless PRIVATE ${ZLIB_INCLUDE_DIRS})
rws_add_test(rws_seamless_tests
  SOURCES tests/tracker_test.cpp tests/host_color_test.cpp tests/geometry_test.cpp tests/policy_test.cpp
          tests/protocol_test.cpp tests/agent_client_test.cpp tests/frame_codec_test.cpp
          tests/protocol_v3_test.cpp tests/agent_client_v3_test.cpp tests/protocol_v4_test.cpp tests/agent_client_v4_test.cpp
  DEPS rws::seamless)
