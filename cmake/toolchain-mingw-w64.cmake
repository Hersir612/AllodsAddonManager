# CMake toolchain for cross-compiling to 64-bit Windows with mingw-w64 on Linux.
#
# Pairs with Arch's `mingw-w64-gcc` (GCC 16, C++26) and the AUR cross libraries
# `mingw-w64-qt6-base` + `mingw-w64-libarchive`, which install under
# /usr/x86_64-w64-mingw32. Qt's host tools (moc/rcc/uic) come from the native
# qt6-base via QT_HOST_PATH (set in the windows-cross preset).
#
# Usage: cmake --preset windows-cross

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(TOOLCHAIN_PREFIX x86_64-w64-mingw32)
set(CMAKE_C_COMPILER   ${TOOLCHAIN_PREFIX}-gcc)
set(CMAKE_CXX_COMPILER ${TOOLCHAIN_PREFIX}-g++)
set(CMAKE_RC_COMPILER  ${TOOLCHAIN_PREFIX}-windres)

# Look for headers/libraries/packages in the mingw sysroot; run host programs
# (moc, ninja, git) from the host.
set(CMAKE_FIND_ROOT_PATH /usr/${TOOLCHAIN_PREFIX})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
