# Shared build helpers. Module CMakeLists should use these so warnings,
# sanitizers and test registration stay uniform.
add_library(remotewm_build_flags INTERFACE)
add_library(remotewm::build_flags ALIAS remotewm_build_flags)
target_compile_options(remotewm_build_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
if(WIN32)
  # Windows controller / host builds (ADR 0016): Windows 10+ API surface, no min/max macros, lean windows.h, UTF-16 W APIs
  # are always called explicitly (no UNICODE switch).
  target_compile_definitions(remotewm_build_flags INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # llvm-mingw: Clang-only diagnostics the Linux (GCC) build never sees; `[=, this]` lambdas are the house style.
    target_compile_options(remotewm_build_flags INTERFACE -Wno-unused-lambda-capture -Wno-overloaded-virtual)
  endif()
endif()
if(REMOTEWM_WERROR)
  target_compile_options(remotewm_build_flags INTERFACE -Werror)
endif()
if(REMOTEWM_SANITIZE)
  target_compile_options(remotewm_build_flags INTERFACE -fsanitize=${REMOTEWM_SANITIZE} -fno-omit-frame-pointer)
  target_link_options(remotewm_build_flags INTERFACE -fsanitize=${REMOTEWM_SANITIZE})
endif()

# LeakSanitizer uses a helper process to suspend threads at exit. Only the
# integration-test executable gets this variant of the platform object.
# Keep the regular worker, including in sanitizer builds, fully restricted.
function(remotewm_worker_test_binary worker result)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND REMOTEWM_BUILD_TESTS AND
     REMOTEWM_SANITIZE MATCHES "(^|,)(address|leak)(,|$)")
    get_target_property(worker_dir ${worker} SOURCE_DIR)
    get_target_property(worker_libs ${worker} LINK_LIBRARIES)
    set(fixture ${worker}-lsan-test)
    add_executable(${fixture} "${worker_dir}/main.cpp" "${PROJECT_SOURCE_DIR}/libs/base/src/platform.cpp")
    target_link_libraries(${fixture} PRIVATE ${worker_libs})
    target_compile_definitions(${fixture} PRIVATE REMOTEWM_LSAN_TEST_WORKER=1)
    set_target_properties(${fixture} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
    set(${result} ${fixture} PARENT_SCOPE)
  else()
    set(${result} ${worker} PARENT_SCOPE)
  endif()
endfunction()

# remotewm_add_library(<module> SOURCES a.cpp ... [DEPS remotewm::base ...] [PRIVATE_DEPS ...])
# Creates static lib remotewm_<module>, alias remotewm::<module>, public include dir ./include.
function(remotewm_add_library module)
  cmake_parse_arguments(A "" "" "SOURCES;DEPS;PRIVATE_DEPS" ${ARGN})
  if(A_SOURCES)
    add_library(remotewm_${module} STATIC ${A_SOURCES})
    target_include_directories(remotewm_${module} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(remotewm_${module} PUBLIC ${A_DEPS} PRIVATE ${A_PRIVATE_DEPS} remotewm::build_flags)
  else()
    add_library(remotewm_${module} INTERFACE)
    target_include_directories(remotewm_${module} INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(remotewm_${module} INTERFACE ${A_DEPS})
  endif()
  add_library(remotewm::${module} ALIAS remotewm_${module})
endfunction()

# remotewm_add_test(<name> SOURCES t.cpp ... [DEPS remotewm::x ...] [LABELS unit|integration])
function(remotewm_add_test name)
  if(NOT REMOTEWM_BUILD_TESTS)
    return()
  endif()
  cmake_parse_arguments(A "" "" "SOURCES;DEPS;LABELS" ${ARGN})
  add_executable(${name} ${A_SOURCES})
  target_link_libraries(${name} PRIVATE ${A_DEPS} GTest::gtest GTest::gmock GTest::gtest_main remotewm::build_flags)
  add_test(NAME ${name} COMMAND ${name})
  if(NOT A_LABELS)
    set(A_LABELS unit)
  endif()
  set_tests_properties(${name} PROPERTIES LABELS "${A_LABELS}" TIMEOUT 120)
endfunction()

# remotewm_windows_executable(<target> "<description>" [GUI]): on Windows (ADR 0016) embeds the application manifest
# (per-monitor-v2 DPI, UTF-8 code page, long paths, asInvoker) and version information; GUI also selects the WIN32
# subsystem (no console window when core or the shell starts it). A no-op elsewhere.
function(remotewm_windows_executable target description)
  if(NOT WIN32 OR NOT TARGET ${target})
    return()
  endif()
  set(REMOTEWM_RC_NAME ${target})
  set(REMOTEWM_RC_DESCRIPTION "${description}")
  set(REMOTEWM_RC_MANIFEST "${PROJECT_SOURCE_DIR}/cmake/windows/remotewm.manifest")
  set(rc "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc")
  configure_file("${PROJECT_SOURCE_DIR}/cmake/windows/remotewm.rc.in" "${rc}" @ONLY)
  target_sources(${target} PRIVATE "${rc}")
  if("GUI" IN_LIST ARGN)
    set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE ON)
  endif()
endfunction()
