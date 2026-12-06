# RWS Windows cross-toolchain image (ADR 0011, rws-host for Windows).
# Ubuntu 26.04 like docker/dev.Dockerfile, plus mingw-w64 GCC (POSIX thread model: std::thread / std::mutex),
# and the third-party libraries rws-host links, cross-built STATICALLY for x86_64-w64-mingw32 and cached in
# this image under /opt/mingw:
#   - zlib      (Ubuntu's libz-mingw-w64-dev, static archive)
#   - OpenSSL   (companion TLS 1.3 / Ed25519 / HMAC)
#   - protobuf  (companion wire + state files; full runtime because the state files use the JSON mapping).
#     The version matches the Ubuntu protobuf-compiler (3.21.12) so the host `protoc` generates code for it.
# Build:  docker build -t rws-mingw -f docker/mingw.Dockerfile docker
# Use:    scripts/winhost.sh build      (configures hosts/rws-host with hosts/rws-host/cmake/mingw-w64.cmake)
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

ENV CCACHE_DIR=/ccache
WORKDIR /src
