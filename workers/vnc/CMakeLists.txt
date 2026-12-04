# In-house RFB engine (design §21.5, §26) + diagnostics. MIT; no GPL code.
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

add_subdirectory(engine)
add_subdirectory(testing)

add_executable(rws-rfb-dump rfb_dump.cpp)
target_link_libraries(rws-rfb-dump PRIVATE rws::rfb rws::build_flags)

if(RWS_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# tests/fuzz has no aggregating CMakeLists.txt, so the RFB fuzz unit (owned by this module)
# is pulled in from here. It guards against double inclusion.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/fuzz/rfb/CMakeLists.txt)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/fuzz/rfb ${CMAKE_BINARY_DIR}/tests/fuzz/rfb)
endif()
