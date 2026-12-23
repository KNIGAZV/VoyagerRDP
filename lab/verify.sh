#!/bin/bash
set -eu
cd /lab
for test in pacing layout; do
  g++ -Wall -Wextra -Werror -std=c++20 -Isrc/src "src/lab/${test}_test.cpp" -o "/tmp/${test}_test"
  "/tmp/${test}_test"
done
cmake -S src -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF
cmake --build build -j2 --target krdpserver
server=$(find build -type f -name krdpserver -executable -print -quit)
test -n "$server"
QT_QPA_PLATFORM=offscreen "$server" --version
