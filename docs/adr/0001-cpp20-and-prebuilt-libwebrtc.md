# ADR 0001: C++20 Requirement, Prebuilt `libwebrtc` M155, and Adapter ABI Boundary

- **Status**: Accepted (Milestone 1, updated for Windows MSVC compatibility)

## Context
1. Our pinned upstream `libwebrtc` revision is **`M155.8059.1.0`** (`shiguredo-webrtc-build/webrtc-build`). Its public API (`RtpTransceiverInterface::SetCodecPreferences(std::span<...>)`) requires **C++20** and uses `webrtc::scoped_refptr` / `webrtc::Thread`.
2. Starting in `m156+`, Shiguredo's Windows prebuilt archives (`webrtc.windows_x86_64.zip`) switched from MSVC STL (`use_custom_libcxx=false`) to `clang-cl` + bundled Chromium `libc++` (`std::__Cr`), which fails to link under standard MSVC `cl.exe` (`LNK2019` STL mismatch and `LNK2005` on `webrtc.lib(exception.obj)`). Pinning **`m155.8059.1.0`** preserves native MSVC `cl.exe` compatibility on Windows without requiring LLVM/`clang-cl`.
3. Building Chromium/WebRTC from source with GN/Ninja requires `depot_tools` and 30+ GB per workstation, whereas prebuilt Shiguredo `m155.8059.1.0` binaries are reproducible across macOS arm64, Windows x64, and Linux x64.
4. On macOS, Shiguredo's prebuilt `libwebrtc.a` uses Chromium's custom `libc++` (`std::__Cr` + size-based `std::vector`) rather than Apple system `libc++` (`std::__1`).

## Decision
1. Set `CXX_STANDARD 20` across the SDK while keeping all public headers under `include/rocc/webrtc/` free of `libwebrtc` types and exceptions.
2. Consume pinned prebuilt `libwebrtc` `M155.8059.1.0` via `cmake/WebRtcDependency.cmake` (`LibWebRTC::LibWebRTC`, linked `PRIVATE`).
3. Keep `src/core/`, `src/peer/`, and `src/common/` in standard system C++ (`std::__1` on macOS, MSVC STL on Windows) and isolate `libwebrtc` calls behind a pure C-primitive internal bridge (`src/adapters/libwebrtc/native_bridge.h`).

## Consequences
- Windows x64 builds cleanly with standard Visual Studio `MSVC cl.exe` (`/MT` Release) without requiring `clang-cl` or Chromium `libc++`.
- Downstream SDK consumers link static (`librocc_webrtc.a` / `rocc_webrtc_static.lib`) or shared (`librocc_webrtc.dylib` / `rocc_webrtc.dll`) targets using standard C++ toolchains with zero `libwebrtc` headers exposed.
