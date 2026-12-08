#!/bin/sh
# Builds ratemon_mm.dll (32-bit Windows) with zig: pip install ziglang==0.17.1
set -e
cd "$(dirname "$0")"
mkdir -p build
INC=""
for d in include include/cssdk/common include/cssdk/dlls include/cssdk/engine include/cssdk/game_shared \
         include/cssdk/pm_shared include/cssdk/public include/metamod src; do INC="$INC -I$d"; done
python -m ziglang c++ -target x86-windows-gnu -std=c++17 -O2 -shared -fno-exceptions \
  -Wall -Wno-unused-function -Wno-unknown-pragmas -Wno-invalid-offsetof -Wno-writable-strings -Wno-microsoft-anon-tag -Wno-macro-redefined \
  $INC src/meta.cpp src/ratemon.cpp ratemon-x86.def -o build/ratemon_mm.dll
echo "built build/ratemon_mm.dll"
