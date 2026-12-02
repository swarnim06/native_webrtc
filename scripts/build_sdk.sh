#!/usr/bin/env bash
set -euo pipefail

# Build rocc-webrtc-sdk using CMake presets or default Release configuration.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_TYPE="${1:-Release}"
BUILD_DIR="${ROOT_DIR}/build"

cmake -B "${BUILD_DIR}" -S "${ROOT_DIR}" \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
    -DROCC_BUILD_STATIC=ON \
    -DROCC_BUILD_SHARED=ON \
    -DROCC_BUILD_TESTS=ON \
    -DROCC_BUILD_EXAMPLES=OFF

cmake --build "${BUILD_DIR}" -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)"
ctest --test-dir "${BUILD_DIR}" --output-on-failure
