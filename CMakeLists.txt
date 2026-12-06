cmake_minimum_required(VERSION 3.28)
project(RemoteWorkspaceShell VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake)

option(RWS_BUILD_TESTS "Build tests" ON)
option(RWS_WERROR "Treat warnings as errors" OFF)
set(RWS_SANITIZE "" CACHE STRING "Sanitizers, e.g. address,undefined")

# Every module is an independent subdirectory. Configure a subset with e.g.
#   -DRWS_MODULES="libs/base;libs/layout"
# (a module's dependencies must be listed too). Default (empty): everything present. The default is deliberately
# not stored in the cache, so an existing build tree picks up modules added later.
set(RWS_ALL_MODULES
    libs/base libs/domain libs/frame schemas/proto libs/ipc
    libs/layout libs/input libs/desktop libs/storage libs/vault libs/network libs/wol
    libs/clipboard libs/audio libs/projection libs/transfer libs/seamless libs/session libs/telemetry libs/platform libs/render libs/stream
    workers/vnc workers/rdp workers/stream
    apps/core apps/cli apps/companion hosts apps/shell
    tools tests)
set(RWS_MODULES "" CACHE STRING "Modules to configure (empty = all)")
if(NOT RWS_MODULES)
  set(RWS_MODULES "${RWS_ALL_MODULES}")
endif()

include(RwsHelpers)
if(RWS_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
endif()

foreach(module IN LISTS RWS_MODULES)
  if(EXISTS ${CMAKE_SOURCE_DIR}/${module}/CMakeLists.txt)
    add_subdirectory(${module})
  endif()
endforeach()
