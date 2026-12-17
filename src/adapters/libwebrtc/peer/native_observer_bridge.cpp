#include "adapters/libwebrtc/peer/native_observer_bridge.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "signaling/sdp_ice_utils.h"

#include "api/media_stream_interface.h"
#include "api/rtp_receiver_interface.h"
#include "api/rtp_transceiver_interface.h"

#include <algorithm>
#include <utility>

namespace rocc::webrtc::internal {
namespace {

int MapDataChannelState(::webrtc::DataChannelInterface::DataState s) {
    switch (s) {
        case ::webrtc::DataChannelInterface::DataState::kConnecting:
            return 0;
        case ::webrtc::DataChannelInterface::DataState::kOpen:
            return 1;
        case ::webrtc::DataChannelInterface::DataState::kClosing:
            return 2;
        case ::webrtc::DataChannelInterface::DataState::kClosed:
            return 3;
    }
    return 3;
}

void ReleaseDcResource(void* raw) {
    auto* handle = static_cast<RoccNativeDataChannel*>(raw);
    if (!handle) return;
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> dc;
    std::shared_ptr<NativeDcSharedState> state;
    uint64_t lid = 0;
    {
        std::lock_guard<std::mutex> lock(handle->mutex);
        dc = std::move(handle->dc);
        state = std::move(handle->state);
        lid = handle->listener_id;
        handle->listener_id = 0;
    }
    if (state && lid != 0) {
        state->UpsertListener(&lid, nullptr);
    }
}

int MapSignalingState(::webrtc::PeerConnectionInterface::SignalingState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kStable:
            return static_cast<int>(NativeSignalingState::Stable);
        case ::webrtc::PeerConnectionInterface::kHaveLocalOffer:
            return static_cast<int>(NativeSignalingState::HaveLocalOffer);
        case ::webrtc::PeerConnectionInterface::kHaveLocalPrAnswer:
            return static_cast<int>(NativeSignalingState::HaveLocalPrAnswer);
        case ::webrtc::PeerConnectionInterface::kHaveRemoteOffer:
            return static_cast<int>(NativeSignalingState::HaveRemoteOffer);
        case ::webrtc::PeerConnectionInterface::kHaveRemotePrAnswer:
            return static_cast<int>(NativeSignalingState::HaveRemotePrAnswer);
        case ::webrtc::PeerConnectionInterface::kClosed:
            return static_cast<int>(NativeSignalingState::Closed);
    }
    return static_cast<int>(NativeSignalingState::Closed);
}

int MapIceConnectionState(::webrtc::PeerConnectionInterface::IceConnectionState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kIceConnectionNew:
            return static_cast<int>(NativeIceConnectionState::New);
        case ::webrtc::PeerConnectionInterface::kIceConnectionChecking:
            return static_cast<int>(NativeIceConnectionState::Checking);
        case ::webrtc::PeerConnectionInterface::kIceConnectionConnected:
            return static_cast<int>(NativeIceConnectionState::Connected);
        case ::webrtc::PeerConnectionInterface::kIceConnectionCompleted:
            return static_cast<int>(NativeIceConnectionState::Completed);
        case ::webrtc::PeerConnectionInterface::kIceConnectionFailed:
            return static_cast<int>(NativeIceConnectionState::Failed);
        case ::webrtc::PeerConnectionInterface::kIceConnectionDisconnected:
            return static_cast<int>(NativeIceConnectionState::Disconnected);
        case ::webrtc::PeerConnectionInterface::kIceConnectionClosed:
        case ::webrtc::PeerConnectionInterface::kIceConnectionMax:
            return static_cast<int>(NativeIceConnectionState::Closed);
    }
    return static_cast<int>(NativeIceConnectionState::Closed);
}

int MapIceGatheringState(::webrtc::PeerConnectionInterface::IceGatheringState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kIceGatheringNew:
            return static_cast<int>(NativeIceGatheringState::New);
        case ::webrtc::PeerConnectionInterface::kIceGatheringGathering:
            return static_cast<int>(NativeIceGatheringState::Gathering);
        case ::webrtc::PeerConnectionInterface::kIceGatheringComplete:
            return static_cast<int>(NativeIceGatheringState::Complete);
    }
    return static_cast<int>(NativeIceGatheringState::Complete);
}

int MapPeerConnectionState(::webrtc::PeerConnectionInterface::PeerConnectionState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
            return static_cast<int>(NativePeerConnectionState::New);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
            return static_cast<int>(NativePeerConnectionState::Connecting);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
            return static_cast<int>(NativePeerConnectionState::Connected);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
            return static_cast<int>(NativePeerConnectionState::Disconnected);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
            return static_cast<int>(NativePeerConnectionState::Failed);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
            return static_cast<int>(NativePeerConnectionState::Closed);
    }
    return static_cast<int>(NativePeerConnectionState::Closed);
}

}  // namespace

class NativeObserverBridge::DcBridge final : public ::webrtc::DataChannelObserver {
public:
    DcBridge(std::weak_ptr<NativeObserverBridge> parent,
             ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel,
             std::shared_ptr<NativeDcSharedState> state,
             std::weak_ptr<NativeDcRegistry> dc_registry)
        : parent_(std::move(parent)),
          channel_(std::move(channel)),
          state_(std::move(state)),
          dc_registry_(std::move(dc_registry)),
          label_(channel_->label()) {}

    void OnStateChange() override {
        auto parent = parent_.lock();
        if (!parent || parent->IsClosed() || !channel_) return;
        const auto native_state = channel_->state();
        const int mapped_state = MapDataChannelState(native_state);
        if (native_state == ::webrtc::DataChannelInterface::DataState::kClosed) {
            if (auto dcs = dc_registry_.lock()) {
                std::lock_guard<std::mutex> lock(dcs->mutex);
                auto* raw = channel_.get();
                dcs->entries.erase(
                    std::remove_if(dcs->entries.begin(),
                                   dcs->entries.end(),
                                   [raw](const NativeDcRegistry::Entry& e) {
                                       return !e.dc || e.dc.get() == raw;
                                   }),
                    dcs->entries.end());
            }
        }
        if (state_) {
            for (const auto& listener : state_->SnapshotListeners()) {
                if (listener && listener->callbacks.on_state_change) {
                    listener->callbacks.on_state_change(
                        listener->callbacks.user_data, mapped_state);
                }
            }
        }
        if (parent->callbacks_.on_dc_state) {
            const bool is_open =
                native_state == ::webrtc::DataChannelInterface::DataState::kOpen;
            parent->callbacks_.on_dc_state(
                parent->callbacks_.user_data, label_.c_str(), is_open);
        }
    }

    void OnMessage(const ::webrtc::DataBuffer& buffer) override {
        auto parent = parent_.lock();
        if (!parent || parent->IsClosed()) return;
        const uint8_t* ptr = buffer.data.data();
        const size_t len = buffer.data.size();
        if (state_) {
            for (const auto& listener : state_->SnapshotListeners()) {
                if (listener && listener->callbacks.on_message) {
                    listener->callbacks.on_message(
                        listener->callbacks.user_data, ptr, len, buffer.binary);
                }
            }
        }
        if (parent->callbacks_.on_dc_data && channel_) {
            parent->callbacks_.on_dc_data(
                parent->callbacks_.user_data,
                channel_->id(),
                label_.c_str(),
                ptr,
                len,
                buffer.binary);
        }
        if (parent->callbacks_.on_dc_message) {
            parent->callbacks_.on_dc_message(
                parent->callbacks_.user_data,
                label_.c_str(),
                reinterpret_cast<const char*>(ptr),
                len);
        }
    }

    void OnBufferedAmountChange(uint64_t previous_amount) override {
        auto parent = parent_.lock();
        if (!parent || parent->IsClosed()) return;
        if (state_) {
            for (const auto& listener : state_->SnapshotListeners()) {
                if (listener && listener->callbacks.on_buffered_amount_change) {
                    listener->callbacks.on_buffered_amount_change(
                        listener->callbacks.user_data, previous_amount);
                }
            }
        }
        if (parent->callbacks_.on_dc_buffered_amount && channel_) {
            parent->callbacks_.on_dc_buffered_amount(
                parent->callbacks_.user_data,
                channel_->id(),
                label_.c_str(),
                previous_amount);
        }
    }

private:
    std::weak_ptr<NativeObserverBridge> parent_;
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel_;
    std::shared_ptr<NativeDcSharedState> state_;
    std::weak_ptr<NativeDcRegistry> dc_registry_;
    std::string label_;
};

NativeObserverBridge::NativeObserverBridge(
    NativePcCallbacks callbacks,
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
    std::shared_ptr<FactoryResourceRegistry> registry,
    void* objc_factory)
    : callbacks_(callbacks),
      factory_(std::move(factory)),
      registry_(std::move(registry)),
      objc_factory_(objc_factory) {}

NativeObserverBridge::~NativeObserverBridge() {
    DetachAllDataChannels();
    if (callbacks_.release_user_data && callbacks_.user_data) {
        callbacks_.release_user_data(callbacks_.user_data);
        callbacks_.user_data = nullptr;
    }
}

void NativeObserverBridge::MarkClosed() {
    closed_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(dc_mutex_);
    dc_registry_weak_.reset();
}

void NativeObserverBridge::ReleaseFactory() {
    factory_ = nullptr;
}

void NativeObserverBridge::SetDcRegistry(std::weak_ptr<NativeDcRegistry> dc_registry) {
    std::lock_guard<std::mutex> lock(dc_mutex_);
    dc_registry_weak_ = std::move(dc_registry);
}

std::shared_ptr<NativeDcSharedState> NativeObserverBridge::AttachDataChannel(
    const ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>& channel,
    std::shared_ptr<NativeDcSharedState> state) {
    if (!channel || IsClosed()) return nullptr;
    if (!state) state = std::make_shared<NativeDcSharedState>();
    std::weak_ptr<NativeDcRegistry> dc_reg;
    {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        dc_reg = dc_registry_weak_;
    }
    auto dc_obs = std::make_unique<DcBridge>(weak_from_this(), channel, state, dc_reg);
    channel->RegisterObserver(dc_obs.get());
    bool unregister_outside_lock = false;
    {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        if (IsClosed()) {
            unregister_outside_lock = true;
        } else {
            data_channels_.erase(
                std::remove_if(data_channels_.begin(), data_channels_.end(), [](const DcEntry& e) {
                    return !e.channel ||
                           e.channel->state() == ::webrtc::DataChannelInterface::DataState::kClosed;
                }),
                data_channels_.end());
            data_channels_.push_back(DcEntry{channel, state, std::move(dc_obs)});
        }
    }
    if (unregister_outside_lock) {
        channel->UnregisterObserver();
        return nullptr;
    }
    return state;
}

void NativeObserverBridge::DetachAllDataChannels() {
    std::vector<DcEntry> entries;
    {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        entries.swap(data_channels_);
    }
    for (auto& entry : entries) {
        if (entry.channel) {
            entry.channel->UnregisterObserver();
            entry.channel->Close();
        }
    }
}

void NativeObserverBridge::OnSignalingChange(
    ::webrtc::PeerConnectionInterface::SignalingState new_state) {
    if (IsClosed() || !callbacks_.on_signaling_state) return;
    callbacks_.on_signaling_state(callbacks_.user_data, MapSignalingState(new_state));
}

void NativeObserverBridge::OnDataChannel(
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel) {
    if (IsClosed() || !channel) return;
    auto state = AttachDataChannel(channel);
    if (!state) return;

    std::shared_ptr<NativeDcRegistry> dcs;
    {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        if (!IsClosed()) {
            dcs = dc_registry_weak_.lock();
        }
    }
    if (dcs) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        if (!dcs->closed) {
            dcs->entries.push_back(NativeDcRegistry::Entry{channel, state});
        }
    }
    if (callbacks_.on_data_channel && !IsClosed()) {
        auto* native_dc = new RoccNativeDataChannel();
        native_dc->registry = registry_;
        native_dc->dc = channel;
        native_dc->state = state;
        if (registry_) {
            registry_->Register(native_dc, &ReleaseDcResource);
        }
        callbacks_.on_data_channel(callbacks_.user_data, native_dc);
    }
}

void NativeObserverBridge::OnRenegotiationNeeded() {
    if (IsClosed() || !callbacks_.on_renegotiation_needed) return;
    callbacks_.on_renegotiation_needed(callbacks_.user_data);
}

void NativeObserverBridge::OnStandardizedIceConnectionChange(
    ::webrtc::PeerConnectionInterface::IceConnectionState new_state) {
    if (IsClosed() || !callbacks_.on_ice_connection_state) return;
    callbacks_.on_ice_connection_state(callbacks_.user_data, MapIceConnectionState(new_state));
}

void NativeObserverBridge::OnIceConnectionChange(
    ::webrtc::PeerConnectionInterface::IceConnectionState) {}

void NativeObserverBridge::OnConnectionChange(
    ::webrtc::PeerConnectionInterface::PeerConnectionState new_state) {
    if (IsClosed() || !callbacks_.on_connection_state) return;
    callbacks_.on_connection_state(callbacks_.user_data, MapPeerConnectionState(new_state));
}

void NativeObserverBridge::OnIceGatheringChange(
    ::webrtc::PeerConnectionInterface::IceGatheringState new_state) {
    if (IsClosed() || !callbacks_.on_ice_gathering_state) return;
    callbacks_.on_ice_gathering_state(callbacks_.user_data, MapIceGatheringState(new_state));
}

void NativeObserverBridge::OnIceCandidate(const ::webrtc::IceCandidate* candidate) {
    if (IsClosed() || !callbacks_.on_ice_candidate) return;
    std::string mid;
    int mline = -1;
    std::string cand;
    NativeStatus err;
    if (!FromNativeIceCandidate(candidate, mid, mline, cand, &err)) return;
    callbacks_.on_ice_candidate(callbacks_.user_data, mid.c_str(), mline, cand.c_str());
}

void NativeObserverBridge::OnIceCandidateError(const std::string& address,
                                               int port,
                                               const std::string& url,
                                               int error_code,
                                               const std::string& error_text) {
    if (IsClosed() || !callbacks_.on_ice_candidate_error) return;
    callbacks_.on_ice_candidate_error(
        callbacks_.user_data, address.c_str(), port, url.c_str(), error_code, error_text.c_str());
}

void NativeObserverBridge::OnTrack(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> transceiver) {
    if (IsClosed() || !transceiver || !callbacks_.on_track) return;
    std::string mid;
    std::string track_id;
    int kind = static_cast<int>(NativeMediaKind::Video);
    RoccNativeTrack* wrapped_track = nullptr;
    RoccNativeReceiver* wrapped_receiver = nullptr;
    RoccNativeTransceiver* wrapped_tx =
        WrapNativeTransceiverHandle(transceiver, factory_, registry_, objc_factory_);

    if (auto m = transceiver->mid()) mid = *m;
    if (auto receiver = transceiver->receiver()) {
        wrapped_receiver = WrapNativeReceiverHandle(receiver, registry_);
        if (auto track = receiver->track()) {
            track_id = track->id();
            kind = (track->kind() == ::webrtc::MediaStreamTrackInterface::kAudioKind)
                       ? static_cast<int>(NativeMediaKind::Audio)
                       : static_cast<int>(NativeMediaKind::Video);
            wrapped_track = WrapNativeMediaTrack(track, registry_);
        }
    }
    callbacks_.on_track(callbacks_.user_data,
                        track_id.c_str(),
                        mid.c_str(),
                        kind,
                        wrapped_track,
                        wrapped_receiver,
                        wrapped_tx);
}

void NativeObserverBridge::OnRemoveTrack(
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver) {
    if (IsClosed() || !receiver || !callbacks_.on_remove_track) return;
    auto* wrapped_receiver = WrapNativeReceiverHandle(std::move(receiver), registry_);
    callbacks_.on_remove_track(callbacks_.user_data, wrapped_receiver);
}

}  // namespace rocc::webrtc::internal
