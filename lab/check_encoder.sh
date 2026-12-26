#!/bin/bash
set -eu
cd /lab
pkg_raw="$(pkg-config --cflags --libs Qt6Gui libavcodec libavutil libswscale)"
read -r -a pkg_flags <<< "$pkg_raw"
g++ -O2 -std=c++20 -fPIC -Isrc/src src/lab/encoder_test.cpp "${pkg_flags[@]}" -o build/encoder_test
build/encoder_test
