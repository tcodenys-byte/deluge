#!/usr/bin/env bash
# Cross-compile deluge.exe on Linux (needs mingw-w64). On Windows, use MSYS2's
# mingw64 shell and run the same script.
set -euo pipefail
cd "$(dirname "$0")"
CXX=${CXX:-x86_64-w64-mingw32-g++}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}
mkdir -p build
"$WINDRES" src/deluge.rc -O coff -o build/deluge_res.o
"$CXX" -O2 -std=c++17 -municode -mwindows -Wall -Wno-unused-function \
  -D_USE_MATH_DEFINES -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 \
  src/deluge.cpp build/deluge_res.o -o build/deluge.exe \
  -static -static-libgcc -static-libstdc++ \
  -lgdiplus -lws2_32 -lole32 -lshell32 -lcomdlg32 -luuid -lurlmon -lgdi32 -luser32
echo "built build/deluge.exe"
