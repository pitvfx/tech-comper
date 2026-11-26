#!/usr/bin/env bash
# Builds OpenColorIO 2 (static, Release, no apps/python/tests/docs) into build/deps/ocio, where the
# CMake presets look for it (CMAKE_PREFIX_PATH). Needed where the system has no OCIO >= 2.1
# (Ubuntu 22.04's apt has only 1.1). Dependencies OCIO doesn't find (expat, yaml-cpp, pystring,
# minizip-ng) are fetched and built by OCIO itself. Run once; re-running does nothing if it's there.
#   scripts/build-ocio.sh [--force]
set -euo pipefail

VERSION="v2.4.2"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="$ROOT/build/deps/ocio"
WORK="$ROOT/build/deps/ocio-src"

if [[ "${1:-}" != "--force" && -f "$PREFIX/lib/cmake/OpenColorIO/OpenColorIOConfig.cmake" ]]; then
  echo "OpenColorIO is already in $PREFIX (use --force to rebuild)"
  exit 0
fi

mkdir -p "$WORK"
if [[ ! -d "$WORK/OpenColorIO" ]]; then
  git clone --depth 1 --branch "$VERSION" https://github.com/AcademySoftwareFoundation/OpenColorIO.git "$WORK/OpenColorIO"
fi
cmake -S "$WORK/OpenColorIO" -B "$WORK/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUILD_SHARED_LIBS=OFF \
  -DOCIO_BUILD_APPS=OFF \
  -DOCIO_BUILD_PYTHON=OFF \
  -DOCIO_BUILD_TESTS=OFF \
  -DOCIO_BUILD_GPU_TESTS=OFF \
  -DOCIO_BUILD_DOCS=OFF \
  -DOCIO_BUILD_OPENFX=OFF \
  -DOCIO_INSTALL_EXT_PACKAGES=MISSING
cmake --build "$WORK/build" -j "$(nproc 2>/dev/null || sysctl -n hw.ncpu)"
cmake --install "$WORK/build"
# A static OCIO needs the dependencies it fetched at link time: install them next to it (its
# OpenColorIOConfig.cmake finds them through the same prefix).
if [[ -d "$WORK/build/ext/dist" ]]; then
  cp -a "$WORK/build/ext/dist/." "$PREFIX/"
fi
echo "OpenColorIO $VERSION installed in $PREFIX"
