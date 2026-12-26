#!/bin/bash
set -eu
cd /lab
libdir=$(dirname "$(find build -name libKRdp.so |head -1)")
pkg_raw="$(pkg-config --cflags --libs Qt6Gui Qt6Network freerdp3 freerdp-server3)"
read -r -a pkg_flags <<< "$pkg_raw"
g++ -std=c++20 -fPIC -Isrc/src -Ibuild/src -Ibuild src/lab/probe.cpp -L"$libdir" -Wl,-rpath,/lab/"$libdir" -lKRdp "${pkg_flags[@]}" -o build/probe
