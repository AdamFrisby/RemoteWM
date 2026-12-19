#!/usr/bin/env bash
# Windows controller (ADR 0016): SDK, cross build, tests under Wine, deploy tree, VM install.
#
#   scripts/winsdk.sh image                 build the remotewm-win tools image (docker/win.Dockerfile; needs remotewm-dev)
#   scripts/winsdk.sh sdk                   = toolchain qt deps (idempotent; each step skips what is already there)
#   scripts/winsdk.sh toolchain             llvm-mingw (sha256-pinned) into $SDK/llvm-mingw
#   scripts/winsdk.sh qt                    Qt 6.10.2 win64_llvm_mingw + linux_gcc_64 host tools (aqtinstall) into $SDK/qt
#   scripts/winsdk.sh deps [NAME...]        cross-build third-party libraries into $SDK/prefix (all, or the named ones)
#   scripts/winsdk.sh configure [ARGS...]   configure the RemoteWM tree in $BUILD (extra cmake ARGS appended)
#   scripts/winsdk.sh build [ARGS...]       cmake --build (e.g. --target remotewm-core, -- -k 0)
#   scripts/winsdk.sh test [CTEST ARGS...]  run the unit tests under Wine
#   scripts/winsdk.sh deploy                $BUILD/deploy/RemoteWM: executables + Qt / toolchain DLLs + QML + plugins
#   scripts/winsdk.sh zip                   $BUILD/dist/RemoteWM-win64.zip (+ SHA256SUMS) of the deploy tree
#   scripts/winsdk.sh testbundle            $BUILD/testbundle: unit test binaries + runtime + run-tests.ps1 (native run)
#   scripts/winsdk.sh installer             $BUILD/dist/remotewm-setup.exe: per-user installer (stub + zip of the deploy
#                                           tree + footer), needs `zip` first
#   scripts/winsdk.sh sh CMD...             run CMD in the tools container with the SDK environment
#
# Environment: REMOTEWM_WIN_SDK (default /mnt/data/RemoteWM/win-sdk/v1), REMOTEWM_WIN_BUILD (default
# /mnt/data/RemoteWM/build/win), REMOTEWM_WIN_IMAGE (remotewm-win), JOBS (8). Never under /tmp (RAM).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK="${REMOTEWM_WIN_SDK:-/mnt/data/RemoteWM/win-sdk/v1}"
BUILD="${REMOTEWM_WIN_BUILD:-/mnt/data/RemoteWM/build/win}"
IMAGE="${REMOTEWM_WIN_IMAGE:-remotewm-win}"
JOBS="${JOBS:-8}"

LLVM_MINGW=20261104
LLVM_MINGW_SHA256=919380403de87dca3c581c2053230cd298af5e891286628ba0613b7fed370926
QT_VERSION=6.10.2
AQT_VERSION=3.3.0

# name|version|url|sha256 — the archive name is the URL's basename unless a 5th field names it.
SOURCES=(
  "zlib|1.3.1|https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz|9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
  "protobuf|3.21.12|https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-cpp-3.21.12.tar.gz|4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
  "sqlite|3.50.4|https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip|1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032"
  "sodium|1.0.20|https://github.com/jedisct1/libsodium/releases/download/1.0.20-RELEASE/libsodium-1.0.20.tar.gz|ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19"
  "openssl|3.5.4|https://github.com/openssl/openssl/releases/download/openssl-3.5.4/openssl-3.5.4.tar.gz|967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99"
  "zstd|1.5.7|https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz|eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3"
  "lz4|1.10.0|https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz|537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b"
  "jpeg|3.1.2|https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.1.2/libjpeg-turbo-3.1.2.tar.gz|8f0012234b464ce50890c490f18194f913a7b1f4e6a03d6644179fa0f867d0cf"
  "png|1.6.50|https://download.sourceforge.net/libpng/libpng-1.6.50.tar.xz|4df396518620a7aa3651443e87d1b2862e4e88cad135a8b93423e01706232307"
  "ngtcp2|1.16.0|https://github.com/ngtcp2/ngtcp2/releases/download/v1.16.0/ngtcp2-1.16.0.tar.xz|367cbcecaca539f76453c49454d8e7b38ecb162acf89cd571535ac4acf82a2b4"
  "json|3.12.0|https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz|42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa"
  "gtest|1.17.0|https://github.com/google/googletest/releases/download/v1.17.0/googletest-1.17.0.tar.gz|65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c"
  "openh264|2.6.0|https://github.com/cisco/openh264/archive/refs/tags/v2.6.0.tar.gz|558544ad358283a7ab2930d69a9ceddf913f4a51ee9bf1bfb9e377322af81a69|openh264-2.6.0.tar.gz"
  "freerdp|3.33.1|https://github.com/FreeRDP/FreeRDP/archive/refs/tags/3.33.1.tar.gz|6b6da1e7217f924b033da6896e70eb4c4a447c3900d03c0d10179062f0a7d495|FreeRDP-3.33.1.tar.gz"
  "ffmpeg|8.0.1|https://ffmpeg.org/releases/ffmpeg-8.0.1.tar.xz|05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41"
)
DEP_ORDER=(zlib protobuf sqlite sodium openssl zstd lz4 jpeg png ngtcp2 json gtest openh264 freerdp ffmpeg)

in_image() {  # in_image CMD... : run in the tools container, repo + SDK + build dir mounted at their real paths
  mkdir -p "$SDK" "$BUILD" "$ROOT/.cache/ccache-win"
  local tty=(); [ -t 0 ] && tty=(-t)
  # The container runs as the caller's uid; Wine wants a passwd entry for it (CI runners use uid 1001).
  local nss="$BUILD/.nss"
  if [ ! -f "$nss/passwd" ]; then
    mkdir -p "$nss"
    docker run --rm --entrypoint cat "$IMAGE" /etc/passwd > "$nss/passwd"
    docker run --rm --entrypoint cat "$IMAGE" /etc/group > "$nss/group"
    awk -F: -v u="$(id -u)" '$3 == u { f = 1 } END { exit !f }' "$nss/passwd" ||
      echo "remotewm:x:$(id -u):$(id -g):remotewm:$BUILD/.home:/bin/bash" >> "$nss/passwd"
    awk -F: -v g="$(id -g)" '$3 == g { f = 1 } END { exit !f }' "$nss/group" || echo "remotewm:x:$(id -g):" >> "$nss/group"
  fi
  docker run --rm "${tty[@]}" -u "$(id -u):$(id -g)" -e HOME="$BUILD/.home" -e CCACHE_DIR="$ROOT/.cache/ccache-win" \
    -v "$nss/passwd:/etc/passwd:ro" -v "$nss/group:/etc/group:ro" \
    -e REMOTEWM_WIN_SDK="$SDK" -e WINEPREFIX="$BUILD/.wine" -e WINEDEBUG=-all -e JOBS="$JOBS" \
    -e WINEPATH="$(winepath_value)" -v "$ROOT:$ROOT" -v "$SDK:$SDK" -v "$BUILD:$BUILD" -w "$ROOT" "$IMAGE" "$@"
}
winepath_value() {  # DLL search path for tests under Wine. The toolchain runtime FIRST: its libc++.dll is newer than
                    # the one Qt ships and serves both. Then Qt and the SDK prefix (FreeRDP, FFmpeg).
  printf '%s;%s;%s' "Z:${SDK}/llvm-mingw/x86_64-w64-mingw32/bin" "Z:${SDK}/qt/windows/bin" "Z:${SDK}/prefix/bin" | tr '/' '\\'
}

source_field() {  # source_field NAME FIELD(1..5)
  local e; for e in "${SOURCES[@]}"; do
    IFS='|' read -r n v u s f <<<"$e"
    [ "$n" = "$1" ] || continue
    case "$2" in 2) echo "$v" ;; 3) echo "$u" ;; 4) echo "$s" ;; 5) echo "${f:-$(basename "$u")}" ;; esac
    return 0
  done
  echo "unknown source $1" >&2; return 1
}
fetch() {  # fetch NAME -> path of the verified archive
  local url sum file; url=$(source_field "$1" 3); sum=$(source_field "$1" 4); file="$SDK/src/$(source_field "$1" 5)"
  mkdir -p "$SDK/src"
  [ -f "$file" ] || { curl -fsSL --retry 3 -L -o "$file.part" "$url" && mv "$file.part" "$file"; }
  echo "$sum  $file" | sha256sum -c - >/dev/null || { echo "sha256 mismatch: $file" >&2; exit 1; }
  echo "$file"
}

cmd_toolchain() {
  [ -x "$SDK/llvm-mingw/bin/x86_64-w64-mingw32-clang++" ] && { echo "toolchain: present"; return; }
  mkdir -p "$SDK/src"
  local f="$SDK/src/llvm-mingw-${LLVM_MINGW}-ucrt-ubuntu-22.04-x86_64.tar.xz"
  [ -f "$f" ] || curl -fsSL --retry 3 -L -o "$f" \
    "https://github.com/mstorsjo/llvm-mingw/releases/download/${LLVM_MINGW}/llvm-mingw-${LLVM_MINGW}-ucrt-ubuntu-22.04-x86_64.tar.xz"
  echo "$LLVM_MINGW_SHA256  $f" | sha256sum -c - >/dev/null || { echo "sha256 mismatch: $f" >&2; exit 1; }
  rm -rf "$SDK/llvm-mingw" "$SDK/llvm-mingw-${LLVM_MINGW}-ucrt-ubuntu-22.04-x86_64"
  tar -C "$SDK" -xf "$f" && mv "$SDK/llvm-mingw-${LLVM_MINGW}-ucrt-ubuntu-22.04-x86_64" "$SDK/llvm-mingw"
  "$SDK/llvm-mingw/bin/x86_64-w64-mingw32-clang++" --version | head -1
}

cmd_qt() {
  if [ -f "$SDK/qt/windows/lib/cmake/Qt6/Qt6Config.cmake" ] && [ -x "$SDK/qt/host/libexec/moc" ]; then echo "qt: present"; return; fi
  [ -x "$SDK/aqt/bin/aqt" ] || { python3 -m venv "$SDK/aqt" && "$SDK/aqt/bin/pip" -q install "aqtinstall==${AQT_VERSION}"; }
  local mods=(qtshadertools qt5compat qtimageformats)
  (cd "$SDK" &&  # aqt writes aqtinstall.log into the working directory
    "$SDK/aqt/bin/aqt" install-qt windows desktop "$QT_VERSION" win64_llvm_mingw -O "$SDK/qt/aqt" -m "${mods[@]}" &&
    "$SDK/aqt/bin/aqt" install-qt linux desktop "$QT_VERSION" linux_gcc_64 -O "$SDK/qt/aqt" -m qtshadertools)
  ln -sfn "aqt/$QT_VERSION/llvm-mingw_64" "$SDK/qt/windows"
  ln -sfn "aqt/$QT_VERSION/gcc_64" "$SDK/qt/host"
}

# ---- third-party libraries (run inside the tools image) ----
dep_build() {  # dep_build NAME: unpack into $SDK/build/NAME and build+install into $SDK/prefix
  local name="$1" archive ver; archive=$(fetch "$name"); ver=$(source_field "$name" 2)
  local stamp="$SDK/prefix/.stamp-$name-$ver"
  [ -f "$stamp" ] && { echo "$name $ver: present"; return; }
  rm -rf "$SDK/build/$name"; mkdir -p "$SDK/build/$name" "$SDK/prefix"
  case "$archive" in *.zip) unzip -q "$archive" -d "$SDK/build/$name" ;; *) tar -C "$SDK/build/$name" -xf "$archive" ;; esac
  local srcdir; srcdir=$(find "$SDK/build/$name" -mindepth 1 -maxdepth 1 -type d | head -1)
  echo "== $name $ver"
  in_image bash -c "set -euo pipefail; $(declare -f dep_recipe); dep_recipe '$name' '$srcdir' '$ver' '$ROOT'" \
    > "$SDK/build/$name.log" 2>&1 || { tail -40 "$SDK/build/$name.log"; echo "$name failed (log $SDK/build/$name.log)" >&2; exit 1; }
  touch "$stamp"
}

dep_recipe() {  # executed inside the image
  local name="$1" src="$2" ver="$3" root="$4"
  local P="$REMOTEWM_WIN_SDK/prefix" T="$REMOTEWM_WIN_SDK/llvm-mingw/bin" H=x86_64-w64-mingw32
  export PATH="$T:$PATH"
  local TC="$root/docker/llvm-mingw.cmake"
  cm() {  # cm SRC BUILD ARGS...
    local s="$1" b="$2"; shift 2
    cmake -S "$s" -B "$b" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TC" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$P" \
      -DCMAKE_PREFIX_PATH="$P" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_CROSSCOMPILING_EMULATOR= "$@"
    cmake --build "$b" -j"$JOBS"
    cmake --install "$b"
  }
  cd "$src"
  case "$name" in
    zlib)
      cm . b -DZLIB_BUILD_EXAMPLES=OFF -DBUILD_SHARED_LIBS=OFF
      rm -f "$P/lib/libzlib.dll.a" "$P/bin/libzlib.dll"; cp -f "$P/lib/libzlibstatic.a" "$P/lib/libz.a" ;;
    protobuf)
      cm . b -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=OFF -Dprotobuf_BUILD_SHARED_LIBS=OFF \
        -Dprotobuf_WITH_ZLIB=OFF -DCMAKE_CXX_FLAGS="-include cstdint -include limits -Wno-deprecated-declarations"
      # Cross runtime without protoc: point the package at the build host's protoc (same 3.21.12).
      printf '%s\n' 'if(NOT TARGET protobuf::protoc)' '  add_executable(protobuf::protoc IMPORTED)' \
        '  set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION /usr/bin/protoc)' 'endif()' \
        >> "$P/lib/cmake/protobuf/protobuf-config.cmake" ;;
    sqlite)
      $H-clang -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 \
        -DSQLITE_DQS=0 -c sqlite3.c -o sqlite3.o
      $H-ar rcs "$P/lib/libsqlite3.a" sqlite3.o; cp sqlite3.h sqlite3ext.h "$P/include/"
      mkdir -p "$P/lib/pkgconfig"
      printf 'prefix=%s\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\nName: sqlite3\nDescription: SQLite\nVersion: %s\nLibs: -L${libdir} -lsqlite3\nCflags: -I${includedir}\n' \
        "$P" "$ver" > "$P/lib/pkgconfig/sqlite3.pc" ;;
    sodium)
      ./configure --host=$H --prefix="$P" --disable-shared --enable-static --disable-dependency-tracking CC=$H-clang
      make -j"$JOBS" && make install ;;
    openssl)
      ./Configure mingw64 no-shared no-module no-engine no-tests no-docs no-apps no-legacy --cross-compile-prefix=$H- \
        --prefix="$P" --libdir=lib --openssldir="$P/ssl" CC=clang CXX=clang++
      make -j"$JOBS" build_libs && make install_dev ;;
    zstd)
      cm build/cmake b -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF \
        -DZSTD_LEGACY_SUPPORT=OFF -DZSTD_MULTITHREAD_SUPPORT=OFF ;;
    lz4)
      cm build/cmake b -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DLZ4_BUILD_CLI=OFF ;;
    jpeg)
      cm . b -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_TURBOJPEG=ON -DWITH_JAVA=OFF -DWITH_TOOLS=OFF -DWITH_TESTS=OFF ;;
    png)
      cm . b -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF -DZLIB_ROOT="$P" -DZLIB_USE_STATIC_LIBS=ON ;;
    ngtcp2)
      cm . b -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON -DENABLE_OPENSSL=ON -DENABLE_GNUTLS=OFF -DENABLE_BORINGSSL=OFF \
        -DENABLE_PICOTLS=OFF -DENABLE_WOLFSSL=OFF -DBUILD_TESTING=OFF -DENABLE_LIB_ONLY=ON -DOPENSSL_ROOT_DIR="$P" \
        -DOPENSSL_USE_STATIC_LIBS=ON ;;
    json)
      cm . b -DJSON_BuildTests=OFF -DJSON_Install=ON ;;
    gtest)
      cm . b -DBUILD_SHARED_LIBS=OFF -Dgtest_disable_pthreads=OFF ;;
    openh264)
      # Headers only: FreeRDP compiles against them and loads Cisco's binary (openh264.dll) at run time.
      mkdir -p "$P/include/wels"; cp codec/api/wels/*.h "$P/include/wels/" ;;
    freerdp)
      for p in "$root"/third_party/patches/freerdp-"$ver"/*.patch; do [ -f "$p" ] && patch -p1 --quiet <"$p"; done
      # FindOpenH264 wants a library even with runtime loading: an empty archive (nothing of OpenH264 is linked).
      mkdir -p stub && $H-ar rcs stub/libopenh264.a
      cm . b -DBUILD_SHARED_LIBS=ON -DWITH_CLIENT=ON -DWITH_CLIENT_COMMON=ON -DWITH_CLIENT_SDL=OFF -DWITH_CLIENT_WINDOWS=OFF \
        -DWITH_SERVER=OFF -DWITH_SHADOW=OFF -DWITH_PROXY=OFF -DWITH_SAMPLE=OFF -DWITH_PLATFORM_SERVER=OFF \
        -DWITH_X11=OFF -DWITH_WAYLAND=OFF -DWITH_FFMPEG=OFF -DWITH_SWSCALE=OFF -DWITH_DSP_FFMPEG=OFF -DWITH_VIDEO_FFMPEG=OFF \
        -DWITH_OPENH264=ON -DWITH_OPENH264_LOADING=ON -DOPENH264_INCLUDE_DIR="$P/include" -DOPENH264_LIBRARY="$PWD/stub/libopenh264.a" \
        -DWITH_MEDIA_FOUNDATION=ON -DWITH_PKCS11=OFF -DBUILD_TESTING=OFF \
        -DCHANNEL_URBDRC=OFF -DWITH_CUPS=OFF -DWITH_PCSC=OFF -DWITH_SMARTCARD_EMULATE=OFF -DWITH_KRB5=OFF -DWITH_FUSE=OFF \
        -DWITH_AAD=OFF -DWITH_JSON_DISABLED=ON -DWITH_WINPR_TOOLS=OFF -DWITH_MANPAGES=OFF -DWITH_LIBSYSTEMD=OFF \
        -DWITH_UNICODE_BUILTIN=ON -DWITH_WEBVIEW=OFF -DWITH_SIMD=ON -DWITH_CAIRO=OFF -DWITH_FAAD2=OFF -DWITH_FAAC=OFF \
        -DWITH_SOXR=OFF -DWITH_LAME=OFF -DWITH_OPUS=OFF -DWITH_SERVER_CHANNELS=OFF -DWITH_CHANNELS=ON -DBUILTIN_CHANNELS=ON \
        -DUSE_UNWIND=OFF -DWITH_VERBOSE_WINPR_ASSERT=OFF -DWITH_KEYBOARD_LAYOUT_FROM_FILE=OFF -DWITH_TIMEZONE_FROM_FILE=OFF \
        -DOPENSSL_ROOT_DIR="$P" -DOPENSSL_USE_STATIC_LIBS=ON -DZLIB_ROOT="$P" -DZLIB_USE_STATIC_LIBS=ON \
        -DCMAKE_C_FLAGS="-D__STDC_NO_THREADS__=1 -Wno-incompatible-function-pointer-types -Wno-int-conversion" ;;
    ffmpeg)
      # LGPL-only decoders for the stream worker (ADR 0013): h264/hevc/av1 + D3D11VA, shared (DLLs, LGPL).
      ./configure --prefix="$P" --target-os=mingw32 --arch=x86_64 --cross-prefix=$H- --cc=$H-clang --cxx=$H-clang++ \
        --enable-cross-compile --disable-gpl --disable-nonfree --disable-version3 --enable-shared --disable-static \
        --disable-programs --disable-doc --disable-network --disable-everything --disable-autodetect \
        --enable-d3d11va --enable-dxva2 --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,av1_d3d11va,av1_d3d11va2 \
        --enable-decoder=h264,hevc,av1 --enable-parser=h264,hevc,av1 --disable-avdevice --disable-avformat --disable-avfilter \
        --disable-swresample --disable-swscale --disable-x86asm
      make -j"$JOBS" && make install
      cp COPYING.LGPLv2.1 "$P/FFmpeg-LGPL-2.1.txt" ;;
    *) echo "no recipe for $name" >&2; return 1 ;;
  esac
}

cmd_deps() {
  local list=("$@"); [ ${#list[@]} -gt 0 ] || list=("${DEP_ORDER[@]}")
  local n; for n in "${list[@]}"; do dep_build "$n"; done
}

cmd_configure() {
  in_image cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/docker/llvm-mingw.cmake" -DREMOTEWM_WIN_SDK="$SDK" \
    -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
    -DOPENSSL_ROOT_DIR="$SDK/prefix" -DOPENSSL_USE_STATIC_LIBS=ON -DProtobuf_USE_STATIC_LIBS=ON \
    -DZLIB_USE_STATIC_LIBS=ON -DREMOTEWM_WERROR=ON "$@"
}
cmd_build() { in_image cmake --build "$BUILD" -j"$JOBS" "$@"; }
# A fresh Wine prefix is created by the first wine process; let it finish (wineserver -w) before ctest starts parallel
# test processes, which otherwise race the prefix initialisation and fail spuriously.
cmd_test() {
  in_image bash -c 'cd "$1" && shift && { wineboot -i >/dev/null 2>&1; wineserver -w; } || true
    ctest --output-on-failure -L unit -LE win-native "$@"' _ "$BUILD" "$@"
}

cmd_deploy() {
  local out="$BUILD/deploy/RemoteWM" q="$SDK/qt/windows" t="$SDK/llvm-mingw/x86_64-w64-mingw32/bin"
  rm -rf "$out"; mkdir -p "$out"
  local exe; for exe in remotewm-core remotewm-shell remotewm remotewm-rdp-worker remotewm-vnc-worker remotewm-stream-worker; do
    [ -f "$BUILD/bin/$exe.exe" ] || { echo "missing $BUILD/bin/$exe.exe" >&2; exit 1; }
    "$SDK/llvm-mingw/bin/llvm-strip" -o "$out/$exe.exe" "$BUILD/bin/$exe.exe"
  done
  cp "$t"/libc++.dll "$t"/libunwind.dll "$t"/libwinpthread-1.dll "$out/"  # newer than Qt's copies; they serve Qt too
  cp "$SDK"/prefix/bin/libfreerdp*.dll "$SDK"/prefix/bin/libwinpr*.dll "$out/"  # FreeRDP / WinPR (Apache-2.0)
  if [ -f "$SDK/prefix/lib/libavcodec.dll.a" ]; then
    cp "$SDK"/prefix/bin/{avcodec,avutil}-*.dll "$SDK/prefix/FFmpeg-LGPL-2.1.txt" "$out/"
    printf 'FFmpeg %s (LGPL 2.1 or later), unmodified source %s\n' "$(source_field ffmpeg 2)" "$(source_field ffmpeg 3)" > "$out/FFmpeg.txt"
  fi
  local f; for f in "$q"/bin/Qt6*.dll; do
    case "$(basename "$f")" in Qt6Designer*|Qt6Help*|Qt6Test*|Qt6UiTools*|Qt6QmlLS*|Qt6LanguageServer*|Qt6QmlDom*|Qt6QmlCompiler*|Qt6QuickTest*) continue ;; esac
    cp "$f" "$out/"
  done
  cp "$q/bin/d3dcompiler_47.dll" "$q/bin/opengl32sw.dll" "$out/" 2>/dev/null || true
  local p; for p in "$q"/plugins/*; do
    case "$(basename "$p")" in designer|qmllint|qmlls|qmltooling|help|sqldrivers) continue ;; esac
    cp -r "$p" "$out/plugins/" 2>/dev/null || { mkdir -p "$out/plugins"; cp -r "$p" "$out/plugins/"; }
  done
  cp -r "$q/qml" "$out/qml"
  find "$out" \( -name '*.debug' -o -name '*.pdb' -o -name '*.a' -o -name '*.prl' \) -delete 2>/dev/null || true
  printf '[Paths]\nPlugins = plugins\nQmlImports = qml\n' > "$out/qt.conf"
  cp "$ROOT/LICENSE" "$out/LICENSE.txt"
  # Every DLL an executable or a deployed DLL imports must be in the tree or be a system DLL.
  local missing; missing=$(cd "$out" && for f in *.exe *.dll; do "$SDK/llvm-mingw/bin/llvm-objdump" -p "$f" | sed -n 's/^\s*DLL Name: //p'; done |
    sort -u | grep -viE '^(api-ms-win-|ext-ms-)' | grep -viE '^(kernel32|imagehlp|user32|gdi32|advapi32|shell32|ole32|oleaut32|ws2_32|bcrypt|crypt32|secur32|iphlpapi|psapi|wtsapi32|winmm|ntdll|ucrtbase|msvcrt|comdlg32|comctl32|dwmapi|uxtheme|imm32|version|winspool|shlwapi|setupapi|netapi32|userenv|mpr|dnsapi|d3d11|d3d12|dxgi|dcomp|opengl32|d3d9|dwrite|d2d1|mf|mfplat|mfuuid|mfreadwrite|wtsapi32|authz|ncrypt|rpcrt4|credui|winhttp|wininet|cfgmgr32|powrprof|propsys|shcore|winusb|hid|dbghelp|normaliz|wldap32|crypt32|cryptui|mscms|uiautomationcore|runtimeobject|windowscodecs|userenv|avrt|mmdevapi|dsound|ksuser|d3dcompiler_47|ninput|synchronization|wevtapi|tdh|dxva2|evr|mfplay)\.dll$|^winspool\.drv$' |
    while read -r d; do [ -f "$out/$d" ] || echo "$d"; done)
  [ -z "$missing" ] || { echo "deploy: missing DLLs: $missing" >&2; exit 1; }
  du -sh "$out"
}
cmd_installer() {
  local stub="$BUILD/bin/remotewm-setup.exe" zip="$BUILD/dist/RemoteWM-win64.zip" out="$BUILD/dist/remotewm-setup.exe"
  [ -f "$stub" ] || { echo "missing $stub (build the packaging/windows module)" >&2; exit 1; }
  [ -f "$zip" ] || cmd_zip
  local tmp="$BUILD/dist/remotewm-setup.stub"
  "$SDK/llvm-mingw/bin/llvm-strip" -o "$tmp" "$stub"
  local off; off=$(stat -c %s "$tmp")
  # Footer: "RWMSETUP" + little-endian u64 offset of the archive (setup.cpp readPayload).
  { cat "$tmp" "$zip"; printf 'RWMSETUP'; python3 -c "import struct,sys; sys.stdout.buffer.write(struct.pack('<Q', $off))"; } > "$out"
  rm -f "$tmp"
  (cd "$BUILD/dist" && sha256sum RemoteWM-win64.zip remotewm-setup.exe > SHA256SUMS && cat SHA256SUMS)
}
cmd_testbundle() {
  local out="$BUILD/testbundle" q="$SDK/qt/windows"
  [ -d "$BUILD/deploy/RemoteWM" ] || cmd_deploy
  rm -rf "$out"; mkdir -p "$out"
  cp "$BUILD"/bin/*_tests.exe "$out/"
  if [ -f "$out/remotewm_shell_tests.exe" ]; then
    cp "$BUILD/bin/remotewm_local_fixture.exe" "$out/"
  fi
  local f; for f in "$out"/*_tests.exe; do "$SDK/llvm-mingw/bin/llvm-strip" "$f"; done
  cp "$BUILD"/deploy/RemoteWM/*.dll "$BUILD/deploy/RemoteWM/qt.conf" "$out/"
  cp "$q"/bin/Qt6Test.dll "$q"/bin/Qt6QuickTest.dll "$out/" 2>/dev/null || true
  cp -r "$BUILD/deploy/RemoteWM/plugins" "$BUILD/deploy/RemoteWM/qml" "$out/"
  cp "$ROOT/tests/windows/run-tests.ps1" "$out/"
  mkdir -p "$out/panel" && cp "$ROOT"/apps/shell/tests/panel/*.qml "$out/panel/"  # QtQuickTest sources (-input)
  du -sh "$out"
}
cmd_zip() {
  mkdir -p "$BUILD/dist"; rm -f "$BUILD/dist/RemoteWM-win64.zip"
  (cd "$BUILD/deploy" && zip -qr "$BUILD/dist/RemoteWM-win64.zip" RemoteWM)
  (cd "$BUILD/dist" && sha256sum RemoteWM-win64.zip > SHA256SUMS && cat SHA256SUMS)
}

cmd="${1:-}"; shift || true
case "$cmd" in
  image) docker build -t "$IMAGE" -f "$ROOT/docker/win.Dockerfile" "$ROOT/docker" ;;
  sdk) cmd_toolchain; cmd_qt; cmd_deps ;;
  toolchain) cmd_toolchain ;;
  qt) cmd_qt ;;
  deps) cmd_deps "$@" ;;
  configure) cmd_configure "$@" ;;
  build) cmd_build "$@" ;;
  test) cmd_test "$@" ;;
  deploy) cmd_deploy ;;
  zip) cmd_zip ;;
  testbundle) cmd_testbundle ;;
  installer) cmd_installer ;;
  sh) in_image "$@" ;;
  *) sed -n '2,19p' "$0"; exit 2 ;;
esac
