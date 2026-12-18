#!/bin/sh
# Cross-compile FontMetrics.mod2 from Linux with zig
ZIG=${ZIG:-zig}
cd "$(dirname "$0")"
"$ZIG" c++ -target x86_64-windows-gnu -shared -O2 -std=c++17 \
  -o ../FontMetrics.mod2 FontMetrics.cpp -ldwrite -lole32
