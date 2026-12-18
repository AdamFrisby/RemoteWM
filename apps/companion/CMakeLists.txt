# apps/companion: remotewm-companion (WoL relay, projection host, authenticated stream tunnel; design §8.12,
# §18.3, §31, Epics 2.6/4.8) + controller client library. Needs libs/base, libs/wol, libs/projection.
#
# The first part (wire/state protos, TLS transport, state store and scopes) is portable (POSIX and Windows) and
# only needs libs/base: remotewm-host (hosts/remotewm-host, ADR 0011) builds on it, also when cross-compiling for Windows
# with REMOTEWM_MODULES="libs/base;libs/seamless;apps/companion;hosts".
find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
  find_package(Protobuf REQUIRED)
endif()
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

# Wire contract.
add_library(remotewm_companion_proto STATIC proto/companion.proto)
set(_gen ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${_gen})
protobuf_generate(TARGET remotewm_companion_proto LANGUAGE cpp
                  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto PROTOC_OUT_DIR ${_gen})
target_include_directories(remotewm_companion_proto PUBLIC ${_gen})
target_link_libraries(remotewm_companion_proto PUBLIC protobuf::libprotobuf)

# On-disk config/state formats (proto3 JSON mapping; the image has no JSON library of its own).
add_library(remotewm_companion_state_proto STATIC proto/companion_state.proto)
protobuf_generate(TARGET remotewm_companion_state_proto LANGUAGE cpp
                  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto PROTOC_OUT_DIR ${_gen})
target_include_directories(remotewm_companion_state_proto PUBLIC ${_gen})
target_link_libraries(remotewm_companion_state_proto PUBLIC protobuf::libprotobuf)

# TLS 1.3 pinned-certificate transport + framing shared by client and relay (internal).
add_library(remotewm_companion_common STATIC common/tls.cpp)
target_include_directories(remotewm_companion_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(remotewm_companion_common PUBLIC remotewm::base PRIVATE OpenSSL::SSL OpenSSL::Crypto remotewm::build_flags)
if(WIN32)
  target_link_libraries(remotewm_companion_common PUBLIC ws2_32 crypt32)
endif()
remotewm_add_test(remotewm_identity_tests SOURCES tests/identity_test.cpp DEPS remotewm_companion_common)

# Persistent state (identity, enrolled controllers, one-time codes, audit) and scopes (internal).
add_library(remotewm_companion_state STATIC server/state.cpp server/scopes.cpp)
target_include_directories(remotewm_companion_state PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(remotewm_companion_state PUBLIC remotewm::base remotewm_companion_common
                      PRIVATE remotewm_companion_state_proto remotewm::build_flags)

# start_stream (ADR 0013): request handling + keying (portable); Linux process-per-session sender service.
add_library(remotewm_companion_stream STATIC server/stream_service.cpp)
target_include_directories(remotewm_companion_stream PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(remotewm_companion_stream PUBLIC remotewm::base remotewm_companion_common
                      PRIVATE remotewm_companion_proto remotewm::build_flags)

if(NOT TARGET remotewm::projection OR NOT TARGET remotewm::wol)
  message(STATUS "apps/companion: remotewm-companion skipped (needs libs/wol and libs/projection in REMOTEWM_MODULES)")
  return()
endif()

# Controller-side client that remotewm-core links: remotewm::companion_client (Qt-free).
add_library(remotewm_companion_client STATIC client/client.cpp client/store.cpp)
add_library(remotewm::companion_client ALIAS remotewm_companion_client)
target_include_directories(remotewm_companion_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/client/include)
target_link_libraries(remotewm_companion_client PUBLIC remotewm::base remotewm::wol remotewm::projection
                      PRIVATE remotewm_companion_proto remotewm_companion_state_proto remotewm_companion_common Threads::Threads remotewm::build_flags)

if(WIN32)
  # Windows controller (ADR 0016): only the client side. remotewm-companion is an endpoint daemon (Linux); Windows
  # endpoints run remotewm-host, which builds the portable parts above itself.
  return()
endif()

# Relay implementation (library so tests can run it in-process) + executable.
add_library(remotewm_companion_server STATIC server/config.cpp server/server.cpp server/projection_service.cpp)
target_include_directories(remotewm_companion_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(remotewm_companion_server PUBLIC remotewm::base remotewm::wol remotewm::projection remotewm_companion_common remotewm_companion_state
                      remotewm_companion_stream Threads::Threads
                      PRIVATE remotewm_companion_proto remotewm_companion_state_proto remotewm::build_flags)

add_executable(remotewm-companion src/main.cpp)
target_link_libraries(remotewm-companion PRIVATE remotewm_companion_server remotewm::build_flags)

remotewm_add_test(remotewm_companion_tests SOURCES tests/companion_test.cpp
             DEPS remotewm_companion_server remotewm::companion_client LABELS integration)

# Endpoint-feature integration tests: real Xvnc projection + RFB through the tunnel, and the real
# remotewm-seamless-agent under Xvfb/openbox (each part skips itself when its programs are missing).
remotewm_add_test(remotewm_companion_endpoint_tests SOURCES tests/endpoint_features_test.cpp
             DEPS remotewm_companion_server remotewm::companion_client remotewm_companion_proto LABELS integration)
if(TARGET remotewm_companion_endpoint_tests)
  set_tests_properties(remotewm_companion_endpoint_tests PROPERTIES TIMEOUT 240)
  # VncAuth needs DES. Use the in-house RFB engine's implementation (read-only test dependency):
  # link remotewm::rfb when workers/vnc is configured, otherwise compile just its self-contained des.cpp.
  if(TARGET remotewm::rfb)
    target_link_libraries(remotewm_companion_endpoint_tests PRIVATE remotewm::rfb)
  else()
    target_sources(remotewm_companion_endpoint_tests PRIVATE ${CMAKE_SOURCE_DIR}/workers/vnc/engine/src/des.cpp)
    target_include_directories(remotewm_companion_endpoint_tests PRIVATE ${CMAKE_SOURCE_DIR}/workers/vnc/engine/include)
  endif()
  # The seamless agent lives in tools/, which is configured after this module.
  target_compile_definitions(remotewm_companion_endpoint_tests PRIVATE
    REMOTEWM_AGENT_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/remotewm-seamless-agent")
  if(TARGET remotewm::seamless)
    target_link_libraries(remotewm_companion_endpoint_tests PRIVATE remotewm::seamless)
    target_compile_definitions(remotewm_companion_endpoint_tests PRIVATE REMOTEWM_HAVE_SEAMLESS=1)
    function(_remotewm_companion_agent_dependency)
      if(TARGET remotewm-seamless-agent)
        add_dependencies(remotewm_companion_endpoint_tests remotewm-seamless-agent)
      endif()
    endfunction()
    cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _remotewm_companion_agent_dependency)
  endif()
endif()
