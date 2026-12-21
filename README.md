# ROCC Native C++ WebRTC SDK (`rocc-webrtc-sdk`)

A lightweight, cross-platform C++20 WebRTC SDK built as a thin PImpl abstraction over Google's prebuilt `libwebrtc` (`M161.8219.0.0` on macOS arm64/Windows x64; `M157.8103.4.0` on Linux x64), targeting Windows x64, Linux x64, and macOS (Apple Silicon).

| Platform | Architecture | Pinned `libwebrtc` (`shiguredo/webrtc-build`) | Sync Script |
|---|---|---|---|
| macOS | Apple Silicon (`arm64`) | `m161.8219.0.0` (`webrtc.macos_arm64.tar.gz`) | `scripts/sync_webrtc.sh` |
| Linux | `x86_64` (Ubuntu 22.04+) | `m157.8103.4.0` (`webrtc.ubuntu-22.04_x86_64.tar.gz`) | `scripts/sync_webrtc.sh` |
| Windows | `x64` (clang-cl + VS 2022 SDK) | `m161.8219.0.0` (`webrtc.windows_x86_64.zip`; clang-cl + matching Chromium libc++ required) | `scripts/sync_webrtc.ps1` |

The core SDK builds **static (`rocc::webrtc_static`)** and **shared (`rocc::webrtc_shared`)** libraries with zero signaling/WebSocket/UI coupling. Complete consumer applications live separately under [`examples/`](examples/) so they can be built and tested independently (`ROCC_BUILD_EXAMPLES=OFF` by default).

---

## Repository Structure

```text
.
├── include/rocc/webrtc/        # Public C++ SDK headers (no libwebrtc types exposed)
│   ├── webrtc.h
│   ├── webrtc_client.h
│   ├── webrtc_config.h
│   ├── webrtc_error.h
│   ├── webrtc_export.h
│   ├── webrtc_types.h
│   ├── webrtc_version.h
│   ├── peer/                   # PeerConnection, config, observer
│   ├── signaling/              # SessionDescription, IceCandidate
│   ├── network/                # IceServer, NetworkConfig
│   └── advanced/               # Explicit opt-in native handles
├── src/
│   ├── core/                   # WebRtcClient, types, version
│   ├── peer/                   # PeerConnection PImpl & observer lifetime guard
│   ├── signaling/              # SDP/ICE validation and libwebrtc conversion
│   ├── common/                 # Thread-safe SdkLogger
│   ├── adapters/libwebrtc/     # Centralized libwebrtc integration & ABI bridge
│   └── platform/               # Platform-isolated code (macOS VideoToolbox / ABI)
├── tests/
│   ├── unit/                   # GoogleTest unit suite (static SDK link)
│   └── integration/            # GoogleTest loopback/lifecycle suite (shared SDK link)
├── examples/
│   ├── browser_interop/        # Minimal Milestone 1 Chrome <-> SDK DataChannel interop
│   └── rocc_agent/             # Full ROCC signaling/capture/browser console app (standalone)
├── cmake/                      # CMake modules (WebRtcDependency, PlatformConfig, Packaging, etc.)
├── scripts/                    # SDK & prebuilt libwebrtc helper scripts
├── docs/                       # Architecture, threading, lifecycle, build guide, ADRs
├── CMakeLists.txt
└── CMakePresets.json
```

---

## Quick Start (SDK + GoogleTest Suite)

Configuring at the repository root builds **only** the SDK libraries and GoogleTest tests by default (`ROCC_BUILD_EXAMPLES=OFF`):

### macOS (Apple Silicon)
```bash
# 1. Install dependencies (GoogleTest & CMake)
brew install cmake googletest

# 2. Fetch prebuilt libwebrtc (M161.8219.0.0) if not already in third_party/webrtc/
./scripts/sync_webrtc.sh

# 3. Configure, build (static + shared), and run tests
cmake --preset macos-release
cmake --build --preset macos-release
ctest --preset macos-release
```

Or using [`scripts/build_sdk.sh`](scripts/build_sdk.sh):
```bash
./scripts/build_sdk.sh Release
```

### Windows x64 / Linux x64
See [`docs/build_guide.md`](docs/build_guide.md) for Windows x64 (`windows-x64-release`) and Linux x64 (`linux-x64-release`) preset commands.

---

## Milestone 1 Capabilities Implemented

- `WebRtcClient::Create()`, `Initialize()`, `CreatePeerConnection()`, `Shutdown()`
- RAII PImpl `PeerConnection` (`CreateOffer`, `CreateAnswer`, `SetLocalDescription`, `SetRemoteDescription`, `AddIceCandidate`, `RestartIce`, `CreateDataChannel`, `SendData`, `Close`)
- Safe `std::weak_ptr<PeerConnectionObserver>` lifecycle guaranteeing zero callbacks after observer destruction or `Close()`/`Shutdown()`
- Typed `Error` / `Result<T>` across public boundaries (zero C++ exceptions across SDK boundary)
- Both static (`librocc_webrtc.a` / `rocc_webrtc.lib`) and shared (`librocc_webrtc.dylib` / `rocc_webrtc.dll`) targets
- GoogleTest unit (`rocc_sdk_unit_tests`) and integration (`rocc_sdk_integration_tests`) suites

---

## Testing Examples Independently

### 1. Milestone 1 Browser Interop (`examples/browser_interop`)
Uses only `rocc/webrtc/webrtc.h` to establish a live DataChannel connection with Chrome:
```bash
cmake -B build -S . -DROCC_BUILD_EXAMPLES=ON
cmake --build build --target rocc_browser_interop
./build/examples/browser_interop/rocc_browser_interop
```
Then open [`examples/browser_interop/browser.html`](examples/browser_interop/browser.html) in Chrome and exchange the Offer/Answer JSON.

### 2. Complete ROCC Desktop/Web Console App (`examples/rocc_agent`)
The full ROCC signaling (`WinHttpWsClient`, `MacWssClient`), screen/camera capture, and browser console live standalone under [`examples/rocc_agent/`](examples/rocc_agent/):
```bash
cmake -B examples/rocc_agent/build -S examples/rocc_agent -DENABLE_UI=OFF
cmake --build examples/rocc_agent/build -j
ctest --test-dir examples/rocc_agent/build --output-on-failure

# Start companion web UI & ROCC Origin proxy:
node examples/rocc_agent/tools/rocc_dev_server.mjs
```

---

## Documentation
- [`docs/architecture.md`](docs/architecture.md)
- [`docs/threading_model.md`](docs/threading_model.md)
- [`docs/lifecycle.md`](docs/lifecycle.md)
- [`docs/build_guide.md`](docs/build_guide.md)
- [`docs/performance_baseline.md`](docs/performance_baseline.md)
- [`docs/adr/0001-cpp20-and-prebuilt-libwebrtc.md`](docs/adr/0001-cpp20-and-prebuilt-libwebrtc.md)
