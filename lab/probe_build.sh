set -eu
cd /lab
libdir=$(dirname "$(find build -name libKRdp.so |head -1)")
g++ -std=c++20 -fPIC -Isrc/src -Ibuild/src -Ibuild src/lab/probe.cpp -L"$libdir" -Wl,-rpath,/lab/"$libdir" -lKRdp $(pkg-config --cflags --libs Qt6Gui Qt6Network freerdp3 freerdp-server3) -o build/probe
