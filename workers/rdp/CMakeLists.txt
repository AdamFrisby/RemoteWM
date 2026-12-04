# workers/rdp: FreeRDP 3 engine (design §25). All FreeRDP API use is confined to engine/src.
find_package(PkgConfig REQUIRED)
if(NOT TARGET PkgConfig::RWS_FREERDP)
  pkg_check_modules(RWS_FREERDP REQUIRED IMPORTED_TARGET GLOBAL freerdp3 freerdp-client3 winpr3)
endif()
message(STATUS "rws rdp: FreeRDP ${RWS_FREERDP_freerdp3_VERSION}")
add_subdirectory(engine)
add_subdirectory(tools)
add_subdirectory(worker)
# tests/integration has no forwarding CMakeLists.txt (not owned by this module), so pull our
# integration test in from here; the test dir guards against double inclusion.
if(RWS_BUILD_TESTS AND EXISTS ${CMAKE_SOURCE_DIR}/tests/integration/rdp/CMakeLists.txt)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/integration/rdp ${CMAKE_BINARY_DIR}/tests/integration/rdp)
endif()
