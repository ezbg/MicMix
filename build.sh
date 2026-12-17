#!/bin/sh
# Cross-compile from Linux (Debian/Ubuntu: apt install g++-mingw-w64-x86-64)
set -e
mkdir -p bin
x86_64-w64-mingw32-g++ -O2 -std=c++17 -DUNICODE -D_UNICODE -shared -static -static-libgcc -static-libstdc++ \
  src/MicMixAPO.cpp -o bin/MicMixAPO.dll \
  -lole32 -lmmdevapi -lcomctl32 -ladvapi32 -luser32 -lgdi32 -lwinmm -luuid -lgdiplus -luxtheme -lshell32 -lwinhttp
x86_64-w64-mingw32-strip bin/MicMixAPO.dll
echo "Built bin/MicMixAPO.dll"
