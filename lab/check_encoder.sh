set -eu
cd /lab
g++ -O2 -std=c++20 -fPIC -Isrc/src src/lab/encoder_test.cpp $(pkg-config --cflags --libs Qt6Gui libavcodec libavutil libswscale) -o build/encoder_test
build/encoder_test
