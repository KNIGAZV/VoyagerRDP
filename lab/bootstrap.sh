#!/bin/bash
set -eu
export DEBIAN_FRONTEND=noninteractive
sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
apt-get -o Acquire::Retries=2 update
apt-get -y --no-install-recommends build-dep krdp
apt-get -y --no-install-recommends install ninja-build g++ cmake libavcodec-dev libavutil-dev libswscale-dev ffmpeg
cmake -S src -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF
cmake --build build -j2
