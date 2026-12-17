#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "adapters/libwebrtc/native_bridge.h"
#include "media/media_internal.h"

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

struct PendingStatsCtx {
    std::weak_ptr<ObserverState> state;
    StatsSummaryCallback cb;
};

void HandleNativeStatsSummary(void* raw_ctx, const internal::NativeStatsSummary* stats) {
    std::unique_ptr<PendingStatsCtx> ctx(static_cast<PendingStatsCtx*>(raw_ctx));
    auto state = ctx->state.lock();
    if (!state || state->closed.load(std::memory_order_acquire) || !ctx->cb || !stats) return;
    PeerStatsSummary out;
    out.bytes_sent = stats->bytes_sent;
    out.frames_encoded = stats->frames_encoded;
    out.frames_per_second = stats->frames_per_second;
    out.frame_width = stats->frame_width;
    out.frame_height = stats->frame_height;
    out.quality_limitation_reason =
        stats->quality_limitation_reason ? stats->quality_limitation_reason : "";
    out.encoder_implementation =
        stats->encoder_implementation ? stats->encoder_implementation : "";
    out.is_hardware_encoder = stats->is_hardware_encoder;
    out.current_rtt_ms = stats->current_rtt_ms;
    out.available_outgoing_bitrate_bps = stats->available_outgoing_bitrate_bps;
    out.packets_lost = stats->packets_lost;
    out.audio_bytes_sent = stats->audio_bytes_sent;
    out.audio_packets_sent = stats->audio_packets_sent;
    out.audio_bytes_received = stats->audio_bytes_received;
    out.audio_packets_received = stats->audio_packets_received;
    ctx->cb(out);
}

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

void ReleaseObserverStateHolder(void* raw_holder) {
    delete static_cast<std::shared_ptr<ObserverState>*>(raw_holder);
}

ObserverState* UnwrapObserverState(void* raw_holder) {
    if (!raw_holder) return nullptr;
    return static_cast<std::shared_ptr<ObserverState>*>(raw_holder)->get();
}

void OnNativeSignalingState(void* user_data, int s) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<SignalingState>(s);
    state->signaling_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnSignalingStateChanged(mapped);
}

void OnNativeIceConnectionState(void* user_data, int s) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<IceConnectionState>(s);
    state->ice_connection_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnIceConnectionStateChanged(mapped);
}

void OnNativeIceGatheringState(void* user_data, int s) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<IceGatheringState>(s);
    state->ice_gathering_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnIceGatheringStateChanged(mapped);
}

void OnNativeConnectionState(void* user_data, int s) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<PeerConnectionState>(s);
    state->connection_state.store(mapped, std::memory_order_release);
    if (auto obs = state->LockObserver()) obs->OnConnectionStateChanged(mapped);
}

void OnNativeIceCandidate(void* user_data, const char* mid, int mline, const char* cand) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    if (auto obs = state->LockObserver()) {
        obs->OnIceCandidate(IceCandidate{mid ? mid : "", mline, cand ? cand : ""});
    }
}

void OnNativeRenegotiationNeeded(void* user_data) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    if (auto obs = state->LockObserver()) obs->OnRenegotiationNeeded();
}

void OnNativeTrack(void* user_data,
                   const char* track_id,
                   const char* mid,
                   int kind,
                   internal::RoccNativeTrack* track,
                   internal::RoccNativeReceiver* receiver,
                   internal::RoccNativeTransceiver* transceiver) {
    auto* state = UnwrapObserverState(user_data);
    auto obs = state ? state->LockObserver() : nullptr;
    if (!obs) {
        if (track) internal::NativeTrack_Destroy(track);
        if (receiver) internal::NativeReceiver_Destroy(receiver);
        if (transceiver) internal::NativeTransceiver_Destroy(transceiver);
        return;
    }
    RemoteTrackInfo info;
    info.track_id = track_id ? track_id : "";
    info.mid = mid ? mid : "";
    info.kind = static_cast<MediaKind>(kind);
    info.track = internal::WrapNativeTrack(track);
    info.video_track = std::dynamic_pointer_cast<VideoTrack>(info.track);
    info.audio_track = std::dynamic_pointer_cast<AudioTrack>(info.track);
    info.receiver = internal::WrapNativeReceiver(receiver);
    info.transceiver = internal::WrapNativeTransceiver(transceiver);
    obs->OnTrack(info);
}

struct TransceiverInitStorage {
    std::vector<const char*> stream_id_ptrs;
    std::vector<internal::NativeEncodingSpec> encoding_specs;
    internal::NativeTransceiverInitSpec spec;
};

TransceiverInitStorage BuildTransceiverInit(const RtpTransceiverInit& init) {
    TransceiverInitStorage storage;
    storage.stream_id_ptrs.reserve(init.stream_ids.size());
    for (const auto& s : init.stream_ids) {
        storage.stream_id_ptrs.push_back(s.c_str());
    }
    storage.encoding_specs.reserve(init.send_encodings.size());
    for (const auto& enc : init.send_encodings) {
        storage.encoding_specs.push_back(internal::ToNativeEncodingSpec(enc));
    }
    storage.spec.direction = static_cast<int>(init.direction);
    storage.spec.stream_ids =
        storage.stream_id_ptrs.empty() ? nullptr : storage.stream_id_ptrs.data();
    storage.spec.stream_id_count = storage.stream_id_ptrs.size();
    storage.spec.encodings =
        storage.encoding_specs.empty() ? nullptr : storage.encoding_specs.data();
    storage.spec.encoding_count = storage.encoding_specs.size();
    return storage;
}

template <typename NativeT, typename WrapperT, WrapperT (*WrapFn)(NativeT*)>
void CollectWrappedItem(void* ctx, NativeT* native_item) {
    if (!ctx || !native_item) return;
    static_cast<std::vector<WrapperT>*>(ctx)->push_back(WrapFn(native_item));
}

void OnNativeDcState(void* user_data, const char* label, bool is_open) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
    if (auto obs = state->LockObserver()) {
        obs->OnDataChannelStateChanged(label ? label : "", is_open);
    }
}

void OnNativeDcMessage(void* user_data, const char* label, const char* data, size_t len) {
    auto* state = UnwrapObserverState(user_data);
    if (!state) return;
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

    auto state_holder = std::make_unique<std::shared_ptr<ObserverState>>(state);

    internal::NativePcCallbacks cbs;
    cbs.user_data = state_holder.get();
    cbs.release_user_data = &ReleaseObserverStateHolder;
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
    // NativePc_Create unconditionally takes ownership of cbs.user_data (freeing via
    // release_user_data on every failure or destroy path) so we release unique_ptr ownership here.
    (void)state_holder.release();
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

Result<std::shared_ptr<RtpSender>> PeerConnection::AddTrack(
    const std::shared_ptr<MediaTrack>& track,
    const std::vector<std::string>& stream_ids) {
    if (IsClosed() || !impl_->native_pc_) {
        return Result<std::shared_ptr<RtpSender>>::Err(
            ErrorCode::InvalidState, "PeerConnection is closed");
    }
    internal::RoccNativeTrack* native_track = internal::ExtractNativeTrackBridge(track);
    if (!native_track) {
        return Result<std::shared_ptr<RtpSender>>::Err(
            ErrorCode::InvalidArgument, "MediaTrack cannot be null");
    }
    std::vector<const char*> stream_ptrs;
    stream_ptrs.reserve(stream_ids.size());
    for (const auto& sid : stream_ids) {
        stream_ptrs.push_back(sid.c_str());
    }
    int err_code = 0;
    char err_buf[512] = {0};
    auto* native_sender = internal::NativePc_AddTrack(
        impl_->native_pc_,
        native_track,
        stream_ptrs.empty() ? nullptr : stream_ptrs.data(),
        stream_ptrs.size(),
        &err_code,
        err_buf,
        sizeof(err_buf));
    if (!native_sender) {
        return Result<std::shared_ptr<RtpSender>>::Err(
            err_code == 0 ? ErrorCode::OperationFailed : static_cast<ErrorCode>(err_code),
            err_buf[0] != '\0' ? err_buf : "AddTrack failed");
    }
    return Result<std::shared_ptr<RtpSender>>::Ok(internal::WrapNativeSender(native_sender));
}

Error PeerConnection::RemoveTrack(const std::shared_ptr<RtpSender>& sender) {
    if (IsClosed() || !impl_->native_pc_) {
        return Error::Make(ErrorCode::InvalidState, "PeerConnection is closed");
    }
    if (!sender || !sender->NativeBridgeHandle()) {
        return Error::Make(ErrorCode::InvalidArgument, "RtpSender cannot be null");
    }
    char err_buf[512] = {0};
    const int code = internal::NativePc_RemoveTrack(
        impl_->native_pc_, sender->NativeBridgeHandle(), err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

Result<std::shared_ptr<RtpTransceiver>> PeerConnection::AddTransceiver(
    MediaKind kind,
    const RtpTransceiverInit& init) {
    if (IsClosed() || !impl_->native_pc_) {
        return Result<std::shared_ptr<RtpTransceiver>>::Err(
            ErrorCode::InvalidState, "PeerConnection is closed");
    }
    const auto storage = BuildTransceiverInit(init);
    int err_code = 0;
    char err_buf[512] = {0};
    auto* native_tx = internal::NativePc_AddTransceiverByKind(
        impl_->native_pc_,
        static_cast<int>(kind),
        &storage.spec,
        &err_code,
        err_buf,
        sizeof(err_buf));
    if (!native_tx) {
        return Result<std::shared_ptr<RtpTransceiver>>::Err(
            err_code == 0 ? ErrorCode::OperationFailed : static_cast<ErrorCode>(err_code),
            err_buf[0] != '\0' ? err_buf : "AddTransceiver failed");
    }
    return Result<std::shared_ptr<RtpTransceiver>>::Ok(
        internal::WrapNativeTransceiver(native_tx));
}

Result<std::shared_ptr<RtpTransceiver>> PeerConnection::AddTransceiver(
    const std::shared_ptr<MediaTrack>& track,
    const RtpTransceiverInit& init) {
    if (IsClosed() || !impl_->native_pc_) {
        return Result<std::shared_ptr<RtpTransceiver>>::Err(
            ErrorCode::InvalidState, "PeerConnection is closed");
    }
    internal::RoccNativeTrack* native_track = internal::ExtractNativeTrackBridge(track);
    if (!native_track) {
        return Result<std::shared_ptr<RtpTransceiver>>::Err(
            ErrorCode::InvalidArgument, "MediaTrack cannot be null");
    }
    const auto storage = BuildTransceiverInit(init);
    int err_code = 0;
    char err_buf[512] = {0};
    auto* native_tx = internal::NativePc_AddTransceiverByTrack(
        impl_->native_pc_,
        native_track,
        &storage.spec,
        &err_code,
        err_buf,
        sizeof(err_buf));
    if (!native_tx) {
        return Result<std::shared_ptr<RtpTransceiver>>::Err(
            err_code == 0 ? ErrorCode::OperationFailed : static_cast<ErrorCode>(err_code),
            err_buf[0] != '\0' ? err_buf : "AddTransceiver failed");
    }
    return Result<std::shared_ptr<RtpTransceiver>>::Ok(
        internal::WrapNativeTransceiver(native_tx));
}

std::vector<std::shared_ptr<RtpSender>> PeerConnection::GetSenders() const {
    std::vector<std::shared_ptr<RtpSender>> out;
    if (!IsClosed() && impl_->native_pc_) {
        internal::NativePc_ForEachSender(
            impl_->native_pc_,
            &CollectWrappedItem<internal::RoccNativeSender,
                                std::shared_ptr<RtpSender>,
                                &internal::WrapNativeSender>,
            &out);
    }
    return out;
}

std::vector<std::shared_ptr<RtpReceiver>> PeerConnection::GetReceivers() const {
    std::vector<std::shared_ptr<RtpReceiver>> out;
    if (!IsClosed() && impl_->native_pc_) {
        internal::NativePc_ForEachReceiver(
            impl_->native_pc_,
            &CollectWrappedItem<internal::RoccNativeReceiver,
                                std::shared_ptr<RtpReceiver>,
                                &internal::WrapNativeReceiver>,
            &out);
    }
    return out;
}

std::vector<std::shared_ptr<RtpTransceiver>> PeerConnection::GetTransceivers() const {
    std::vector<std::shared_ptr<RtpTransceiver>> out;
    if (!IsClosed() && impl_->native_pc_) {
        internal::NativePc_ForEachTransceiver(
            impl_->native_pc_,
            &CollectWrappedItem<internal::RoccNativeTransceiver,
                                std::shared_ptr<RtpTransceiver>,
                                &internal::WrapNativeTransceiver>,
            &out);
    }
    return out;
}

Error PeerConnection::CreateDataChannel(const std::string& label, bool ordered) {
    return CreateDataChannel(label, DataChannelConfig{.ordered = ordered});
}

Error PeerConnection::CreateDataChannel(const std::string& label,
                                        const DataChannelConfig& config) {
    if (IsClosed() || !impl_->native_pc_) {
        return Error::Make(ErrorCode::InvalidState, "PeerConnection is closed");
    }
    char err_buf[512] = {0};
    const int code = internal::NativePc_CreateDataChannelWithConfig(
        impl_->native_pc_,
        label.c_str(),
        config.ordered,
        config.negotiated,
        config.id,
        err_buf,
        sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error PeerConnection::SendData(const std::string& label,
                                 const std::string& payload,
                                 bool binary) {
    if (IsClosed() || !impl_->native_pc_) {
        return Error::Make(ErrorCode::InvalidState, "PeerConnection is closed");
    }
    char err_buf[512] = {0};
    int code = internal::NativePc_SendData(
        impl_->native_pc_, label.c_str(), payload.data(), payload.size(), binary, err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

int64_t PeerConnection::GetDataChannelBufferedAmount(const std::string& label) const {
    if (IsClosed() || !impl_->native_pc_) {
        return -1;
    }
    return internal::NativePc_DataChannelBufferedAmount(impl_->native_pc_, label.c_str());
}

void PeerConnection::GetStatsSummary(StatsSummaryCallback callback) {
    if (IsClosed() || !impl_->native_pc_) {
        if (callback) {
            callback(PeerStatsSummary{});
        }
        return;
    }
    auto* ctx = new PendingStatsCtx{impl_->state_, std::move(callback)};
    internal::NativePc_GetStatsSummary(impl_->native_pc_, &HandleNativeStatsSummary, ctx);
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
