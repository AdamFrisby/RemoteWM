# rws::stream - native low-latency stream (ADR 0013): wire format, FEC, packetiser, transports, codecs.
# Needs (rws-stream image, docker/stream.Dockerfile): libsodium, lz4, zstd, libva, ngtcp2 + ngtcp2_crypto_ossl,
# OpenSSL 3.5, and an LGPL-only FFmpeg (tools/stream-host/build-ffmpeg-lgpl.sh) found via RWS_STREAM_FFMPEG_PREFIX.
if(WIN32)
  # rws-host for Windows (mingw, docker/mingw.Dockerfile): the bespoke AEAD UDP transport, the lossless tile codecs and
  # the sender loop only. Static libsodium / zstd / lz4 from /opt/mingw; no FFmpeg, no QUIC, no key files.
  find_path(RWS_STREAM_SODIUM_INCLUDE sodium.h)
  find_library(RWS_STREAM_SODIUM_LIB NAMES libsodium.a sodium)
  find_path(RWS_STREAM_ZSTD_INCLUDE zstd.h)
  find_library(RWS_STREAM_ZSTD_LIB NAMES libzstd.a zstd)
  find_path(RWS_STREAM_LZ4_INCLUDE lz4.h)
  find_library(RWS_STREAM_LZ4_LIB NAMES liblz4.a lz4)
  if(NOT RWS_STREAM_SODIUM_LIB OR NOT RWS_STREAM_ZSTD_LIB OR NOT RWS_STREAM_LZ4_LIB)
    message(STATUS "rws stream (Windows): libsodium/zstd/lz4 not found (rebuild the rws-mingw image); rws::stream not built")
    return()
  endif()
  find_package(Threads REQUIRED)
  rws_add_library(stream
    SOURCES src/wire.cpp src/fec.cpp src/packetizer.cpp src/udp_transport.cpp src/parallel.cpp src/color.cpp
            src/tile_codec.cpp src/codec_factory_tiles.cpp src/session.cpp src/sender.cpp
    DEPS rws::base Threads::Threads)
  target_include_directories(rws_stream PRIVATE ${RWS_STREAM_SODIUM_INCLUDE} ${RWS_STREAM_ZSTD_INCLUDE} ${RWS_STREAM_LZ4_INCLUDE})
  target_compile_definitions(rws_stream PRIVATE SODIUM_STATIC=1 NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(rws_stream PRIVATE ${RWS_STREAM_SODIUM_LIB} ${RWS_STREAM_ZSTD_LIB} ${RWS_STREAM_LZ4_LIB} ws2_32 mswsock)
  return()
endif()

find_package(PkgConfig QUIET)
set(RWS_STREAM_FFMPEG_PREFIX "/mnt/data/RemoteWM/stream/ffmpeg-lgpl" CACHE PATH "LGPL-only FFmpeg install prefix")
if(PkgConfig_FOUND)
  pkg_check_modules(RWS_STREAM_SODIUM QUIET IMPORTED_TARGET libsodium)
  pkg_check_modules(RWS_STREAM_LZ4 QUIET IMPORTED_TARGET liblz4)
  pkg_check_modules(RWS_STREAM_ZSTD QUIET IMPORTED_TARGET libzstd)
  pkg_check_modules(RWS_STREAM_NGTCP2 QUIET IMPORTED_TARGET libngtcp2 libngtcp2_crypto_ossl)
  set(_saved_pc "$ENV{PKG_CONFIG_PATH}")
  set(ENV{PKG_CONFIG_PATH} "${RWS_STREAM_FFMPEG_PREFIX}/lib/pkgconfig")
  pkg_check_modules(RWS_STREAM_FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil)
  set(ENV{PKG_CONFIG_PATH} "${_saved_pc}")
endif()
if(NOT RWS_STREAM_SODIUM_FOUND OR NOT RWS_STREAM_LZ4_FOUND OR NOT RWS_STREAM_ZSTD_FOUND OR NOT RWS_STREAM_FFMPEG_FOUND
   OR NOT RWS_STREAM_NGTCP2_FOUND)
  message(STATUS "rws stream: libsodium/lz4/zstd/ngtcp2/LGPL FFmpeg not all found (use the rws-stream image and "
                 "tools/stream-host/build-ffmpeg-lgpl.sh); rws::stream not built")
  return()
endif()
# A GPL FFmpeg is refused at run time (ffmpeg_codec.cpp checks avcodec_license()).
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

rws_add_library(stream
  SOURCES src/wire.cpp src/fec.cpp src/packetizer.cpp src/udp_transport.cpp src/quic_transport.cpp src/parallel.cpp
          src/color.cpp src/tile_codec.cpp src/ffmpeg_codec.cpp src/session.cpp src/keyfile.cpp src/transport_factory.cpp
          src/sender.cpp
  DEPS rws::base Threads::Threads
  PRIVATE_DEPS PkgConfig::RWS_STREAM_SODIUM PkgConfig::RWS_STREAM_LZ4 PkgConfig::RWS_STREAM_ZSTD PkgConfig::RWS_STREAM_FFMPEG
               PkgConfig::RWS_STREAM_NGTCP2 OpenSSL::SSL OpenSSL::Crypto)
# FFmpeg lives outside the system prefix: record its lib dir in every consumer's RUNPATH.
set_property(TARGET rws_stream APPEND PROPERTY INTERFACE_LINK_OPTIONS "-Wl,-rpath,${RWS_STREAM_FFMPEG_PREFIX}/lib")

rws_add_test(rws_stream_tests SOURCES tests/wire_test.cpp tests/fec_test.cpp tests/transport_test.cpp tests/codec_test.cpp
             tests/session_test.cpp tests/sender_test.cpp DEPS rws::stream)

# Packet-parser fuzzing: deterministic smoke test always; libFuzzer target with -DRWS_BUILD_FUZZERS=ON and Clang.
rws_add_test(rws_stream_fuzz_smoke_tests SOURCES fuzz/fuzz_smoke_test.cpp fuzz/stream_fuzz_entry.cpp DEPS rws::stream)
if(RWS_BUILD_FUZZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_executable(rws_stream_fuzzer fuzz/stream_fuzzer.cpp fuzz/stream_fuzz_entry.cpp)
  target_compile_options(rws_stream_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined -g -O1)
  target_link_options(rws_stream_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_libraries(rws_stream_fuzzer PRIVATE rws::stream)
endif()
