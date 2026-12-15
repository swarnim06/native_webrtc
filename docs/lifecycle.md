# Lifecycle & Ownership (`rocc-webrtc-sdk`)

## 1. Ownership Hierarchy
- Consumer owns `std::unique_ptr<WebRtcClient>` via `WebRtcClient::Create(config)`.
- `WebRtcClient::CreatePeerConnection(...)` returns `Result<std::shared_ptr<PeerConnection>>` while `WebRtcClient::Impl` retains only `std::weak_ptr<PeerConnection>`.
- `PeerConnection` stores its `PeerConnectionObserver` as a `std::weak_ptr<PeerConnectionObserver>`.

## 2. Cancellation & Destruction Guarantees
1. **Observer destruction**: Dropping the application's `std::shared_ptr<PeerConnectionObserver>` immediately prevents further observer callbacks because `ObserverState::LockObserver()` fails to lock the `weak_ptr`.
2. **PeerConnection `Close()` / `~PeerConnection()`**:
   - Atomically marks `closed_ = true`.
   - Resets the observer `weak_ptr`.
   - Unregisters and closes all tracked `DataChannelInterface` instances.
   - Calls `pc_->Close()` and releases `pc_`.
   - Pending in-flight async `CreateOffer`/`Set*Description` callbacks check `closed_` and drop cleanly without invoking user callbacks.
3. **`WebRtcClient::Shutdown()`**:
   - Closes every non-expired `PeerConnection` before stopping `signaling_thread` and `network_thread` inside `NativeFactory_Destroy`.
