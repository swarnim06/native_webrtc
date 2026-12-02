# ADR 0001: C++20 Requirement, Prebuilt `libwebrtc` M157, and Adapter ABI Boundary

- **Status**: Accepted (Milestone 1)

## Context
1. Our pinned upstream `libwebrtc` revision is **`M157.8103.4.0`** (`95554e4a0c`). Its public API (`RtpTransceiverInterface::SetCodecPreferences(std::span<...>)`) requires **C++20** and uses `webrtc::scoped_refptr` / `webrtc::Thread`.
2. Building Chromium/WebRTC from source with GN/Ninja requires `depot_tools` and 30+ GB per workstation, whereas prebuilt Shiguredo `m157.8103.4.0` binaries are immediately reproducible across macOS arm64, Windows x64, and Linux x64.
3. On macOS, Shiguredo's prebuilt `libwebrtc.a` uses Chromium's custom `libc++` (`std::__Cr` + size-based `std::vector`) rather than Apple system `libc++` (`std::__1`).

## Decision
1. Set `CXX_STANDARD 20` across the SDK while keeping all public headers under `include/rocc/webrtc/` free of `libwebrtc` types and exceptions.
2. Consume pinned prebuilt `libwebrtc` `M157.8103.4.0` via `cmake/WebRtcDependency.cmake` (`LibWebRTC::LibWebRTC`, linked `PRIVATE`).
3. Keep `src/core/`, `src/peer/`, and `src/common/` in standard system C++ (`std::__1` on macOS) and isolate `libwebrtc` calls behind a pure C-primitive internal bridge (`src/adapters/libwebrtc/native_bridge.h`).

## Consequences
- Downstream SDK consumers link static (`librocc_webrtc.a` / `rocc_webrtc.lib`) or shared (`librocc_webrtc.dylib` / `rocc_webrtc.dll`) targets using standard C++ toolchains with zero `libwebrtc` headers or Chromium ABI shims exposed.
- Both macOS `rocc_webrtc_static` and `rocc_webrtc_shared` link cleanly and pass GoogleTest unit and integration suites.
