# rws_proto: generated C++ for the RWS protobuf contracts.
# Consumers: target_link_libraries(x PUBLIC rws::proto) and #include "common.pb.h" etc.
find_package(Protobuf REQUIRED)

set(RWS_PROTO_FILES
    common.proto
    frame_transport.proto
    clipboard.proto
    worker_control.proto
    core_api.proto)

set(RWS_PROTO_OUT ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${RWS_PROTO_OUT})

set(RWS_PROTO_SRCS)
set(RWS_PROTO_HDRS)
foreach(p IN LISTS RWS_PROTO_FILES)
  get_filename_component(n ${p} NAME_WE)
  list(APPEND RWS_PROTO_SRCS ${RWS_PROTO_OUT}/${n}.pb.cc)
  list(APPEND RWS_PROTO_HDRS ${RWS_PROTO_OUT}/${n}.pb.h)
endforeach()
list(TRANSFORM RWS_PROTO_FILES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/ OUTPUT_VARIABLE RWS_PROTO_ABS)

if(TARGET protobuf::protoc)
  set(RWS_PROTOC $<TARGET_FILE:protobuf::protoc>)
else()
  set(RWS_PROTOC ${Protobuf_PROTOC_EXECUTABLE})
endif()

add_custom_command(
  OUTPUT ${RWS_PROTO_SRCS} ${RWS_PROTO_HDRS}
  COMMAND ${RWS_PROTOC} --proto_path=${CMAKE_CURRENT_SOURCE_DIR} --cpp_out=${RWS_PROTO_OUT} ${RWS_PROTO_ABS}
  DEPENDS ${RWS_PROTO_ABS}
  COMMENT "Generating RWS protobuf C++"
  VERBATIM)

add_library(rws_proto STATIC ${RWS_PROTO_SRCS})
add_library(rws::proto ALIAS rws_proto)
target_include_directories(rws_proto SYSTEM PUBLIC ${RWS_PROTO_OUT})
if(TARGET protobuf::libprotobuf)
  target_link_libraries(rws_proto PUBLIC protobuf::libprotobuf)
else()
  target_include_directories(rws_proto SYSTEM PUBLIC ${Protobuf_INCLUDE_DIRS})
  target_link_libraries(rws_proto PUBLIC ${Protobuf_LIBRARIES})
endif()
target_compile_options(rws_proto PRIVATE -w)
