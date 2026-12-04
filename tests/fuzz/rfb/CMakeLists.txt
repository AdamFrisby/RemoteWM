# RFB parser fuzzing (design §26.10, §39.7, VNC-012).
#  - rws_rfb_fuzz_smoke_tests: deterministic mutation smoke test, always built with tests.
#  - rws_rfb_fuzzer: libFuzzer target, built with -DRWS_BUILD_FUZZERS=ON and a Clang compiler:
#      CC=clang CXX=clang++ cmake -S . -B build/vnc-fuzz -G Ninja -DRWS_BUILD_FUZZERS=ON -DRWS_BUILD_TESTS=OFF \
#          -DRWS_MODULES="libs/base;workers/vnc;tests"
#      build/vnc-fuzz/bin/rws_rfb_fuzzer -max_total_time=60 -max_len=4096 tests/fuzz/rfb/corpus
option(RWS_BUILD_FUZZERS "Build libFuzzer targets (requires Clang)" OFF)
if(NOT TARGET rws_rfb OR TARGET rws_rfb_fuzz_smoke_tests OR TARGET rws_rfb_fuzzer)
  return()
endif()
find_package(ZLIB REQUIRED)
rws_add_test(rws_rfb_fuzz_smoke_tests SOURCES fuzz_smoke_test.cpp DEPS rws::rfb ZLIB::ZLIB)

if(RWS_BUILD_FUZZERS)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    find_package(OpenSSL REQUIRED)
    set(_rfb ${CMAKE_SOURCE_DIR}/workers/vnc/engine)
    # Engine sources are compiled directly into the fuzzer so they carry coverage + sanitizer instrumentation.
    add_executable(rws_rfb_fuzzer rfb_fuzzer.cpp ${_rfb}/src/session.cpp ${_rfb}/src/pixel.cpp ${_rfb}/src/des.cpp)
    target_include_directories(rws_rfb_fuzzer PRIVATE ${_rfb}/include)
    target_compile_options(rws_rfb_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -g -O1)
    target_link_options(rws_rfb_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(rws_rfb_fuzzer PRIVATE rws::base ZLIB::ZLIB)
    if(RWS_TURBOJPEG_FOUND)  # same JPEG path as the shipped engine
      target_link_libraries(rws_rfb_fuzzer PRIVATE PkgConfig::RWS_TURBOJPEG)
      target_compile_definitions(rws_rfb_fuzzer PRIVATE RWS_RFB_HAVE_TURBOJPEG=1)
    endif()
  else()
    message(WARNING "RWS_BUILD_FUZZERS=ON requires Clang; skipping rws_rfb_fuzzer")
  endif()
endif()
