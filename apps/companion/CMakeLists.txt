# apps/companion: rws-companion (WoL relay, projection host, authenticated stream tunnel; design §8.12,
# §18.3, §31, Epics 2.6/4.8) + controller client library. Needs libs/base, libs/wol, libs/projection.
#
# The first part (wire/state protos, TLS transport, state store and scopes) is portable (POSIX and Windows) and
# only needs libs/base: rws-host (hosts/rws-host, ADR 0011) builds on it, also when cross-compiling for Windows
# with RWS_MODULES="libs/base;libs/seamless;apps/companion;hosts".
find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
  find_package(Protobuf REQUIRED)
endif()
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

# Wire contract.
add_library(rws_companion_proto STATIC proto/companion.proto)
set(_gen ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${_gen})
protobuf_generate(TARGET rws_companion_proto LANGUAGE cpp
                  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto PROTOC_OUT_DIR ${_gen})
target_include_directories(rws_companion_proto PUBLIC ${_gen})
target_link_libraries(rws_companion_proto PUBLIC protobuf::libprotobuf)

# On-disk config/state formats (proto3 JSON mapping; the image has no JSON library of its own).
add_library(rws_companion_state_proto STATIC proto/companion_state.proto)
protobuf_generate(TARGET rws_companion_state_proto LANGUAGE cpp
                  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto PROTOC_OUT_DIR ${_gen})
target_include_directories(rws_companion_state_proto PUBLIC ${_gen})
target_link_libraries(rws_companion_state_proto PUBLIC protobuf::libprotobuf)

# TLS 1.3 pinned-certificate transport + framing shared by client and relay (internal).
add_library(rws_companion_common STATIC common/tls.cpp)
target_include_directories(rws_companion_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(rws_companion_common PUBLIC rws::base PRIVATE OpenSSL::SSL OpenSSL::Crypto rws::build_flags)
if(WIN32)
  target_link_libraries(rws_companion_common PUBLIC ws2_32 crypt32)
endif()

# Persistent state (identity, enrolled controllers, one-time codes, audit) and scopes (internal).
add_library(rws_companion_state STATIC server/state.cpp server/scopes.cpp)
target_include_directories(rws_companion_state PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(rws_companion_state PUBLIC rws::base rws_companion_common
                      PRIVATE rws_companion_state_proto rws::build_flags)

# start_stream (ADR 0013): request handling + keying (portable); Linux process-per-session sender service.
add_library(rws_companion_stream STATIC server/stream_service.cpp)
target_include_directories(rws_companion_stream PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(rws_companion_stream PUBLIC rws::base rws_companion_common
                      PRIVATE rws_companion_proto rws::build_flags)

if(NOT TARGET rws::projection OR NOT TARGET rws::wol)
  message(STATUS "apps/companion: rws-companion skipped (needs libs/wol and libs/projection in RWS_MODULES)")
  return()
endif()

# Controller-side client that rws-core links: rws::companion_client (Qt-free).
add_library(rws_companion_client STATIC client/client.cpp client/store.cpp)
add_library(rws::companion_client ALIAS rws_companion_client)
target_include_directories(rws_companion_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/client/include)
target_link_libraries(rws_companion_client PUBLIC rws::base rws::wol rws::projection
                      PRIVATE rws_companion_proto rws_companion_state_proto rws_companion_common Threads::Threads rws::build_flags)

# Relay implementation (library so tests can run it in-process) + executable.
add_library(rws_companion_server STATIC server/config.cpp server/server.cpp server/projection_service.cpp)
target_include_directories(rws_companion_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(rws_companion_server PUBLIC rws::base rws::wol rws::projection rws_companion_common rws_companion_state
                      rws_companion_stream Threads::Threads
                      PRIVATE rws_companion_proto rws_companion_state_proto rws::build_flags)

add_executable(rws-companion src/main.cpp)
target_link_libraries(rws-companion PRIVATE rws_companion_server rws::build_flags)

rws_add_test(rws_companion_tests SOURCES tests/companion_test.cpp
             DEPS rws_companion_server rws::companion_client LABELS integration)

# Endpoint-feature integration tests: real Xvnc projection + RFB through the tunnel, and the real
# rws-seamless-agent under Xvfb/openbox (each part skips itself when its programs are missing).
rws_add_test(rws_companion_endpoint_tests SOURCES tests/endpoint_features_test.cpp
             DEPS rws_companion_server rws::companion_client rws_companion_proto LABELS integration)
if(TARGET rws_companion_endpoint_tests)
  set_tests_properties(rws_companion_endpoint_tests PROPERTIES TIMEOUT 240)
  # VncAuth needs DES. Use the in-house RFB engine's implementation (read-only test dependency):
  # link rws::rfb when workers/vnc is configured, otherwise compile just its self-contained des.cpp.
  if(TARGET rws::rfb)
    target_link_libraries(rws_companion_endpoint_tests PRIVATE rws::rfb)
  else()
    target_sources(rws_companion_endpoint_tests PRIVATE ${CMAKE_SOURCE_DIR}/workers/vnc/engine/src/des.cpp)
    target_include_directories(rws_companion_endpoint_tests PRIVATE ${CMAKE_SOURCE_DIR}/workers/vnc/engine/include)
  endif()
  # The seamless agent lives in tools/, which is configured after this module.
  target_compile_definitions(rws_companion_endpoint_tests PRIVATE
    RWS_AGENT_PATH="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/rws-seamless-agent")
  if(TARGET rws::seamless)
    target_link_libraries(rws_companion_endpoint_tests PRIVATE rws::seamless)
    target_compile_definitions(rws_companion_endpoint_tests PRIVATE RWS_HAVE_SEAMLESS=1)
    function(_rws_companion_agent_dependency)
      if(TARGET rws-seamless-agent)
        add_dependencies(rws_companion_endpoint_tests rws-seamless-agent)
      endif()
    endfunction()
    cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _rws_companion_agent_dependency)
  endif()
endif()
