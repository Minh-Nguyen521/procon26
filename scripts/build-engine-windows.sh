#!/usr/bin/env bash
# ============================================================
# build-windows.sh — build ENGINE OURS (hexudon_solver) on Windows
# (2026-12-07 port session). Two paths, use whichever fits:
#
# [A] NATIVE (recommended for daily use on the Windows box)
#   1. Install Visual Studio 2022 Community (C++ workload) OR
#      MSYS2 MinGW (pacman -S mingw-w64-x86-64-gcc cmake).
#   2. Then in PowerShell (MSVC):
#        cmake -B build-win -S . -DCMAKE_BUILD_TYPE=Release
#        cmake --build build-win --config Release -j
#        cd build-win; ctest
#   Or in MSYS2 MinGW shell:
#        cmake -B build-win -S . -DCMAKE_BUILD_TYPE=Release
#        cmake --build build-win -j && cd build-win && ctest
#   Output: build-win\hexudon_rest.exe, bench5.exe, tests.
#   Requirements at RUNTIME only: curl.exe in PATH (Windows 10 1803+
#   ships it) for the REST client's HTTPS calls.
#
# [B] CROSS-COMPILED FROM macOS/Linux (verified in this session):
#   sudo apt-get install g++-mingw-w64-x86-64 posix   (or brew install ...)
#   x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc \
#       src/rest_main.cpp src/core/simulator_impl.cpp \
#       -o hexudon_rest.exe -lws2_32
#   (Verifier command used: RC=0 with zero errors on ubuntu:24.04
#    mingw-w64 toolchain; simulator/solver/rest all compile clean.)
#
# [C] DOCKER (zero-setup, like the P37 client runner):
#   docker run --rm -v "$(pwd):/src" -w /src ubuntu:24.04 bash -c \
#     "apt-get update -qq && apt-get install -y -qq g++-mingw-w64-x86-64-posix && \
#      x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc src/rest_main.cpp \
#      src/core/simulator_impl.cpp -o hexudon_rest.exe -lws2_32"
#   Produces a Windows .exe usable on any x64 Windows.
#
# Notes:
#  - CMakeLists.txt auto-switches flags on WIN32 (MSVC /O2+/arch:AVX2,
#    MinGW -O3 -march=native); -fno-exceptions/-fno-rtti are mac/linux-only.
#  - hex_rest_client.hpp has _WIN32 branches: %TEMP% instead of /tmp,
#    _getpid, and cmd.exe double-quote escaping (curl.exe ships Win10+).
#  - qoi_core.hpp P/E-core tagging on Windows = SetThreadIdealProcessor
#    hint (sa heavy solver workers, light=round robin).
#  - Multi-instance: set PROCON_THREADS / run instances in separate dirs;
#    engine reads HEXUDON_* envs from .env next to the exe.
set -euo pipefail
echo "See the header of this file for the 3 build paths (native/cross/docker)."
echo "Quick docker cross-build:"
docker run --rm -v "$(pwd):/src" -w /src ubuntu:24.04 bash -c \
  "apt-get update -qq >/dev/null && apt-get install -y -qq g++-mingw-w64-x86-64-posix >/dev/null 2>&1 && \
   x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc src/rest_main.cpp src/core/simulator_impl.cpp -o /src/hexudon_rest.exe -lws2_32 && \
   echo OK: hexudon_rest.exe built" || \
  echo "docker unavailable — use path [A] native (see header)"
