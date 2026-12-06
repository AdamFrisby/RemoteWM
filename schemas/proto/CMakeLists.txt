# remotewm_proto: generated C++ for the RemoteWM protobuf contracts.
# Consumers: target_link_libraries(x PUBLIC remotewm::proto) and #include "common.pb.h" etc.
find_package(Protobuf REQUIRED)

set(REMOTEWM_PROTO_FILES
    common.proto
    frame_transport.proto
    clipboard.proto
    worker_control.proto
    core_api.proto)

set(REMOTEWM_PROTO_OUT ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${REMOTEWM_PROTO_OUT})

set(REMOTEWM_PROTO_SRCS)
set(REMOTEWM_PROTO_HDRS)
foreach(p IN LISTS REMOTEWM_PROTO_FILES)
  get_filename_component(n ${p} NAME_WE)
  list(APPEND REMOTEWM_PROTO_SRCS ${REMOTEWM_PROTO_OUT}/${n}.pb.cc)
  list(APPEND REMOTEWM_PROTO_HDRS ${REMOTEWM_PROTO_OUT}/${n}.pb.h)
endforeach()
list(TRANSFORM REMOTEWM_PROTO_FILES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/ OUTPUT_VARIABLE REMOTEWM_PROTO_ABS)

if(TARGET protobuf::protoc)
  set(REMOTEWM_PROTOC $<TARGET_FILE:protobuf::protoc>)
else()
  set(REMOTEWM_PROTOC ${Protobuf_PROTOC_EXECUTABLE})
endif()

add_custom_command(
  OUTPUT ${REMOTEWM_PROTO_SRCS} ${REMOTEWM_PROTO_HDRS}
  COMMAND ${REMOTEWM_PROTOC} --proto_path=${CMAKE_CURRENT_SOURCE_DIR} --cpp_out=${REMOTEWM_PROTO_OUT} ${REMOTEWM_PROTO_ABS}
  DEPENDS ${REMOTEWM_PROTO_ABS}
  COMMENT "Generating RemoteWM protobuf C++"
  VERBATIM)

add_library(remotewm_proto STATIC ${REMOTEWM_PROTO_SRCS})
add_library(remotewm::proto ALIAS remotewm_proto)
target_include_directories(remotewm_proto SYSTEM PUBLIC ${REMOTEWM_PROTO_OUT})
if(TARGET protobuf::libprotobuf)
  target_link_libraries(remotewm_proto PUBLIC protobuf::libprotobuf)
else()
  target_include_directories(remotewm_proto SYSTEM PUBLIC ${Protobuf_INCLUDE_DIRS})
  target_link_libraries(remotewm_proto PUBLIC ${Protobuf_LIBRARIES})
endif()
target_compile_options(remotewm_proto PRIVATE -w)
