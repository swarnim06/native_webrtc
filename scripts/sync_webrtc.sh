#!/usr/bin/env bash
set -euo pipefail

# Downloads pinned prebuilt libwebrtc (Shiguredo m155.8059.1.0) for macOS arm64 / Linux x64.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET_DIR="${ROOT_DIR}/third_party/webrtc"
RELEASE_TAG="m155.8059.1.0"

OS_NAME="$(uname -s)"
ARCH_NAME="$(uname -m)"
if [[ "${OS_NAME}" == "Darwin" && "${ARCH_NAME}" == "arm64" ]]; then
    ARCHIVE="webrtc.macos_arm64.tar.gz"
elif [[ "${OS_NAME}" == "Linux" && "${ARCH_NAME}" == "x86_64" ]]; then
    ARCHIVE="webrtc.ubuntu-22.04_x86_64.tar.gz"
else
    echo "Unsupported platform for prebuilt download: ${OS_NAME}/${ARCH_NAME}" >&2
    exit 1
fi

URL="https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/${RELEASE_TAG}/${ARCHIVE}"
echo "Downloading ${URL} -> ${TARGET_DIR}"
mkdir -p "${ROOT_DIR}/third_party"
TMP_TAR="/tmp/${ARCHIVE}"
curl -fL "${URL}" -o "${TMP_TAR}"
rm -rf "${TARGET_DIR}"
tar -xzf "${TMP_TAR}" -C "${ROOT_DIR}/third_party"
rm -f "${TMP_TAR}"
echo "Installed libwebrtc (${RELEASE_TAG}) in ${TARGET_DIR}"
