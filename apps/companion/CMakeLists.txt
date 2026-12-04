# apps/companion: rws-companion relay (design §18.3, §31, Epic 2.6) + controller client library.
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

# Controller-side client that rws-core links: rws::companion_client (Qt-free).
add_library(rws_companion_client STATIC client/client.cpp)
add_library(rws::companion_client ALIAS rws_companion_client)
target_include_directories(rws_companion_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/client/include)
target_link_libraries(rws_companion_client PUBLIC rws::base rws::wol
                      PRIVATE rws_companion_proto rws_companion_common rws::build_flags)

# Relay implementation (library so tests can run it in-process) + executable.
add_library(rws_companion_server STATIC server/config.cpp server/state.cpp server/server.cpp)
target_include_directories(rws_companion_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/server)
target_link_libraries(rws_companion_server PUBLIC rws::base rws::wol rws_companion_common Threads::Threads
                      PRIVATE rws_companion_proto rws_companion_state_proto rws::build_flags)

add_executable(rws-companion src/main.cpp)
target_link_libraries(rws-companion PRIVATE rws_companion_server rws::build_flags)

rws_add_test(rws_companion_tests SOURCES tests/companion_test.cpp
             DEPS rws_companion_server rws::companion_client LABELS integration)
