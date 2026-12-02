#!/bin/sh
# PION/1 Studio -- Linux build scaffold.
# Deps (Debian/Ubuntu): sudo apt install libfltk1.3-dev libsdl2-dev cmake g++
# Deps (Fedora):        sudo dnf install fltk-devel SDL2-devel cmake gcc-c++
set -e
cd "$(dirname "$0")/.."
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
echo "Built: $(pwd)/build/pion1_studio"
