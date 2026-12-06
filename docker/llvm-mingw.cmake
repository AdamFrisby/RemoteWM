# CMake toolchain: Windows x64 controller (ADR 0016) with llvm-mingw (Clang, lld, libc++, UCRT), cross-compiled on Linux.
# The SDK (toolchain, Qt, third-party prefix) comes from scripts/winsdk.sh; its root is REMOTEWM_WIN_SDK (environment or
# cache), default /mnt/data/RemoteWM/win-sdk/<version>.
if(NOT REMOTEWM_WIN_SDK)
  if(DEFINED ENV{REMOTEWM_WIN_SDK})
    set(REMOTEWM_WIN_SDK "$ENV{REMOTEWM_WIN_SDK}")
  else()
    set(REMOTEWM_WIN_SDK "/mnt/data/RemoteWM/win-sdk/v1")
  endif()
endif()
set(REMOTEWM_WIN_SDK "${REMOTEWM_WIN_SDK}" CACHE PATH "Windows controller SDK root (scripts/winsdk.sh)")
# try_compile() projects re-read this file: hand the SDK root down to them.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES REMOTEWM_WIN_SDK)

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(_tc "${REMOTEWM_WIN_SDK}/llvm-mingw")
set(CMAKE_C_COMPILER "${_tc}/bin/x86_64-w64-mingw32-clang")
set(CMAKE_CXX_COMPILER "${_tc}/bin/x86_64-w64-mingw32-clang++")
set(CMAKE_RC_COMPILER "${_tc}/bin/x86_64-w64-mingw32-windres")
set(CMAKE_AR "${_tc}/bin/llvm-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_tc}/bin/llvm-ranlib" CACHE FILEPATH "")
set(CMAKE_STRIP "${_tc}/bin/llvm-strip" CACHE FILEPATH "")

set(CMAKE_FIND_ROOT_PATH "${_tc}/x86_64-w64-mingw32" "${REMOTEWM_WIN_SDK}/prefix" "${REMOTEWM_WIN_SDK}/qt/windows")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_PREFIX_PATH "${REMOTEWM_WIN_SDK}/prefix" "${REMOTEWM_WIN_SDK}/qt/windows")

# Qt for Windows needs the same-version host tools (moc, rcc, qmlcachegen, qsb).
set(QT_HOST_PATH "${REMOTEWM_WIN_SDK}/qt/host" CACHE PATH "")
set(QT_HOST_PATH_CMAKE_DIR "${REMOTEWM_WIN_SDK}/qt/host/lib/cmake" CACHE PATH "")

# pkg-config: only the SDK prefix, never the build host's .pc files.
set(ENV{PKG_CONFIG_LIBDIR} "${REMOTEWM_WIN_SDK}/prefix/lib/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "")

# Run test executables (ctest, gtest discovery) under Wine. WINEPATH (Qt + toolchain DLLs) comes from scripts/winsdk.sh.
find_program(REMOTEWM_WINE NAMES wine wine64)
if(REMOTEWM_WINE)
  set(CMAKE_CROSSCOMPILING_EMULATOR "${REMOTEWM_WINE}")
endif()
