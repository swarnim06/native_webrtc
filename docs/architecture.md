# Architecture Overview (`rocc-webrtc-sdk`)

## 1. Design Goals
- **Thin PImpl facade over Google `libwebrtc` (`M161.8219.0.0` on Windows/macOS; `M157.8103.4.0` on Linux)**: public headers under `include/rocc/webrtc/` contain zero `libwebrtc` headers (except optional explicit escape hatch `advanced/native_peer_connection.h`).
- **No signaling transport or UI inside the SDK**: SDP strings and ICE candidates cross the API as value types (`SessionDescription`, `IceCandidate`); WebSocket/HTTP transport stays in the consuming application (see `examples/rocc_agent` and `examples/browser_interop`).
- **Strict binary ABI isolation**:
  - Public core (`src/core/`, `src/peer/`, `src/common/`) compiles using the system C++ standard library.
  - Adapter files (`src/adapters/libwebrtc/`, `src/signaling/`, `src/platform/`) link `LibWebRTC::LibWebRTC` as `PRIVATE`. On macOS, only adapter translation units apply Chromium `libc++` vector shims and communicate across an internal C-primitive bridge (`src/adapters/libwebrtc/native_bridge.h`).

## 2. Module Layout
- **`include/rocc/webrtc/`**: Public headers (`WebRtcClient`, `PeerConnection`, `PeerConnectionObserver`, config/types/error/version).
- **`src/core/`**: `WebRtcClient` (with internal lifecycle `Impl`), type string conversions, versioning.
- **`src/peer/`**: `PeerConnection` PImpl lifecycle and observer state management.
- **`src/signaling/`**: `SessionDescription`, `IceCandidate`, and `RTCConfiguration` validation and conversion.
- **`src/adapters/libwebrtc/`**: `NativeObserverBridge`, `PeerConnectionFactory` + `Thread` ownership, async SDP/ICE observer bridges.
- **`src/platform/`**: Platform-specific codecs/ABI shims isolated away from public interfaces.
