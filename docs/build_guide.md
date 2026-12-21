# Build Guide (`rocc-webrtc-sdk`)

## 1. Default Build (SDK + Tests Only)
By default, `ROCC_BUILD_EXAMPLES=OFF`, so configuring and building the root project builds **only** the SDK (`rocc_webrtc_static` & `rocc_webrtc_shared`) and GoogleTest targets (`rocc_sdk_unit_tests`, `rocc_sdk_integration_tests`).

### macOS (Apple Silicon)
```bash
# 1. Install build tools & GoogleTest
brew install cmake googletest

# 2. Fetch pinned prebuilt libwebrtc (M161.8219.0.0) if not already in third_party/webrtc/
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
# Windows M161 requires clang-cl + matching Chromium libc++ headers.
$env:ROCC_WEBRTC_CLANG_CL = "C:/m161-toolchain/clang/bin/clang-cl.exe"
$env:ROCC_WEBRTC_LIBCXX_INCLUDE_DIR = "C:/m161-toolchain/libcxx/include" # must contain __config_site
$env:ROCC_NINJA = "C:/toolchain/ninja.exe"
.\scripts\sync_webrtc.ps1
# Delete build\windows-x64-release if generated with the old Visual Studio generator.
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release
```

## 2. Pinned `libwebrtc` Version Matrix & Toolchain ABI Notes

| Platform | Pinned Release (`shiguredo/webrtc-build`) | Rationale & Notes |
|---|---|---|
| macOS (`arm64`) | `m161.8219.0.0` | M161 candidate; validate VideoToolbox and CoreAudio on Apple Silicon. |
| Linux (`x86_64`) | `m157.8103.4.0` | Ubuntu 22.04 libstdc++/libc++ prebuilt static archive. |
| Windows (`x64`) | `m161.8219.0.0` | Requires matching `clang-cl` + Chromium libc++ headers and static CRT (`/MT`); MSVC STL is not compatible. |

### Windows M161 Toolchain Requirements
Use the M161-matched Chromium clang-cl and libc++ headers (the directory must contain `__config_site`); the Visual Studio-bundled compiler or arbitrary LLVM install is not guaranteed to match. The prebuilt archive does not include this toolchain. The Windows preset uses Ninja and requires `ROCC_WEBRTC_CLANG_CL`, `ROCC_WEBRTC_LIBCXX_INCLUDE_DIR`, and `ROCC_NINJA`. Delete the build directory when switching generators.

### Sanitizer Builds (macOS / Linux)
Use `-DROCC_SANITIZER_MODE` on non-MSVC targets:
```bash
# ASan + UBSan (default when -DROCC_ENABLE_SANITIZERS=ON)
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DROCC_SANITIZER_MODE=ASAN_UBSAN

# ThreadSanitizer (concurrency tests)
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DROCC_SANITIZER_MODE=TSAN
```

### macOS Chromium `libc++` (`__Cr`) ABI Isolation
On macOS, `shiguredo/webrtc-build` `libwebrtc.a` is compiled with Chromium's internal `std::__Cr` libc++ ABI and `NDEBUG=1` rather than Apple's default libc++. To keep consumers completely insulated:
- `src/platform/common/abi_compat.h` and `src/platform/macos/abi_string_compat.cpp` are applied **strictly** to adapter translation units (`ROCC_WEBRTC_ADAPTER_SOURCES`) via `-include`, and are never exposed in `include/rocc/webrtc/`.
- Tested toolchain: AppleClang 21 (`Xcode` / Command Line Tools), Apple Silicon (`arm64`), across `Release`, `Debug (-O0)`, `ASAN_UBSAN`, and `TSAN`.
- Any upgrade of `EXPECTED_VERSION` in `scripts/sync_webrtc.sh` / `scripts/sync_webrtc.ps1` must be validated across `ConfigValidationTest` (empty + multi-URL ICE servers), `SetConfiguration`, `RoccSharedSmokeTest`, and downstream `find_package(rocc-webrtc-sdk)` consumers.

## 3. Building Examples Independently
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
