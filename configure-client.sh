#!/bin/bash
# Co-op client build script for MSYS2 UCRT64 on Windows
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build-client"

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

cmake "$SCRIPT_DIR" \
    -G "Ninja" \
    -DCMAKE_BUILD_TYPE=Release \
    -DNET=ON \
    -DCURSES=ON \
    -DTILES=OFF \
    -DTESTS=OFF \
    -DMSYS2=ON \
    -DDYNAMIC_LINKING=OFF \
    -DCMAKE_CXX_FLAGS="-Wno-maybe-uninitialized"

echo ""
echo "Configure done. Now building..."
cmake --build . --target cataclysm -j"$(nproc)"

echo ""
echo "=== BUILD COMPLETE ==="
ls -la "$BUILD_DIR/src/cataclysm.exe" 2>/dev/null || echo "ERROR: cataclysm.exe not found"
