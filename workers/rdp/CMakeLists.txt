# workers/rdp: FreeRDP 3 engine (design §25). All FreeRDP API use is confined to engine/src.
find_package(PkgConfig REQUIRED)
# Optional FreeRDP from a private prefix instead of the distro packages, e.g. the H.264-capable build made by
# scripts/freerdp-h264.sh (README "H.264"). Its lib/ is put into the RPATH of everything linking FreeRDP here,
# so the worker runs against that prefix without LD_LIBRARY_PATH.
set(REMOTEWM_FREERDP_PREFIX "" CACHE PATH "FreeRDP 3 install prefix to use instead of the system FreeRDP (empty = pkg-config default)")
if(REMOTEWM_FREERDP_PREFIX)
  if(NOT EXISTS "${REMOTEWM_FREERDP_PREFIX}/lib/pkgconfig/freerdp3.pc")
    message(FATAL_ERROR "REMOTEWM_FREERDP_PREFIX=${REMOTEWM_FREERDP_PREFIX}: lib/pkgconfig/freerdp3.pc not found")
  endif()
  set(ENV{PKG_CONFIG_PATH} "${REMOTEWM_FREERDP_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
  set(CMAKE_BUILD_RPATH "${REMOTEWM_FREERDP_PREFIX}/lib" ${CMAKE_BUILD_RPATH})
  set(CMAKE_INSTALL_RPATH "${REMOTEWM_FREERDP_PREFIX}/lib" ${CMAKE_INSTALL_RPATH})
endif()
if(NOT TARGET PkgConfig::REMOTEWM_FREERDP)
  pkg_check_modules(REMOTEWM_FREERDP REQUIRED IMPORTED_TARGET GLOBAL freerdp3 freerdp-client3 winpr3)
endif()
message(STATUS "remotewm rdp: FreeRDP ${REMOTEWM_FREERDP_freerdp3_VERSION} (${REMOTEWM_FREERDP_freerdp3_PREFIX})")
add_subdirectory(engine)
add_subdirectory(tools)
add_subdirectory(worker)
# tests/integration has no forwarding CMakeLists.txt (not owned by this module), so pull our
# integration test in from here; the test dir guards against double inclusion.
if(REMOTEWM_BUILD_TESTS AND EXISTS ${CMAKE_SOURCE_DIR}/tests/integration/rdp/CMakeLists.txt)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tests/integration/rdp ${CMAKE_BINARY_DIR}/tests/integration/rdp)
endif()
