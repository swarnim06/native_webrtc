# Threading Model (`rocc-webrtc-sdk`)

## 1. Execution Contexts
`FactoryManager` (`native_bridge.cpp`) creates two `webrtc::Thread` instances per `WebRtcClient`:
1. **`rocc_webrtc_net` (`network_thread`)**: socket I/O, ICE connectivity checks, DTLS, SRTP, SCTP.
2. **`rocc_webrtc_sig` (`signaling_thread`)**: PeerConnection state machine, SDP offer/answer generation, `PeerConnectionObserver` notifications, and `DataChannelObserver` callbacks.

No extra SDK worker threads are created in Milestone 1.

## 2. Callback Contract
- `CreateOffer` / `CreateAnswer` (`CreateSdpCallback`), `SetLocalDescription` / `SetRemoteDescription` (`CompletionCallback`), and all `PeerConnectionObserver` callbacks execute on **`rocc_webrtc_sig`**.
- **No internal SDK mutexes are held while invoking external callbacks.**
- Consumers must not perform blocking waits or synchronous SDK `Shutdown()` from inside a `PeerConnectionObserver` or completion callback (would deadlock stopping `rocc_webrtc_sig`).
- `LogSink` may be invoked from multiple threads; consumer sinks must be thread-safe.

## 3. State Queries
`GetSignalingState()`, `GetIceConnectionState()`, `GetIceGatheringState()`, `GetConnectionState()`, and `IsClosed()` read cached `std::atomic` values and are lock-free and safe from any thread.
