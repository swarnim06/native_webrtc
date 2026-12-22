# Threading Model (`rocc-webrtc-sdk`)

## 1. Execution Contexts
On Windows/Linux, `FactoryManager` (`native_bridge.cpp`) creates dedicated `webrtc::Thread` instances per `WebRtcClient` (`rocc_webrtc_net`, `rocc_webrtc_wrk`, `rocc_webrtc_sig`); on macOS, `RTCPeerConnectionFactory` owns the corresponding network, worker, and signaling threads:
1. **`rocc_webrtc_net` (`network_thread`)**: socket I/O, ICE connectivity checks, DTLS, SRTP, SCTP.
2. **`rocc_webrtc_sig` (`signaling_thread`)**: PeerConnection state machine, SDP offer/answer generation, `PeerConnectionObserver` notifications, and `DataChannelObserver` callbacks.

No extra SDK worker threads are created in Milestone 1.

## 2. Callback Contract
- `CreateOffer` / `CreateAnswer` (`CreateSdpCallback`), `SetLocalDescription` / `SetRemoteDescription` (`CompletionCallback`), and all `PeerConnectionObserver` callbacks execute on **`rocc_webrtc_sig`**.
- **No internal SDK mutexes are held while invoking external callbacks.**
- Consumers must not perform blocking waits or synchronous SDK `Shutdown()` from inside a `PeerConnectionObserver` or completion callback (would deadlock stopping `rocc_webrtc_sig`). Calling `TryShutdown()` (or `Shutdown()`) from a libwebrtc signaling/worker/network thread is safely rejected with `ErrorCode::InvalidState` (and logged) without destroying the factory or spawning detached threads.
- `PeerConnection::Close()` marks the peer closed, clears the observer, and performs a bounded wait (2 s) for any in-flight observer or SDP/completion/stats/diagnostics callback on another thread to finish before returning (skipped on re-entrant `Close()` from inside that peer's own callback to avoid deadlock).
- **Callbacks must not throw.** Unhandled exceptions escaping user-supplied observers, SDP/completion/stats callbacks, or media sinks are caught, logged to `stderr` (site name and `what()` only; no payload logging), and swallowed so they never unwind across C ABI or libwebrtc thread boundaries.
- `LogSink` may be invoked from multiple threads; consumer sinks must be thread-safe.

## 3. State Queries
`GetSignalingState()`, `GetIceConnectionState()`, `GetIceGatheringState()`, `GetConnectionState()`, and `IsClosed()` read cached `std::atomic` values and are lock-free and safe from any thread.
