#!/bin/sh
# Builds ratemon_vis.asi (32-bit Windows, goes next to hl.exe) with zig: pip install ziglang==0.17.1
set -e
cd "$(dirname "$0")"
mkdir -p build
python -m ziglang c++ -target x86-windows-gnu -std=c++17 -O2 -shared -fno-exceptions -Wall \
  vis/ratemon_vis.cpp vis/ratemon_vis-x86.def -o build/ratemon_vis.asi
echo "built build/ratemon_vis.asi"
