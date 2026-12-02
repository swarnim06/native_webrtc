#!/usr/bin/env bash
set -euo pipefail

# Optional GN + Ninja source build helper when building custom libwebrtc from source.
# Milestone 1 consumes pinned prebuilt artifacts via scripts/sync_webrtc.sh by default.
WEBRTC_SRC_DIR="${1:-}"
OUT_DIR="${2:-out/Release}"

if [[ -z "${WEBRTC_SRC_DIR}" || ! -d "${WEBRTC_SRC_DIR}" ]]; then
    echo "Usage: $0 <path-to-webrtc-src> [out-dir]" >&2
    echo "Requires Chromium depot_tools (gn, ninja) in PATH." >&2
    exit 1
fi

command -v gn >/dev/null 2>&1 || { echo "gn not found in PATH" >&2; exit 1; }
command -v ninja >/dev/null 2>&1 || { echo "ninja not found in PATH" >&2; exit 1; }

cd "${WEBRTC_SRC_DIR}"
gn gen "${OUT_DIR}" --args='is_debug=false is_component_build=false rtc_include_tests=false rtc_build_examples=false use_rtti=true'
ninja -C "${OUT_DIR}" webrtc
