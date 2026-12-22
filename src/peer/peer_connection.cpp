#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "adapters/libwebrtc/native_bridge.h"
#include "common/callback_guard.h"
#include "media/media_internal.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rocc::webrtc {
namespace {

struct ObserverState;

struct ActiveCallbackNode {
    const ObserverState* state{nullptr};
    ActiveCallbackNode* prev{nullptr};
};

inline ActiveCallbackNode*& CurrentCallbackStack() noexcept {
    thread_local ActiveCallbackNode* top = nullptr;
    return top;
}

inline bool IsOnCallbackThreadFor(const ObserverState* state) noexcept {
    for (auto* node = CurrentCallbackStack(); node != nullptr; node = node->prev) {
        if (node->state == state) return true;
    }
    return false;
}

struct ObserverState {
    mutable std::mutex obs_mutex;
    std::condition_variable drain_cv;
    size_t in_flight{0};
    std::weak_ptr<PeerConnectionObserver> observer;
    std::atomic<bool> closed{false};
    std::atomic<SignalingState> signaling_state{SignalingState::Stable};
    std::atomic<IceConnectionState> ice_connection_state{IceConnectionState::New};
    std::atomic<IceGatheringState> ice_gathering_state{IceGatheringState::New};
    std::atomic<PeerConnectionState> connection_state{PeerConnectionState::New};

    void EndCallback() noexcept {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(obs_mutex);
            if (in_flight > 0) --in_flight;
            notify = (in_flight == 0);
        }
        if (notify) drain_cv.notify_all();
    }

    void WaitForCallbacksToDrain(std::chrono::milliseconds timeout) {
        if (IsOnCallbackThreadFor(this)) return;
        std::unique_lock<std::mutex> lock(obs_mutex);
        const bool drained =
            drain_cv.wait_for(lock, timeout, [this] { return in_flight == 0; });
        if (!drained) {
            std::fprintf(stderr,
                         "[rocc-webrtc][WARN] PeerConnection::Close() timed out waiting for %zu "
                         "in-flight callback(s) to finish\n",
                         in_flight);
        }
    }
};

class ScopedCallbackGuard {
public:
    explicit ScopedCallbackGuard(std::shared_ptr<ObserverState> state)
        : state_(std::move(state)) {
        if (!state_) return;
        {
            std::lock_guard<std::mutex> lock(state_->obs_mutex);
            if (state_->closed.load(std::memory_order_relaxed)) return;
            ++state_->in_flight;
        }
        active_ = true;
        node_.state = state_.get();
        node_.prev = CurrentCallbackStack();
        CurrentCallbackStack() = &node_;
    }

    ScopedCallbackGuard(const ScopedCallbackGuard&) = delete;
    ScopedCallbackGuard& operator=(const ScopedCallbackGuard&) = delete;

    ~ScopedCallbackGuard() {
        if (active_) {
            CurrentCallbackStack() = node_.prev;
            state_->EndCallback();
        }
    }

    explicit operator bool() const noexcept { return active_; }

private:
    std::shared_ptr<ObserverState> state_;
    ActiveCallbackNode node_{};
    bool active_{false};
};

class ScopedObserverLease {
public:
    explicit ScopedObserverLease(std::shared_ptr<ObserverState> state)
        : state_(std::move(state)) {
        if (!state_) return;
        {
            std::lock_guard<std::mutex> lock(state_->obs_mutex);
            if (state_->closed.load(std::memory_order_relaxed)) return;
            observer_ = state_->observer.lock();
            if (!observer_) return;
            ++state_->in_flight;
        }
        active_ = true;
        node_.state = state_.get();
        node_.prev = CurrentCallbackStack();
        CurrentCallbackStack() = &node_;
    }

    ScopedObserverLease(const ScopedObserverLease&) = delete;
    ScopedObserverLease& operator=(const ScopedObserverLease&) = delete;

    ~ScopedObserverLease() {
        observer_.reset();
        if (active_) {
            CurrentCallbackStack() = node_.prev;
            state_->EndCallback();
        }
    }

    PeerConnectionObserver* operator->() const noexcept { return observer_.get(); }
    explicit operator bool() const noexcept { return active_; }

private:
    std::shared_ptr<ObserverState> state_;
    std::shared_ptr<PeerConnectionObserver> observer_;
    ActiveCallbackNode node_{};
    bool active_{false};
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

struct PendingDiagnosticsCtx {
    std::weak_ptr<ObserverState> state;
    DiagnosticsCallback cb;
};

void HandleNativeStatsSummary(void* raw_ctx, const internal::NativeStatsSummary* stats) {
    std::unique_ptr<PendingStatsCtx> ctx(static_cast<PendingStatsCtx*>(raw_ctx));
    if (!ctx || !ctx->cb) return;
    ScopedCallbackGuard guard(ctx->state.lock());
    if (!guard) return;
    PeerStatsSummary out;
    if (stats) {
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
    }
    internal::InvokeUserCallback("StatsSummaryCallback", [&] { ctx->cb(out); });
}

void HandleNativeDiagnostics(void* raw_ctx, const internal::NativeDiagnosticsSnapshot* snap) {
    std::unique_ptr<PendingDiagnosticsCtx> ctx(static_cast<PendingDiagnosticsCtx*>(raw_ctx));
    if (!ctx || !ctx->cb) return;
    ScopedCallbackGuard guard(ctx->state.lock());
    if (!guard) return;
    DiagnosticsSnapshot out;
    if (snap) {
        out.timestamp_us = snap->timestamp_us;
        out.outbound_video.reserve(snap->outbound_video_count);
        for (size_t i = 0; i < snap->outbound_video_count; ++i) {
            const auto& s = snap->outbound_video[i];
            OutboundVideoTrackStats item;
            item.track_id = s.track_id ? s.track_id : "";
            item.mid = s.mid ? s.mid : "";
            item.ssrc = s.ssrc;
            item.bytes_sent = s.bytes_sent;
            item.packets_sent = s.packets_sent;
            item.frames_encoded = s.frames_encoded;
            item.frames_per_second = s.frames_per_second;
            item.frame_width = s.frame_width;
            item.frame_height = s.frame_height;
            item.encoder_implementation = s.encoder_implementation ? s.encoder_implementation : "";
            item.is_hardware_encoder = s.is_hardware_encoder;
            item.codec_name = s.codec_name ? s.codec_name : "";
            item.quality_limitation_reason =
                s.quality_limitation_reason ? s.quality_limitation_reason : "";
            item.packets_lost = s.packets_lost;
            item.target_bitrate_bps = s.target_bitrate_bps;
            item.total_encode_time_sec = s.total_encode_time_sec;
            out.outbound_video.push_back(std::move(item));
        }
        out.inbound_video.reserve(snap->inbound_video_count);
        for (size_t i = 0; i < snap->inbound_video_count; ++i) {
            const auto& s = snap->inbound_video[i];
            InboundVideoTrackStats item;
            item.track_id = s.track_id ? s.track_id : "";
            item.mid = s.mid ? s.mid : "";
            item.ssrc = s.ssrc;
            item.bytes_received = s.bytes_received;
            item.packets_received = s.packets_received;
            item.packets_lost = s.packets_lost;
            item.frames_decoded = s.frames_decoded;
            item.frames_dropped = s.frames_dropped;
            item.frames_per_second = s.frames_per_second;
            item.frame_width = s.frame_width;
            item.frame_height = s.frame_height;
            item.jitter_ms = s.jitter_ms;
            item.freeze_count = s.freeze_count;
            item.total_freezes_duration_sec = s.total_freezes_duration_sec;
            item.total_decode_time_sec = s.total_decode_time_sec;
            item.decoder_implementation = s.decoder_implementation ? s.decoder_implementation : "";
            item.codec_name = s.codec_name ? s.codec_name : "";
            out.inbound_video.push_back(std::move(item));
        }
        out.audio.bytes_sent = snap->audio_bytes_sent;
        out.audio.packets_sent = snap->audio_packets_sent;
        out.audio.bytes_received = snap->audio_bytes_received;
        out.audio.packets_received = snap->audio_packets_received;
        out.audio.packets_lost = snap->audio_packets_lost;
        out.audio.jitter_ms = snap->audio_jitter_ms;
        out.audio.input_audio_level = snap->input_audio_level;
        out.audio.output_audio_level = snap->output_audio_level;

        out.transport.local_candidate_type = static_cast<IceCandidateType>(snap->local_candidate_type);
        out.transport.remote_candidate_type = static_cast<IceCandidateType>(snap->remote_candidate_type);
        out.transport.local_protocol = snap->local_protocol ? snap->local_protocol : "";
        out.transport.current_rtt_ms = snap->current_rtt_ms;
        out.transport.available_outgoing_bitrate_bps = snap->available_outgoing_bitrate_bps;
        out.transport.total_bytes_sent = snap->total_bytes_sent;
        out.transport.total_bytes_received = snap->total_bytes_received;

        out.data_channels.reserve(snap->data_channel_count);
        for (size_t i = 0; i < snap->data_channel_count; ++i) {
            const auto& d = snap->data_channels[i];
            DataChannelStatsEntry entry;
            entry.label = d.label ? d.label : "";
            entry.id = d.id;
            entry.state = static_cast<DataChannelState>(d.state);
            entry.messages_sent = d.messages_sent;
            entry.bytes_sent = d.bytes_sent;
            entry.messages_received = d.messages_received;
            entry.bytes_received = d.bytes_received;
            out.data_channels.push_back(std::move(entry));
        }
    }
    internal::InvokeUserCallback("DiagnosticsCallback", [&] { ctx->cb(out); });
}

void HandleNativeSdpResult(void* raw_ctx,
                           bool ok,
                           int err_code,
                           const char* err_msg,
                           int sdp_type,
                           const char* sdp) {
    std::unique_ptr<PendingSdpCtx> ctx(static_cast<PendingSdpCtx*>(raw_ctx));
    if (!ctx || !ctx->cb) return;
    ScopedCallbackGuard guard(ctx->state.lock());
    if (!guard) return;
    if (ok) {
        SessionDescription desc{static_cast<SdpType>(sdp_type), sdp ? sdp : ""};
        internal::InvokeUserCallback("CreateSdpCallback", [&] {
            ctx->cb(Result<SessionDescription>::Ok(std::move(desc)));
        });
    } else {
        auto err = Result<SessionDescription>::Err(
            static_cast<ErrorCode>(err_code), err_msg ? err_msg : "Operation failed");
        internal::InvokeUserCallback("CreateSdpCallback", [&] { ctx->cb(std::move(err)); });
    }
}

void HandleNativeCompletion(void* raw_ctx, int err_code, const char* err_msg) {
    std::unique_ptr<PendingCompletionCtx> ctx(static_cast<PendingCompletionCtx*>(raw_ctx));
    if (!ctx || !ctx->cb) return;
    ScopedCallbackGuard guard(ctx->state.lock());
    if (!guard) return;
    Error err = err_code == 0 ? Error::Ok()
                              : Error::Make(static_cast<ErrorCode>(err_code),
                                            err_msg ? err_msg : "Operation failed");
    internal::InvokeUserCallback("CompletionCallback", [&] { ctx->cb(std::move(err)); });
}

void ReleaseObserverStateHolder(void* raw_holder) {
    delete static_cast<std::shared_ptr<ObserverState>*>(raw_holder);
}

std::shared_ptr<ObserverState> CopyObserverState(void* raw_holder) {
    if (!raw_holder) return nullptr;
    return *static_cast<std::shared_ptr<ObserverState>*>(raw_holder);
}

void OnNativeSignalingState(void* user_data, int s) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<SignalingState>(s);
    state->signaling_state.store(mapped, std::memory_order_release);
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnSignalingStateChanged", [&] {
            obs->OnSignalingStateChanged(mapped);
        });
    }
}

void OnNativeIceConnectionState(void* user_data, int s) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<IceConnectionState>(s);
    state->ice_connection_state.store(mapped, std::memory_order_release);
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnIceConnectionStateChanged", [&] {
            obs->OnIceConnectionStateChanged(mapped);
        });
    }
}

void OnNativeIceGatheringState(void* user_data, int s) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<IceGatheringState>(s);
    state->ice_gathering_state.store(mapped, std::memory_order_release);
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnIceGatheringStateChanged", [&] {
            obs->OnIceGatheringStateChanged(mapped);
        });
    }
}

void OnNativeConnectionState(void* user_data, int s) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    const auto mapped = static_cast<PeerConnectionState>(s);
    state->connection_state.store(mapped, std::memory_order_release);
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnConnectionStateChanged", [&] {
            obs->OnConnectionStateChanged(mapped);
        });
    }
}

void OnNativeIceCandidate(void* user_data, const char* mid, int mline, const char* cand) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        IceCandidate candidate{mid ? mid : "", mline, cand ? cand : ""};
        internal::InvokeUserCallback("OnIceCandidate", [&] { obs->OnIceCandidate(candidate); });
    }
}

void OnNativeIceCandidateError(void* user_data,
                               const char* address,
                               int port,
                               const char* url,
                               int error_code,
                               const char* error_text) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnIceCandidateError", [&] {
            obs->OnIceCandidateError(address ? address : "",
                                     port,
                                     url ? url : "",
                                     error_code,
                                     error_text ? error_text : "");
        });
    }
}

void OnNativeRenegotiationNeeded(void* user_data) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnRenegotiationNeeded", [&] {
            obs->OnRenegotiationNeeded();
        });
    }
}

void OnNativeTrack(void* user_data,
                   const char* track_id,
                   const char* mid,
                   int kind,
                   internal::RoccNativeTrack* track,
                   internal::RoccNativeReceiver* receiver,
                   internal::RoccNativeTransceiver* transceiver) {
    auto state = CopyObserverState(user_data);
    ScopedObserverLease obs{state};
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
    internal::InvokeUserCallback("OnTrack", [&] { obs->OnTrack(info); });
}

void OnNativeRemoveTrack(void* user_data, internal::RoccNativeReceiver* receiver) {
    auto state = CopyObserverState(user_data);
    ScopedObserverLease obs{state};
    if (!obs) {
        if (receiver) internal::NativeReceiver_Destroy(receiver);
        return;
    }
    auto wrapped = internal::WrapNativeReceiver(receiver);
    internal::InvokeUserCallback("OnRemoveTrack", [&] { obs->OnRemoveTrack(wrapped); });
}

struct PcConfigStorage {
    std::vector<std::vector<const char*>> url_ptrs;
    std::vector<internal::NativeIceServerSpec> server_specs;
    internal::NativePcConfig native_cfg;
};

PcConfigStorage BuildNativePcConfigStorage(const PeerConnectionConfig& config) {
    PcConfigStorage out;
    out.url_ptrs.resize(config.ice_servers.size());
    out.server_specs.resize(config.ice_servers.size());
    for (size_t i = 0; i < config.ice_servers.size(); ++i) {
        for (const auto& u : config.ice_servers[i].urls) {
            out.url_ptrs[i].push_back(u.c_str());
        }
        out.server_specs[i].urls =
            out.url_ptrs[i].empty() ? nullptr : out.url_ptrs[i].data();
        out.server_specs[i].url_count = out.url_ptrs[i].size();
        out.server_specs[i].username = config.ice_servers[i].username.c_str();
        out.server_specs[i].credential = config.ice_servers[i].credential.c_str();
    }
    out.native_cfg.servers =
        out.server_specs.empty() ? nullptr : out.server_specs.data();
    out.native_cfg.server_count = out.server_specs.size();
    out.native_cfg.ice_transport_policy =
        static_cast<int>(config.network.ice_transport_policy);
    out.native_cfg.bundle_policy = static_cast<int>(config.network.bundle_policy);
    out.native_cfg.rtcp_mux_policy = static_cast<int>(config.network.rtcp_mux_policy);
    out.native_cfg.ice_candidate_pool_size = config.network.ice_candidate_pool_size;
    out.native_cfg.continual_gathering_policy =
        static_cast<int>(config.network.continual_gathering_policy);
    out.native_cfg.ice_connection_receiving_timeout_ms =
        config.network.ice_connection_receiving_timeout_ms;
    out.native_cfg.ice_backup_candidate_pair_ping_interval_ms =
        config.network.ice_backup_candidate_pair_ping_interval_ms;
    out.native_cfg.ice_check_min_interval_ms = config.network.ice_check_min_interval_ms;
    out.native_cfg.disable_ipv6_on_wifi = config.network.disable_ipv6_on_wifi;
    return out;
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

void OnNativeDataChannel(void* user_data, internal::RoccNativeDataChannel* channel) {
    auto state = CopyObserverState(user_data);
    ScopedObserverLease obs{state};
    if (!obs) {
        if (channel) internal::NativeDataChannel_Destroy(channel);
        return;
    }
    auto wrapped = internal::WrapNativeDataChannel(channel);
    internal::InvokeUserCallback("OnDataChannel", [&] { obs->OnDataChannel(wrapped); });
}

void OnNativeDcState(void* user_data, const char* label, bool is_open) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnDataChannelStateChanged", [&] {
            obs->OnDataChannelStateChanged(label ? label : "", is_open);
        });
    }
}

void OnNativeDcMessage(void* user_data, const char* label, const char* data, size_t len) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnDataChannelMessage", [&] {
            obs->OnDataChannelMessage(label ? label : "", std::string(data ? data : "", len));
        });
    }
}

void OnNativeDcData(void* user_data,
                    int channel_id,
                    const char* label,
                    const uint8_t* data,
                    size_t len,
                    bool binary) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnDataChannelData", [&] {
            std::vector<uint8_t> payload;
            if (data && len > 0) {
                payload.assign(data, data + len);
            }
            obs->OnDataChannelData(channel_id, label ? label : "", payload, binary);
        });
    }
}

void OnNativeDcBufferedAmount(void* user_data,
                              int channel_id,
                              const char* label,
                              uint64_t previous_amount) {
    auto state = CopyObserverState(user_data);
    if (!state) return;
    if (ScopedObserverLease obs{state}) {
        internal::InvokeUserCallback("OnDataChannelBufferedAmountChanged", [&] {
            obs->OnDataChannelBufferedAmountChanged(
                channel_id, label ? label : "", previous_amount);
        });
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
        {
            std::lock_guard<std::mutex> lock(state_->obs_mutex);
            state_->closed.store(true, std::memory_order_release);
            state_->observer.reset();
        }
        state_->WaitForCallbacksToDrain(std::chrono::seconds(2));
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
    cbs.on_ice_candidate_error = &OnNativeIceCandidateError;
    cbs.on_renegotiation_needed = &OnNativeRenegotiationNeeded;
    cbs.on_track = &OnNativeTrack;
    cbs.on_remove_track = &OnNativeRemoveTrack;
    cbs.on_data_channel = &OnNativeDataChannel;
    cbs.on_dc_state = &OnNativeDcState;
    cbs.on_dc_message = &OnNativeDcMessage;
    cbs.on_dc_data = &OnNativeDcData;
    cbs.on_dc_buffered_amount = &OnNativeDcBufferedAmount;

    const PcConfigStorage cfg_storage = BuildNativePcConfigStorage(config);

    int err_code = 0;
    char err_buf[512] = {0};
    // NativePc_Create unconditionally takes ownership of cbs.user_data (freeing via
    // release_user_data on every failure or destroy path) so we release unique_ptr ownership here.
    (void)state_holder.release();
    internal::RoccNativePc* native_pc = internal::NativePc_Create(
        factory, &cfg_storage.native_cfg, &cbs, &err_code, err_buf, sizeof(err_buf));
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

Error PeerConnection::SetConfiguration(const PeerConnectionConfig& config) {
    if (IsClosed() || !impl_->native_pc_) {
        return Error::Make(ErrorCode::InvalidState, "PeerConnection is closed");
    }
    const PcConfigStorage cfg_storage = BuildNativePcConfigStorage(config);
    char err_buf[512] = {0};
    const int code = internal::NativePc_SetConfiguration(
        impl_->native_pc_, &cfg_storage.native_cfg, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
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
    if (!sender) {
        return Error::Make(ErrorCode::InvalidArgument, "RtpSender cannot be null");
    }
    auto* native_sender = internal::NativeHandleAccess::Sender(*sender);
    if (!native_sender) {
        return Error::Make(ErrorCode::InvalidArgument, "RtpSender cannot be null");
    }
    char err_buf[512] = {0};
    const int code = internal::NativePc_RemoveTrack(
        impl_->native_pc_, native_sender, err_buf, sizeof(err_buf));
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

Result<std::shared_ptr<DataChannel>> PeerConnection::OpenDataChannel(
    const std::string& label,
    const DataChannelConfig& config) {
    if (IsClosed() || !impl_->native_pc_) {
        return Result<std::shared_ptr<DataChannel>>::Err(
            ErrorCode::InvalidState, "PeerConnection is closed");
    }
    int err_code = 0;
    char err_buf[512] = {0};
    auto* native_dc = internal::NativePc_OpenDataChannel(
        impl_->native_pc_,
        label.c_str(),
        config.ordered,
        config.negotiated,
        config.id,
        config.max_retransmits.value_or(0),
        config.max_retransmits.has_value(),
        config.max_packet_life_time_ms.value_or(0),
        config.max_packet_life_time_ms.has_value(),
        config.protocol.c_str(),
        &err_code,
        err_buf,
        sizeof(err_buf));
    if (!native_dc) {
        return Result<std::shared_ptr<DataChannel>>::Err(
            err_code == 0 ? ErrorCode::OperationFailed : static_cast<ErrorCode>(err_code),
            err_buf[0] != '\0' ? err_buf : "OpenDataChannel failed");
    }
    return Result<std::shared_ptr<DataChannel>>::Ok(
        internal::WrapNativeDataChannel(native_dc));
}

Error PeerConnection::CreateDataChannel(const std::string& label, bool ordered) {
    DataChannelConfig cfg;
    cfg.ordered = ordered;
    return CreateDataChannel(label, cfg);
}

Error PeerConnection::CreateDataChannel(const std::string& label,
                                        const DataChannelConfig& config) {
    auto res = OpenDataChannel(label, config);
    return res.ok() ? Error::Ok() : res.error();
}

std::vector<std::shared_ptr<DataChannel>> PeerConnection::GetDataChannels() const {
    std::vector<std::shared_ptr<DataChannel>> out;
    if (!IsClosed() && impl_->native_pc_) {
        internal::NativePc_ForEachDataChannel(
            impl_->native_pc_,
            &CollectWrappedItem<internal::RoccNativeDataChannel,
                                std::shared_ptr<DataChannel>,
                                &internal::WrapNativeDataChannel>,
            &out);
    }
    return out;
}

Error PeerConnection::CloseDataChannel(const std::string& label) {
    if (IsClosed() || !impl_->native_pc_) {
        return Error::Make(ErrorCode::InvalidState, "PeerConnection is closed");
    }
    char err_buf[512] = {0};
    const int code = internal::NativePc_CloseDataChannel(
        impl_->native_pc_, label.c_str(), err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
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

void PeerConnection::GetDiagnostics(DiagnosticsCallback callback) {
    if (IsClosed() || !impl_->native_pc_) {
        if (callback) {
            callback(DiagnosticsSnapshot{});
        }
        return;
    }
    auto* ctx = new PendingDiagnosticsCtx{impl_->state_, std::move(callback)};
    internal::NativePc_GetDiagnostics(impl_->native_pc_, &HandleNativeDiagnostics, ctx);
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

namespace internal {

RoccNativePc* NativeHandleAccess::Peer(const PeerConnection& pc) noexcept {
    return pc.impl_ ? pc.impl_->native_pc_ : nullptr;
}

}  // namespace internal

}  // namespace rocc::webrtc
