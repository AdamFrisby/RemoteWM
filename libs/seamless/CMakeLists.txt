# remotewm::seamless — seamless application windows (ADR 0009). Qt-free; zlib (frame channel compression) is the only
# third-party dependency. Linked by path, not by the ZLIB::ZLIB imported target, so consumers in other
# directories do not need their own find_package(ZLIB).
# The upstream zlib config only exports targets. FindZLIB also supplies the paths used below.
find_package(ZLIB MODULE REQUIRED)
# Protocol v4 (ADR 0012) uses remotewm::transfer; pulled in here when REMOTEWM_MODULES does not list libs/transfer.
if(NOT TARGET remotewm::transfer)
  add_subdirectory(${CMAKE_SOURCE_DIR}/libs/transfer ${CMAKE_BINARY_DIR}/libs/transfer)
endif()
set(REMOTEWM_SEAMLESS_SOURCES src/types.cpp src/tracker.cpp src/host_color.cpp src/geometry.cpp src/policy.cpp src/protocol.cpp
    src/capabilities.cpp src/json_min.cpp src/frame_codec.cpp)
if(NOT WIN32 OR NOT REMOTEWM_TRANSFER_PORTABLE_ONLY)
  # AgentClient and its transfer connection (sockets via remotewm/base/net.h; the Windows controller, ADR 0016).
  # remotewm-host for Windows (REMOTEWM_TRANSFER_PORTABLE_ONLY) only needs the protocol codecs.
  list(APPEND REMOTEWM_SEAMLESS_SOURCES src/agent_client.cpp src/agent_transfer.cpp)
endif()
remotewm_add_library(seamless
  SOURCES ${REMOTEWM_SEAMLESS_SOURCES}
  DEPS remotewm::base remotewm::transfer
  PRIVATE_DEPS ${ZLIB_LIBRARIES})
target_include_directories(remotewm_seamless PRIVATE ${ZLIB_INCLUDE_DIRS})
set(_seamless_tests tests/tracker_test.cpp tests/host_color_test.cpp tests/geometry_test.cpp tests/policy_test.cpp
    tests/protocol_test.cpp tests/frame_codec_test.cpp tests/protocol_v3_test.cpp tests/protocol_v4_test.cpp)
if(NOT WIN32)  # the agent-client tests drive fake agents over socketpair / unix sockets
  list(APPEND _seamless_tests tests/agent_client_test.cpp tests/agent_client_v3_test.cpp tests/agent_client_v4_test.cpp)
endif()
remotewm_add_test(remotewm_seamless_tests SOURCES ${_seamless_tests} DEPS remotewm::seamless)
