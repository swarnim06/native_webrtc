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
    using DataChannelRegisterFn =
        std::function<void(const ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>&)>;

    NativeObserverBridge(NativePcCallbacks callbacks,
                         ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
                         std::shared_ptr<FactoryResourceRegistry> registry,
                         void* objc_factory = nullptr);
    ~NativeObserverBridge() override;

    void MarkClosed();
    void ReleaseFactory();
    void SetDataChannelRegistrar(DataChannelRegisterFn fn);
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
    void* objc_factory_{nullptr};
    std::atomic<bool> closed_{false};

    mutable std::mutex dc_mutex_;
    DataChannelRegisterFn dc_registrar_;
    struct DcEntry {
        ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> channel;
        std::unique_ptr<DcBridge> observer;
    };
    std::vector<DcEntry> data_channels_;
};

}  // namespace rocc::webrtc::internal
