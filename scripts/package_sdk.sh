#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"

"${SCRIPT_DIR}/build_sdk.sh" Release
cmake --install "${BUILD_DIR}" --prefix "${BUILD_DIR}/install"
cpack --config "${BUILD_DIR}/CPackConfig.cmake" -B "${BUILD_DIR}/packages"
