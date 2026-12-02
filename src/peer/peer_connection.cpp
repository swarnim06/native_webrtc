#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "adapters/libwebrtc/native_bridge.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rocc::webrtc {
namespace {

struct ObserverState {
    mutable std::mutex obs_mutex;
    std::weak_ptr<PeerConnectionObserver> observer;
    std::atomic<bool> closed{false};
    std::atomic<SignalingState> signaling_state{SignalingState::Stable};
    std::atomic<IceConnectionState> ice_connection_state{IceConnectionState::New};
    std::atomic<IceGatheringState> ice_gathering_state{IceGatheringState::New};
    std::atomic<PeerConnectionState> connection_state{PeerConnectionState::New};

    std::shared_ptr<PeerConnectionObserver> LockObserver() const {
        if (closed.load(std::memory_order_acquire)) return nullptr;
        std::lock_guard<std::mutex> lock(obs_mutex);
        if (closed.load(std::memory_order_relaxed)) return nullptr;
        return observer.lock();
    }
};

struct PendingSdpCtx {
    std::weak_ptr<ObserverState> state;
    CreateSdpCallback cb;
};

struct PendingCompletionCtx {
    std::weak_ptr<ObserverState> state;
    CompletionCallback cb;
};

void HandleNativeSdpResult(void* raw_ctx,
                           bool ok,
                           int err_code,
                           const char* err_msg,
                           int sdp_type,
                           const char* sdp) {
    std::unique_ptr<PendingSdpCtx> ctx(static_cast<PendingSdpCtx*>(raw_ctx));
    auto state = ctx->state.lock();
    if (!state || state->closed.load(std::memory_order_acquire) || !ctx->cb) return;
    if (ok) {
        ctx->cb(Result<SessionDescription>::Ok(
            SessionDescription{static_cast<SdpType>(sdp_type), sdp ? sdp : ""}));
    } else {
        ctx->cb(Result<SessionDescription>::Err(
            static_cast<ErrorCode>(err_code), err_msg ? err_msg : "Operation failed"));
    }
}

void HandleNativeCompletion(void* raw_ctx, int err_code, const char* err_msg) {
    std::unique_ptr<PendingCompletionCtx> ctx(static_cast<PendingCompletionCtx*>(raw_ctx));
    auto state = ctx->state.lock();
    if (!state || state->closed.load(std::memory_order_acquire) || !ctx->cb) return;
    ctx->cb(err_code == 0 ? Error::Ok()
                          : Error::Make(static_cast<ErrorCode>(err_code),
                                        err_msg ? err_msg : "Operation failed"));
}

void OnNativeSignalingState(void* user_data, int s) {
    auto* state = static_cast<ObserverState*>(user_data);
    const auto mapped = static_cast<SignalingState>(s);
    state->signaling_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnSignalingStateChanged(mapped);
}

void OnNativeIceConnectionState(void* user_data, int s) {
    auto* state = static_cast<ObserverState*>(user_data);
    const auto mapped = static_cast<IceConnectionState>(s);
    state->ice_connection_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnIceConnectionStateChanged(mapped);
}

void OnNativeIceGatheringState(void* user_data, int s) {
    auto* state = static_cast<ObserverState*>(user_data);
    const auto mapped = static_cast<IceGatheringState>(s);
    state->ice_gathering_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnIceGatheringStateChanged(mapped);
}

void OnNativeConnectionState(void* user_data, int s) {
    auto* state = static_cast<ObserverState*>(user_data);
    const auto mapped = static_cast<PeerConnectionState>(s);
    state->connection_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnConnectionStateChanged(mapped);
}

void OnNativeIceCandidate(void* user_data, const char* mid, int mline, const char* cand) {
    auto* state = static_cast<ObserverState*>(user_data);
    if (auto obs = state->LockObserver()) {
        obs->OnIceCandidate(IceCandidate{mid ? mid : "", mline, cand ? cand : ""});
    }
}

void OnNativeRenegotiationNeeded(void* user_data) {
    auto* state = static_cast<ObserverState*>(user_data);
    if (auto obs = state->LockObserver()) obs->OnRenegotiationNeeded();
}

void OnNativeTrack(void* user_data, const char* track_id, const char* mid, int kind) {
    auto* state = static_cast<ObserverState*>(user_data);
    if (auto obs = state->LockObserver()) {
        obs->OnTrack(RemoteTrackInfo{track_id ? track_id : "", mid ? mid : "", static_cast<MediaKind>(kind)});
    }
}

void OnNativeDcState(void* user_data, const char* label, bool is_open) {
    auto* state = static_cast<ObserverState*>(user_data);
    if (auto obs = state->LockObserver()) {
        obs->OnDataChannelStateChanged(label ? label : "", is_open);
    }
}

void OnNativeDcMessage(void* user_data, const char* label, const char* data, size_t len) {
    auto* state = static_cast<ObserverState*>(user_data);
    if (auto obs = state->LockObserver()) {
        obs->OnDataChannelMessage(label ? label : "", std::string(data ? data : "", len));
    }
}

}  // namespace

class PeerConnection::Impl {
public:
    Impl(std::shared_ptr<ObserverState> state, internal::RoccNativePc* native_pc)
        : state_(std::move(state)), native_pc_(native_pc) {}

    ~Impl() {
        Close();
        if (native_pc_) {
            internal::NativePc_Destroy(native_pc_);
            native_pc_ = nullptr;
        }
    }

    void Close() {
        state_->closed.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_->obs_mutex);
            state_->observer.reset();
        }
        state_->signaling_state.store(SignalingState::Closed, std::memory_order_release);
        state_->ice_connection_state.store(IceConnectionState::Closed, std::memory_order_release);
        state_->connection_state.store(PeerConnectionState::Closed, std::memory_order_release);
        if (native_pc_) {
            internal::NativePc_Close(native_pc_);
        }
    }

    std::shared_ptr<ObserverState> state_;
    internal::RoccNativePc* native_pc_{nullptr};
};

Result<std::shared_ptr<PeerConnection>> CreatePeerConnectionInstance(
    internal::RoccNativeFactory* factory,
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer) {
    auto state = std::make_shared<ObserverState>();
    state->observer = observer;

    internal::NativePcCallbacks cbs;
    cbs.user_data = state.get();
    cbs.on_signaling_state = &OnNativeSignalingState;
    cbs.on_ice_connection_state = &OnNativeIceConnectionState;
    cbs.on_ice_gathering_state = &OnNativeIceGatheringState;
    cbs.on_connection_state = &OnNativeConnectionState;
    cbs.on_ice_candidate = &OnNativeIceCandidate;
    cbs.on_renegotiation_needed = &OnNativeRenegotiationNeeded;
    cbs.on_track = &OnNativeTrack;
    cbs.on_dc_state = &OnNativeDcState;
    cbs.on_dc_message = &OnNativeDcMessage;

    std::vector<std::vector<const char*>> url_ptrs(config.ice_servers.size());
    std::vector<internal::NativeIceServerSpec> server_specs(config.ice_servers.size());
    for (size_t i = 0; i < config.ice_servers.size(); ++i) {
        for (const auto& u : config.ice_servers[i].urls) {
            url_ptrs[i].push_back(u.c_str());
        }
        server_specs[i].urls = url_ptrs[i].empty() ? nullptr : url_ptrs[i].data();
        server_specs[i].url_count = url_ptrs[i].size();
        server_specs[i].username = config.ice_servers[i].username.c_str();
        server_specs[i].credential = config.ice_servers[i].credential.c_str();
    }

    internal::NativePcConfig native_cfg;
    native_cfg.servers = server_specs.empty() ? nullptr : server_specs.data();
    native_cfg.server_count = server_specs.size();
    native_cfg.ice_transport_policy = static_cast<int>(config.network.ice_transport_policy);
    native_cfg.bundle_policy = static_cast<int>(config.network.bundle_policy);
    native_cfg.rtcp_mux_policy = static_cast<int>(config.network.rtcp_mux_policy);
    native_cfg.ice_candidate_pool_size = config.network.ice_candidate_pool_size;

    int err_code = 0;
    char err_buf[512] = {0};
    internal::RoccNativePc* native_pc =
        internal::NativePc_Create(factory, &native_cfg, &cbs, &err_code, err_buf, sizeof(err_buf));
    if (!native_pc) {
        return Result<std::shared_ptr<PeerConnection>>::Err(
            static_cast<ErrorCode>(err_code ? err_code : static_cast<int>(ErrorCode::OperationFailed)),
            err_buf);
    }

    return Result<std::shared_ptr<PeerConnection>>::Ok(
        std::make_shared<PeerConnection>(
            std::make_unique<PeerConnection::Impl>(std::move(state), native_pc)));
}

PeerConnection::PeerConnection(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

PeerConnection::~PeerConnection() = default;

void PeerConnection::SetObserver(std::shared_ptr<PeerConnectionObserver> observer) {
    std::lock_guard<std::mutex> lock(impl_->state_->obs_mutex);
    if (!impl_->state_->closed.load(std::memory_order_acquire)) {
        impl_->state_->observer = std::move(observer);
    }
}

void PeerConnection::ClearObserver() {
    std::lock_guard<std::mutex> lock(impl_->state_->obs_mutex);
    impl_->state_->observer.reset();
}

void PeerConnection::CreateOffer(CreateSdpCallback callback, bool ice_restart) {
    if (IsClosed()) {
        if (callback) {
            callback(Result<SessionDescription>::Err(ErrorCode::InvalidState,
                                                     "PeerConnection is closed"));
        }
        return;
    }
    auto* ctx = new PendingSdpCtx{impl_->state_, std::move(callback)};
    internal::NativePc_CreateOffer(impl_->native_pc_, ice_restart, &HandleNativeSdpResult, ctx);
}

void PeerConnection::CreateAnswer(CreateSdpCallback callback) {
    if (IsClosed()) {
        if (callback) {
            callback(Result<SessionDescription>::Err(ErrorCode::InvalidState,
                                                     "PeerConnection is closed"));
        }
        return;
    }
    auto* ctx = new PendingSdpCtx{impl_->state_, std::move(callback)};
    internal::NativePc_CreateAnswer(impl_->native_pc_, &HandleNativeSdpResult, ctx);
}

void PeerConnection::SetLocalDescription(const SessionDescription& description,
                                         CompletionCallback callback) {
    if (IsClosed()) {
        if (callback) callback(Error::Make(ErrorCode::InvalidState, "PeerConnection is closed"));
        return;
    }
    auto* ctx = new PendingCompletionCtx{impl_->state_, std::move(callback)};
    internal::NativePc_SetLocalDescription(
        impl_->native_pc_, static_cast<int>(description.type), description.sdp.c_str(),
        &HandleNativeCompletion, ctx);
}

void PeerConnection::SetRemoteDescription(const SessionDescription& description,
                                          CompletionCallback callback) {
    if (IsClosed()) {
        if (callback) callback(Error::Make(ErrorCode::InvalidState, "PeerConnection is closed"));
        return;
    }
    auto* ctx = new PendingCompletionCtx{impl_->state_, std::move(callback)};
    internal::NativePc_SetRemoteDescription(
        impl_->native_pc_, static_cast<int>(description.type), description.sdp.c_str(),
        &HandleNativeCompletion, ctx);
}

Error PeerConnection::AddIceCandidate(const IceCandidate& candidate) {
    char err_buf[512] = {0};
    int code = internal::NativePc_AddIceCandidate(
        impl_->native_pc_, candidate.sdp_mid.c_str(), candidate.sdp_mline_index,
        candidate.candidate.c_str(), err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error PeerConnection::RestartIce() {
    char err_buf[512] = {0};
    int code = internal::NativePc_RestartIce(impl_->native_pc_, err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error PeerConnection::CreateDataChannel(const std::string& label, bool ordered) {
    char err_buf[512] = {0};
    int code = internal::NativePc_CreateDataChannel(
        impl_->native_pc_, label.c_str(), ordered, err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error PeerConnection::SendData(const std::string& label, const std::string& payload) {
    char err_buf[512] = {0};
    int code = internal::NativePc_SendData(
        impl_->native_pc_, label.c_str(), payload.data(), payload.size(), err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

void PeerConnection::Close() {
    impl_->Close();
}

SignalingState PeerConnection::GetSignalingState() const noexcept {
    return impl_->state_->signaling_state.load(std::memory_order_acquire);
}

IceConnectionState PeerConnection::GetIceConnectionState() const noexcept {
    return impl_->state_->ice_connection_state.load(std::memory_order_acquire);
}

IceGatheringState PeerConnection::GetIceGatheringState() const noexcept {
    return impl_->state_->ice_gathering_state.load(std::memory_order_acquire);
}

PeerConnectionState PeerConnection::GetConnectionState() const noexcept {
    return impl_->state_->connection_state.load(std::memory_order_acquire);
}

bool PeerConnection::IsClosed() const noexcept {
    return impl_->state_->closed.load(std::memory_order_acquire);
}

::webrtc::PeerConnectionInterface* PeerConnection::NativeHandle() const noexcept {
    return internal::NativePc_Raw(impl_->native_pc_);
}

}  // namespace rocc::webrtc
