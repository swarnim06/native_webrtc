#pragma once

/**
 * @file peer_connection.h
 * @brief RAII PImpl wrapper over a single RTCPeerConnection session.
 */

#include "rocc/webrtc/peer/peer_connection_observer.h"
#include "rocc/webrtc/signaling/ice_candidate.h"
#include "rocc/webrtc/signaling/session_description.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <memory>
#include <string>

namespace webrtc {
class PeerConnectionInterface;
}  // namespace webrtc

namespace rocc::webrtc {

/**
 * @brief Thread-safe asynchronous PeerConnection facade.
 *
 * Destroyed cleanly via RAII or explicit Close(). Must be created through
 * WebRtcClient::CreatePeerConnection() and closed/released before WebRtcClient::Shutdown().
 */
class ROCC_WEBRTC_API PeerConnection {
public:
    class Impl;

    explicit PeerConnection(std::unique_ptr<Impl> impl);
    ~PeerConnection();

    PeerConnection(const PeerConnection&) = delete;
    PeerConnection& operator=(const PeerConnection&) = delete;
    PeerConnection(PeerConnection&&) = delete;
    PeerConnection& operator=(PeerConnection&&) = delete;

    void SetObserver(std::shared_ptr<PeerConnectionObserver> observer);
    void ClearObserver();

    void CreateOffer(CreateSdpCallback callback, bool ice_restart = false);
    void CreateAnswer(CreateSdpCallback callback);

    void SetLocalDescription(const SessionDescription& description, CompletionCallback callback);
    void SetRemoteDescription(const SessionDescription& description, CompletionCallback callback);

    [[nodiscard]] Error AddIceCandidate(const IceCandidate& candidate);
    [[nodiscard]] Error RestartIce();

    [[nodiscard]] Error CreateDataChannel(const std::string& label, bool ordered = true);
    [[nodiscard]] Error SendData(const std::string& label, const std::string& payload);

    void Close();

    [[nodiscard]] SignalingState GetSignalingState() const noexcept;
    [[nodiscard]] IceConnectionState GetIceConnectionState() const noexcept;
    [[nodiscard]] IceGatheringState GetIceGatheringState() const noexcept;
    [[nodiscard]] PeerConnectionState GetConnectionState() const noexcept;
    [[nodiscard]] bool IsClosed() const noexcept;

    // Internal/advanced bridge helper (does not expose libwebrtc headers).
    [[nodiscard]] ::webrtc::PeerConnectionInterface* NativeHandle() const noexcept;

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

}  // namespace rocc::webrtc
