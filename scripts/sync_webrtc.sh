#!/usr/bin/env bash
set -euo pipefail
# macOS arm64 uses M161; Linux x64 remains on M157 (Linux is outside this migration).
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET_DIR="${ROOT_DIR}/third_party/webrtc"
OS_NAME="$(uname -s)"
ARCH_NAME="$(uname -m)"
if [[ "${OS_NAME}" == "Darwin" && "${ARCH_NAME}" == "arm64" ]]; then
    EXPECTED_VERSION="161.8219.0.0"
    EXPECTED_SHA256="eddb709b02ef010db6e41d88fde00ba9c01da96358f8ab5fae28a571cc8354f3"
    ARCHIVE="webrtc.macos_arm64.tar.gz"
elif [[ "${OS_NAME}" == "Linux" && "${ARCH_NAME}" == "x86_64" ]]; then
    EXPECTED_VERSION="157.8103.4.0"
    EXPECTED_SHA256=""
    ARCHIVE="webrtc.ubuntu-22.04_x86_64.tar.gz"
else
    echo "Unsupported platform for prebuilt download: ${OS_NAME}/${ARCH_NAME}" >&2; exit 1
fi
RELEASE_TAG="m${EXPECTED_VERSION}"
FORCE=0
if [[ "${1:-}" == "--force" || "${1:-}" == "-f" ]]; then FORCE=1; fi
if [[ "${FORCE}" -eq 0 && -f "${TARGET_DIR}/VERSIONS" ]] && \
   grep -q "^WEBRTC_BUILD_VERSION=${EXPECTED_VERSION}$" "${TARGET_DIR}/VERSIONS" && \
   [[ -f "${TARGET_DIR}/lib/libwebrtc.a" ]]; then
    echo "Found libwebrtc (${RELEASE_TAG}) in ${TARGET_DIR} (pass --force to re-download)."; exit 0
fi
URL="https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/${RELEASE_TAG}/${ARCHIVE}"
echo "Downloading ${URL} -> ${TARGET_DIR}"
mkdir -p "${ROOT_DIR}/third_party"
TMP_TAR="$(mktemp "${TMPDIR:-/tmp}/rocc-webrtc.XXXXXX.tar.gz")"
trap 'rm -f "${TMP_TAR}"' EXIT
curl -fL --proto '=https' --tlsv1.2 "${URL}" -o "${TMP_TAR}"
COMPUTED_SHA="$(shasum -a 256 "${TMP_TAR}" | awk '{print $1}')"
CHECKSUM="${ROCC_WEBRTC_SHA256:-${EXPECTED_SHA256}}"
echo "Downloaded ${ARCHIVE} (sha256=${COMPUTED_SHA})"
if [[ -n "${CHECKSUM}" && "${COMPUTED_SHA}" != "${CHECKSUM}" ]]; then
    echo "ERROR: SHA-256 checksum mismatch! expected=${CHECKSUM} actual=${COMPUTED_SHA}" >&2; exit 1
fi
rm -rf "${TARGET_DIR}"
tar -xzf "${TMP_TAR}" -C "${ROOT_DIR}/third_party"
echo "Installed libwebrtc (${RELEASE_TAG}) in ${TARGET_DIR}"
