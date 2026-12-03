#pragma once

#include "adapters/libwebrtc/native_bridge.h"
#include "api/data_channel_interface.h"
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace rocc::webrtc::internal {

struct FactoryResourceRegistry;

class NativeObserverBridge final : public ::webrtc::PeerConnectionObserver,
                                   public std::enable_shared_from_this<NativeObserverBridge> {
public:
    NativeObserverBridge(NativePcCallbacks callbacks,
                         ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
                         std::shared_ptr<FactoryResourceRegistry> registry);
    ~NativeObserverBridge() override;

    void MarkClosed();
    void ReleaseFactory();
    [[nodiscard]] bool IsClosed() const noexcept { return closed_.load(std::memory_order_acquire); }

    void AttachDataChannel(const ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>& channel);
    void DetachAllDataChannels();

    // ::webrtc::PeerConnectionObserver overrides
    void OnSignalingChange(::webrtc::PeerConnectionInterface::SignalingState new_state) override;
    void OnDataChannel(::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel) override;
    void OnRenegotiationNeeded() override;
    void OnStandardizedIceConnectionChange(
        ::webrtc::PeerConnectionInterface::IceConnectionState new_state) override;
    void OnIceConnectionChange(
        ::webrtc::PeerConnectionInterface::IceConnectionState new_state) override;
    void OnConnectionChange(
        ::webrtc::PeerConnectionInterface::PeerConnectionState new_state) override;
    void OnIceGatheringChange(
        ::webrtc::PeerConnectionInterface::IceGatheringState new_state) override;
    void OnIceCandidate(const ::webrtc::IceCandidate* candidate) override;
    void OnTrack(::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> transceiver) override;

private:
    class DcBridge;

    NativePcCallbacks callbacks_;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory_;
    std::shared_ptr<FactoryResourceRegistry> registry_;
    std::atomic<bool> closed_{false};

    mutable std::mutex dc_mutex_;
    struct DcEntry {
        ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel;
        std::unique_ptr<DcBridge> observer;
    };
    std::vector<DcEntry> data_channels_;
};

}  // namespace rocc::webrtc::internal
