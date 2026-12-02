#!/bin/sh
# PION/1 Studio -- macOS build scaffold.
# Deps: brew install fltk sdl2 cmake
set -e
cd "$(dirname "$0")/.."
BREW_PREFIX=$(brew --prefix 2>/dev/null || echo /usr/local)
cmake -B build -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH="$BREW_PREFIX;$BREW_PREFIX/opt/fltk;$BREW_PREFIX/opt/sdl2"
cmake --build build -j"$(sysctl -n hw.ncpu)"
echo "Built: $(pwd)/build/pion1_studio"
