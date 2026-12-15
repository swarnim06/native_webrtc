#include "adapters/libwebrtc/peer/native_observer_bridge.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "rocc/webrtc/webrtc_types.h"
#include "signaling/sdp_ice_utils.h"

#include "api/media_stream_interface.h"
#include "api/rtp_receiver_interface.h"
#include "api/rtp_transceiver_interface.h"

namespace rocc::webrtc::internal {
namespace {

int MapSignalingState(::webrtc::PeerConnectionInterface::SignalingState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kStable: return static_cast<int>(SignalingState::Stable);
        case ::webrtc::PeerConnectionInterface::kHaveLocalOffer:
            return static_cast<int>(SignalingState::HaveLocalOffer);
        case ::webrtc::PeerConnectionInterface::kHaveLocalPrAnswer:
            return static_cast<int>(SignalingState::HaveLocalPrAnswer);
        case ::webrtc::PeerConnectionInterface::kHaveRemoteOffer:
            return static_cast<int>(SignalingState::HaveRemoteOffer);
        case ::webrtc::PeerConnectionInterface::kHaveRemotePrAnswer:
            return static_cast<int>(SignalingState::HaveRemotePrAnswer);
        case ::webrtc::PeerConnectionInterface::kClosed: return static_cast<int>(SignalingState::Closed);
    }
    return static_cast<int>(SignalingState::Closed);
}

int MapIceConnectionState(::webrtc::PeerConnectionInterface::IceConnectionState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kIceConnectionNew:
            return static_cast<int>(IceConnectionState::New);
        case ::webrtc::PeerConnectionInterface::kIceConnectionChecking:
            return static_cast<int>(IceConnectionState::Checking);
        case ::webrtc::PeerConnectionInterface::kIceConnectionConnected:
            return static_cast<int>(IceConnectionState::Connected);
        case ::webrtc::PeerConnectionInterface::kIceConnectionCompleted:
            return static_cast<int>(IceConnectionState::Completed);
        case ::webrtc::PeerConnectionInterface::kIceConnectionFailed:
            return static_cast<int>(IceConnectionState::Failed);
        case ::webrtc::PeerConnectionInterface::kIceConnectionDisconnected:
            return static_cast<int>(IceConnectionState::Disconnected);
        case ::webrtc::PeerConnectionInterface::kIceConnectionClosed:
        case ::webrtc::PeerConnectionInterface::kIceConnectionMax:
            return static_cast<int>(IceConnectionState::Closed);
    }
    return static_cast<int>(IceConnectionState::Closed);
}

int MapIceGatheringState(::webrtc::PeerConnectionInterface::IceGatheringState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::kIceGatheringNew:
            return static_cast<int>(IceGatheringState::New);
        case ::webrtc::PeerConnectionInterface::kIceGatheringGathering:
            return static_cast<int>(IceGatheringState::Gathering);
        case ::webrtc::PeerConnectionInterface::kIceGatheringComplete:
            return static_cast<int>(IceGatheringState::Complete);
    }
    return static_cast<int>(IceGatheringState::Complete);
}

int MapPeerConnectionState(::webrtc::PeerConnectionInterface::PeerConnectionState s) {
    switch (s) {
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
            return static_cast<int>(PeerConnectionState::New);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
            return static_cast<int>(PeerConnectionState::Connecting);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
            return static_cast<int>(PeerConnectionState::Connected);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
            return static_cast<int>(PeerConnectionState::Disconnected);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
            return static_cast<int>(PeerConnectionState::Failed);
        case ::webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
            return static_cast<int>(PeerConnectionState::Closed);
    }
    return static_cast<int>(PeerConnectionState::Closed);
}

}  // namespace

class NativeObserverBridge::DcBridge final : public ::webrtc::DataChannelObserver {
public:
    DcBridge(std::weak_ptr<NativeObserverBridge> parent,
             ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel)
        : parent_(std::move(parent)), channel_(std::move(channel)), label_(channel_->label()) {}

    void OnStateChange() override {
        auto parent = parent_.lock();
        if (!parent || parent->IsClosed() || !channel_) return;
        if (parent->callbacks_.on_dc_state) {
            const bool is_open =
                channel_->state() == ::webrtc::DataChannelInterface::DataState::kOpen;
            parent->callbacks_.on_dc_state(
                parent->callbacks_.user_data, label_.c_str(), is_open);
        }
    }

    void OnMessage(const ::webrtc::DataBuffer& buffer) override {
        auto parent = parent_.lock();
        if (!parent || parent->IsClosed()) return;
        if (parent->callbacks_.on_dc_message) {
            parent->callbacks_.on_dc_message(
                parent->callbacks_.user_data,
                label_.c_str(),
                reinterpret_cast<const char*>(buffer.data.data()),
                buffer.data.size());
        }
    }

private:
    std::weak_ptr<NativeObserverBridge> parent_;
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel_;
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
    dc_registrar_ = nullptr;
}

void NativeObserverBridge::ReleaseFactory() {
    factory_ = nullptr;
}

void NativeObserverBridge::SetDataChannelRegistrar(DataChannelRegisterFn fn) {
    std::lock_guard<std::mutex> lock(dc_mutex_);
    dc_registrar_ = std::move(fn);
}

void NativeObserverBridge::AttachDataChannel(
    const ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>& channel) {
    if (!channel || IsClosed()) return;
    auto dc_obs = std::make_unique<DcBridge>(weak_from_this(), channel);
    channel->RegisterObserver(dc_obs.get());
    std::lock_guard<std::mutex> lock(dc_mutex_);
    if (IsClosed()) {
        channel->UnregisterObserver();
        return;
    }
    data_channels_.erase(
        std::remove_if(data_channels_.begin(), data_channels_.end(), [](const DcEntry& e) {
            return !e.channel ||
                   e.channel->state() == ::webrtc::DataChannelInterface::DataState::kClosed;
        }),
        data_channels_.end());
    data_channels_.push_back(DcEntry{channel, std::move(dc_obs)});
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
    AttachDataChannel(channel);
    DataChannelRegisterFn registrar;
    {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        if (!IsClosed()) {
            registrar = dc_registrar_;
        }
    }
    if (registrar && channel) {
        registrar(channel);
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
    auto res = FromNativeIceCandidate(candidate);
    if (!res.ok()) return;
    callbacks_.on_ice_candidate(callbacks_.user_data,
                                res.value().sdp_mid.c_str(),
                                res.value().sdp_mline_index,
                                res.value().candidate.c_str());
}

void NativeObserverBridge::OnTrack(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> transceiver) {
    if (IsClosed() || !transceiver || !callbacks_.on_track) return;
    std::string mid;
    std::string track_id;
    int kind = static_cast<int>(MediaKind::Video);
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
                       ? static_cast<int>(MediaKind::Audio)
                       : static_cast<int>(MediaKind::Video);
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

}  // namespace rocc::webrtc::internal
