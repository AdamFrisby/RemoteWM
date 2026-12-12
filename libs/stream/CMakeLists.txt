# remotewm::stream - native low-latency stream (ADR 0013): wire format, FEC, packetiser, transports, codecs.
# Needs (remotewm-stream image, docker/stream.Dockerfile): libsodium, lz4, zstd, libva, ngtcp2 + ngtcp2_crypto_ossl,
# OpenSSL 3.5, and an LGPL-only FFmpeg (tools/stream-host/build-ffmpeg-lgpl.sh) found via REMOTEWM_STREAM_FFMPEG_PREFIX.
if(WIN32)
  # remotewm-host for Windows (mingw, docker/mingw.Dockerfile): the bespoke AEAD UDP transport, the lossless tile codecs and
  # the sender loop. Controller SDK builds can also decode video with the shared LGPL FFmpeg libraries.
  find_path(REMOTEWM_STREAM_SODIUM_INCLUDE sodium.h)
  find_library(REMOTEWM_STREAM_SODIUM_LIB NAMES libsodium.a sodium)
  find_path(REMOTEWM_STREAM_ZSTD_INCLUDE zstd.h)
  find_library(REMOTEWM_STREAM_ZSTD_LIB NAMES libzstd.a zstd)
  find_path(REMOTEWM_STREAM_LZ4_INCLUDE lz4.h)
  find_library(REMOTEWM_STREAM_LZ4_LIB NAMES liblz4.a lz4)
  if(NOT REMOTEWM_STREAM_SODIUM_LIB OR NOT REMOTEWM_STREAM_ZSTD_LIB OR NOT REMOTEWM_STREAM_LZ4_LIB)
    message(STATUS "remotewm stream (Windows): libsodium/zstd/lz4 not found (rebuild the remotewm-mingw image); remotewm::stream not built")
    return()
  endif()
  find_package(Threads REQUIRED)
  set(windows_codec src/codec_factory_tiles.cpp)
  if(REMOTEWM_WIN_SDK AND EXISTS "${REMOTEWM_WIN_SDK}/prefix/lib/libavcodec.dll.a")
    set(windows_codec src/ffmpeg_codec.cpp)
  endif()
  remotewm_add_library(stream
    SOURCES src/wire.cpp src/fec.cpp src/packetizer.cpp src/udp_transport.cpp src/parallel.cpp src/color.cpp
            src/tile_codec.cpp ${windows_codec} src/session.cpp src/sender.cpp src/transport_factory.cpp
            src/keyfile.cpp
    DEPS remotewm::base Threads::Threads)
  if(windows_codec STREQUAL "src/ffmpeg_codec.cpp")
    target_include_directories(remotewm_stream SYSTEM PRIVATE "${REMOTEWM_WIN_SDK}/prefix/include")
    target_link_libraries(remotewm_stream PRIVATE "${REMOTEWM_WIN_SDK}/prefix/lib/libavcodec.dll.a"
                                                  "${REMOTEWM_WIN_SDK}/prefix/lib/libavutil.dll.a")
  endif()
  target_compile_definitions(remotewm_stream PRIVATE REMOTEWM_STREAM_NO_QUIC=1)
  target_include_directories(remotewm_stream PRIVATE ${REMOTEWM_STREAM_SODIUM_INCLUDE} ${REMOTEWM_STREAM_ZSTD_INCLUDE} ${REMOTEWM_STREAM_LZ4_INCLUDE})
  target_compile_definitions(remotewm_stream PRIVATE SODIUM_STATIC=1 NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(remotewm_stream PRIVATE ${REMOTEWM_STREAM_SODIUM_LIB} ${REMOTEWM_STREAM_ZSTD_LIB} ${REMOTEWM_STREAM_LZ4_LIB} ws2_32 mswsock)
  return()
endif()

find_package(PkgConfig QUIET)
set(REMOTEWM_STREAM_FFMPEG_PREFIX "/mnt/data/RemoteWM/stream/ffmpeg-lgpl" CACHE PATH "LGPL-only FFmpeg install prefix")
if(PkgConfig_FOUND)
  pkg_check_modules(REMOTEWM_STREAM_SODIUM QUIET IMPORTED_TARGET libsodium)
  pkg_check_modules(REMOTEWM_STREAM_LZ4 QUIET IMPORTED_TARGET liblz4)
  pkg_check_modules(REMOTEWM_STREAM_ZSTD QUIET IMPORTED_TARGET libzstd)
  pkg_check_modules(REMOTEWM_STREAM_NGTCP2 QUIET IMPORTED_TARGET libngtcp2 libngtcp2_crypto_ossl)
  set(_saved_pc "$ENV{PKG_CONFIG_PATH}")
  set(ENV{PKG_CONFIG_PATH} "${REMOTEWM_STREAM_FFMPEG_PREFIX}/lib/pkgconfig")
  pkg_check_modules(REMOTEWM_STREAM_FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil)
  set(ENV{PKG_CONFIG_PATH} "${_saved_pc}")
endif()
if(NOT REMOTEWM_STREAM_SODIUM_FOUND OR NOT REMOTEWM_STREAM_LZ4_FOUND OR NOT REMOTEWM_STREAM_ZSTD_FOUND OR NOT REMOTEWM_STREAM_FFMPEG_FOUND
   OR NOT REMOTEWM_STREAM_NGTCP2_FOUND)
  message(STATUS "remotewm stream: libsodium/lz4/zstd/ngtcp2/LGPL FFmpeg not all found (use the remotewm-stream image and "
                 "tools/stream-host/build-ffmpeg-lgpl.sh); remotewm::stream not built")
  return()
endif()
# A GPL FFmpeg is refused at run time (ffmpeg_codec.cpp checks avcodec_license()).
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

remotewm_add_library(stream
  SOURCES src/wire.cpp src/fec.cpp src/packetizer.cpp src/udp_transport.cpp src/quic_transport.cpp src/parallel.cpp
          src/color.cpp src/tile_codec.cpp src/ffmpeg_codec.cpp src/session.cpp src/keyfile.cpp src/transport_factory.cpp
          src/sender.cpp
  DEPS remotewm::base Threads::Threads
  PRIVATE_DEPS PkgConfig::REMOTEWM_STREAM_SODIUM PkgConfig::REMOTEWM_STREAM_LZ4 PkgConfig::REMOTEWM_STREAM_ZSTD PkgConfig::REMOTEWM_STREAM_FFMPEG
               PkgConfig::REMOTEWM_STREAM_NGTCP2 OpenSSL::SSL OpenSSL::Crypto)
# FFmpeg lives outside the system prefix: record its lib dir in every consumer's RUNPATH.
set_property(TARGET remotewm_stream APPEND PROPERTY INTERFACE_LINK_OPTIONS "-Wl,-rpath,${REMOTEWM_STREAM_FFMPEG_PREFIX}/lib")

remotewm_add_test(remotewm_stream_tests SOURCES tests/wire_test.cpp tests/fec_test.cpp tests/transport_test.cpp tests/codec_test.cpp
             tests/session_test.cpp tests/sender_test.cpp DEPS remotewm::stream)

# Packet-parser fuzzing: deterministic smoke test always; libFuzzer target with -DREMOTEWM_BUILD_FUZZERS=ON and Clang.
remotewm_add_test(remotewm_stream_fuzz_smoke_tests SOURCES fuzz/fuzz_smoke_test.cpp fuzz/stream_fuzz_entry.cpp DEPS remotewm::stream)
if(REMOTEWM_BUILD_FUZZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_executable(remotewm_stream_fuzzer fuzz/stream_fuzzer.cpp fuzz/stream_fuzz_entry.cpp)
  target_compile_options(remotewm_stream_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined -g -O1)
  target_link_options(remotewm_stream_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_libraries(remotewm_stream_fuzzer PRIVATE remotewm::stream)
endif()
