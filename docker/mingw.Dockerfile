# RemoteWM Windows cross-toolchain image (ADR 0011, remotewm-host for Windows).
# Ubuntu 26.04 like docker/dev.Dockerfile, plus mingw-w64 GCC (POSIX thread model: std::thread / std::mutex),
# and the third-party libraries remotewm-host links, cross-built STATICALLY for x86_64-w64-mingw32 and cached in
# this image under /opt/mingw:
#   - zlib      (Ubuntu's libz-mingw-w64-dev, static archive)
#   - OpenSSL   (companion TLS 1.3 / Ed25519 / HMAC)
#   - protobuf  (companion wire + state files; full runtime because the state files use the JSON mapping).
#     The version matches the Ubuntu protobuf-compiler (3.21.12) so the host `protoc` generates code for it.
# Build:  docker build -t remotewm-mingw -f docker/mingw.Dockerfile docker
# Use:    scripts/winhost.sh build      (configures hosts/remotewm-host with hosts/remotewm-host/cmake/mingw-w64.cmake)
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build pkg-config ccache git ca-certificates curl perl python3 file \
      g++-mingw-w64-x86-64-posix gcc-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64 mingw-w64-x86-64-dev \
      libz-mingw-w64-dev protobuf-compiler libprotobuf-dev \
    && rm -rf /var/lib/apt/lists/*

ARG OPENSSL_VERSION=3.5.4
ARG PROTOBUF_VERSION=21.12
ENV MINGW_PREFIX=/opt/mingw
WORKDIR /build

# OpenSSL: static libcrypto/libssl, no engines/modules loaded from disk, no tests/docs.
RUN curl -fsSL -o openssl.tgz https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz \
    && tar xzf openssl.tgz && cd openssl-${OPENSSL_VERSION} \
    && ./Configure mingw64 no-shared no-module no-engine no-tests no-docs no-apps no-legacy \
         --cross-compile-prefix=x86_64-w64-mingw32- --prefix=${MINGW_PREFIX} --libdir=lib --openssldir=${MINGW_PREFIX}/ssl \
         CC=gcc-posix CXX=g++-posix \
    && make -j"$(nproc)" build_libs && make install_dev \
    && cd .. && rm -rf openssl-${OPENSSL_VERSION} openssl.tgz

# protobuf 3.21.12 runtime (libprotobuf, static) for mingw. protoc comes from Ubuntu (same version).
COPY mingw-w64.cmake /opt/mingw-w64.cmake
RUN curl -fsSL -o pb.tgz https://github.com/protocolbuffers/protobuf/releases/download/v${PROTOBUF_VERSION}/protobuf-cpp-3.${PROTOBUF_VERSION}.tar.gz \
    && tar xzf pb.tgz && cd protobuf-3.${PROTOBUF_VERSION} \
    && cmake -S . -B b -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/mingw-w64.cmake -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=${MINGW_PREFIX} -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=OFF \
         -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_WITH_ZLIB=OFF -Dprotobuf_MSVC_STATIC_RUNTIME=OFF \
         -DCMAKE_CXX_FLAGS="-include cstdint -include limits" \
    && cmake --build b -j"$(nproc)" && cmake --install b \
    && cd .. && rm -rf protobuf-3.${PROTOBUF_VERSION} pb.tgz

# The cross runtime ships no protoc: point its CMake package at the host protoc (same version) so that
# protobuf_generate() works unchanged when cross-compiling.
RUN cfg=$(ls ${MINGW_PREFIX}/lib/cmake/protobuf/protobuf-config.cmake) && printf '%s\n' \
      'if(NOT TARGET protobuf::protoc)' \
      '  add_executable(protobuf::protoc IMPORTED)' \
      '  set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION /usr/bin/protoc)' \
      'endif()' >> "$cfg" && tail -5 "$cfg"

# Native stream (ADR 0013, libs/stream in remotewm-host): libsodium (ISC; bespoke AEAD UDP transport), zstd (BSD-3-Clause
# licence option) and LZ4 (BSD-2-Clause library) for the lossless tile codec. Static, cross-built like the above.
# Kept as the LAST layer so the cached toolchain / OpenSSL / protobuf layers stay valid.
ARG SODIUM_VERSION=1.0.20
ARG ZSTD_VERSION=1.5.7
ARG LZ4_VERSION=1.10.0
RUN curl -fsSL -o sodium.tgz https://github.com/jedisct1/libsodium/releases/download/${SODIUM_VERSION}-RELEASE/libsodium-${SODIUM_VERSION}.tar.gz \
    && tar xzf sodium.tgz && cd libsodium-${SODIUM_VERSION} \
    && ./configure --host=x86_64-w64-mingw32 --prefix=${MINGW_PREFIX} --disable-shared --enable-static --disable-dependency-tracking \
         CC=x86_64-w64-mingw32-gcc-posix \
    && make -j"$(nproc)" && make install \
    && cd .. && rm -rf libsodium-${SODIUM_VERSION} sodium.tgz \
    && curl -fsSL -o zstd.tgz https://github.com/facebook/zstd/releases/download/v${ZSTD_VERSION}/zstd-${ZSTD_VERSION}.tar.gz \
    && tar xzf zstd.tgz && cd zstd-${ZSTD_VERSION} \
    && cmake -S build/cmake -B b -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/mingw-w64.cmake -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=${MINGW_PREFIX} -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_PROGRAMS=OFF \
         -DZSTD_BUILD_TESTS=OFF -DZSTD_LEGACY_SUPPORT=OFF -DZSTD_MULTITHREAD_SUPPORT=OFF \
    && cmake --build b -j"$(nproc)" && cmake --install b \
    && cd .. && rm -rf zstd-${ZSTD_VERSION} zstd.tgz \
    && curl -fsSL -o lz4.tgz https://github.com/lz4/lz4/releases/download/v${LZ4_VERSION}/lz4-${LZ4_VERSION}.tar.gz \
    && tar xzf lz4.tgz && cd lz4-${LZ4_VERSION} \
    && cmake -S build/cmake -B b -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/mingw-w64.cmake -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=${MINGW_PREFIX} -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DLZ4_BUILD_CLI=OFF \
    && cmake --build b -j"$(nproc)" && cmake --install b \
    && cd .. && rm -rf lz4-${LZ4_VERSION} lz4.tgz \
    && ls ${MINGW_PREFIX}/lib/libsodium.a ${MINGW_PREFIX}/lib/libzstd.a ${MINGW_PREFIX}/lib/liblz4.a

ENV CCACHE_DIR=/ccache
WORKDIR /src
