# Build Guide (`rocc-webrtc-sdk`)

## 1. Default Build (SDK + Tests Only)
By default, `ROCC_BUILD_EXAMPLES=OFF`, so configuring and building the root project builds **only** the SDK (`rocc_webrtc_static` & `rocc_webrtc_shared`) and GoogleTest targets (`rocc_sdk_unit_tests`, `rocc_sdk_integration_tests`).

### macOS (Apple Silicon)
```bash
# 1. Install build tools & GoogleTest
brew install cmake googletest

# 2. Fetch pinned prebuilt libwebrtc (M157.8103.4.0) if not already in third_party/webrtc/
./scripts/sync_webrtc.sh

# 3. Configure, build (static + shared), and run tests
cmake --preset macos-release
cmake --build --preset macos-release
ctest --preset macos-release
```

### Windows x64 / Linux x64
```bash
# Linux (Ubuntu 22.04+): fetch prebuilt libwebrtc via scripts/sync_webrtc.sh, install libgtest-dev
cmake --preset linux-x64-release
cmake --build --preset linux-x64-release
ctest --preset linux-x64-release
```

```powershell
# Windows x64: download prebuilt webrtc.windows_x86_64.zip (m155.8059.1.0, MSVC STL compatible) into third_party\webrtc and build + test
.\scripts\build_sdk.ps1

# Or step by step:
.\scripts\sync_webrtc.ps1
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release
```

## 2. Building Examples Independently
- **Milestone 1 Browser Interop (`examples/browser_interop`)**:
  ```bash
  cmake -B build -S . -DROCC_BUILD_EXAMPLES=ON
  cmake --build build --target rocc_browser_interop
  ```
- **Complete ROCC Agent Application (`examples/rocc_agent`)**:
  ```bash
  cmake -B examples/rocc_agent/build -S examples/rocc_agent -DENABLE_UI=OFF
  cmake --build examples/rocc_agent/build -j
  ctest --test-dir examples/rocc_agent/build --output-on-failure
  ```
