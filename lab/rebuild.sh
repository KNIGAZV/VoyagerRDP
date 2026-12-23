#!/bin/bash
set -eu
cd /lab
export LANG=C.UTF-8
g++ -std=c++20 -fPIC -Isrc/src src/lab/map_test.cpp $(pkg-config --cflags --libs Qt6Gui) -o /tmp/map_test
/tmp/map_test
bash src/lab/verify.sh
bash src/lab/probe_build.sh
