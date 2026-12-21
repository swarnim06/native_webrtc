#!/usr/bin/env bash
# ==============================================================================
# Setup Precompiled WebRTC SDK for macOS Local Development
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET_DIR="${PROJECT_ROOT}/third_party/webrtc"

WEBRTC_RELEASE="m161.8219.0.0"
ARCH="$(uname -m)"

if [[ "${OSTYPE}" == "darwin"* ]]; then
    if [[ "${ARCH}" == "arm64" ]]; then
        ARCHIVE_NAME="webrtc.macos_arm64.tar.gz"
    else
        echo "Error: Only macOS Apple Silicon (arm64) is automatically configured. Detected: ${ARCH}"
        exit 1
    fi
else
    echo "Error: This script is for macOS. For Windows, use setup_webrtc.ps1"
    exit 1
fi

DOWNLOAD_URL="https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/${WEBRTC_RELEASE}/${ARCHIVE_NAME}"

echo "=========================================================="
echo " Setting up WebRTC SDK (${WEBRTC_RELEASE}) for macOS ${ARCH}"
echo "=========================================================="
echo "Target Directory: ${TARGET_DIR}"
echo "Downloading from: ${DOWNLOAD_URL}"

mkdir -p "${PROJECT_ROOT}/third_party"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

echo "--> Downloading ${ARCHIVE_NAME}..."
curl -fL --proto '=https' --tlsv1.2 --progress-bar -o "${TMP_DIR}/${ARCHIVE_NAME}" "${DOWNLOAD_URL}"
EXPECTED_SHA256="eddb709b02ef010db6e41d88fde00ba9c01da96358f8ab5fae28a571cc8354f3"
ACTUAL_SHA256="$(shasum -a 256 "${TMP_DIR}/${ARCHIVE_NAME}" | awk '{print $1}')"
if [[ "${ACTUAL_SHA256}" != "${EXPECTED_SHA256}" ]]; then echo "SHA-256 mismatch! expected=${EXPECTED_SHA256} actual=${ACTUAL_SHA256}" >&2; exit 1; fi

echo "--> Extracting into ${TARGET_DIR}..."
rm -rf "${TARGET_DIR}"
tar -xzf "${TMP_DIR}/${ARCHIVE_NAME}" -C "${PROJECT_ROOT}/third_party"

# Ensure the extracted directory is named 'webrtc'
if [[ -d "${PROJECT_ROOT}/third_party/webrtc" ]]; then
    echo "WebRTC SDK successfully installed in ${TARGET_DIR}"
else
    echo "Warning: Checking directory structure in ${PROJECT_ROOT}/third_party"
    ls -la "${PROJECT_ROOT}/third_party"
fi

echo "=========================================================="
echo " WebRTC SDK Setup Complete!"
echo " Next step: build the project with:"
echo "   cmake -B build -DENABLE_UI=OFF -DCMAKE_BUILD_TYPE=Release"
echo "   cmake --build build -j8"
echo "=========================================================="
