#include "adapters/libwebrtc/peer/native_observer_bridge.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "signaling/sdp_ice_utils.h"

#include "api/media_stream_interface.h"
#include "api/rtp_receiver_interface.h"
#include "api/rtp_transceiver_interface.h"

namespace rocc::webrtc::internal {
namespace {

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
            data_channels_.push_back(DcEntry{channel, std::move(dc_obs)});
        }
    }
    if (unregister_outside_lock) {
        channel->UnregisterObserver();
    }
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
    std::string mid;
    int mline = -1;
    std::string cand;
    NativeStatus err;
    if (!FromNativeIceCandidate(candidate, mid, mline, cand, &err)) return;
    callbacks_.on_ice_candidate(callbacks_.user_data, mid.c_str(), mline, cand.c_str());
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

}  // namespace rocc::webrtc::internal
