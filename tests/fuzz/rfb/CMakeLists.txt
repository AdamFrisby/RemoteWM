# RFB parser fuzzing (design §26.10, §39.7, VNC-012).
#  - remotewm_rfb_fuzz_smoke_tests: deterministic mutation smoke test, always built with tests.
#  - remotewm_rfb_fuzzer: libFuzzer target, built with -DREMOTEWM_BUILD_FUZZERS=ON and a Clang compiler:
#      CC=clang CXX=clang++ cmake -S . -B build/vnc-fuzz -G Ninja -DREMOTEWM_BUILD_FUZZERS=ON -DREMOTEWM_BUILD_TESTS=OFF \
#          -DREMOTEWM_MODULES="libs/base;workers/vnc;tests"
#      build/vnc-fuzz/bin/remotewm_rfb_fuzzer -max_total_time=60 -max_len=4096 tests/fuzz/rfb/corpus
option(REMOTEWM_BUILD_FUZZERS "Build libFuzzer targets (requires Clang)" OFF)
if(NOT TARGET remotewm_rfb OR TARGET remotewm_rfb_fuzz_smoke_tests OR TARGET remotewm_rfb_fuzzer)
  return()
endif()
find_package(ZLIB REQUIRED)
remotewm_add_test(remotewm_rfb_fuzz_smoke_tests SOURCES fuzz_smoke_test.cpp DEPS remotewm::rfb ZLIB::ZLIB)

if(REMOTEWM_BUILD_FUZZERS)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    find_package(OpenSSL REQUIRED)
    set(_rfb ${CMAKE_SOURCE_DIR}/workers/vnc/engine)
    # Engine sources are compiled directly into the fuzzer so they carry coverage + sanitizer instrumentation.
    add_executable(remotewm_rfb_fuzzer rfb_fuzzer.cpp ${_rfb}/src/session.cpp ${_rfb}/src/pixel.cpp ${_rfb}/src/des.cpp)
    target_include_directories(remotewm_rfb_fuzzer PRIVATE ${_rfb}/include)
    target_compile_options(remotewm_rfb_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -g -O1)
    target_link_options(remotewm_rfb_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(remotewm_rfb_fuzzer PRIVATE remotewm::base ZLIB::ZLIB)
    if(REMOTEWM_TURBOJPEG_FOUND)  # same JPEG path as the shipped engine
      target_link_libraries(remotewm_rfb_fuzzer PRIVATE PkgConfig::REMOTEWM_TURBOJPEG)
      target_compile_definitions(remotewm_rfb_fuzzer PRIVATE REMOTEWM_RFB_HAVE_TURBOJPEG=1)
    endif()
  else()
    message(WARNING "REMOTEWM_BUILD_FUZZERS=ON requires Clang; skipping remotewm_rfb_fuzzer")
  endif()
endif()
