#pragma once

/**
 * @file peer_connection_observer.h
 * @brief Observer interface receiving asynchronous PeerConnection lifecycle, ICE, and track events.
 */

#include "rocc/webrtc/signaling/ice_candidate.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <string>

namespace rocc::webrtc {

/**
 * @brief Lightweight metadata emitted when a remote track is negotiated (expanded in Milestone 2).
 */
struct ROCC_WEBRTC_API RemoteTrackInfo {
    std::string track_id;
    std::string mid;
    MediaKind kind{MediaKind::Video};
};

/**
 * @brief Consumer-implemented observer for PeerConnection events.
 *
 * Ownership & Threading Contract:
 * - Held internally via std::weak_ptr; dropping your shared_ptr stops all future callbacks.
 * - Callbacks execute on libwebrtc's signaling thread with NO internal SDK mutexes held.
 * - Implementations must not block or call synchronous SDK teardown inside callbacks.
 */
class ROCC_WEBRTC_API PeerConnectionObserver {
public:
    virtual ~PeerConnectionObserver() = default;

    virtual void OnSignalingStateChanged(SignalingState state) { (void)state; }
    virtual void OnIceConnectionStateChanged(IceConnectionState state) { (void)state; }
    virtual void OnIceGatheringStateChanged(IceGatheringState state) { (void)state; }
    virtual void OnConnectionStateChanged(PeerConnectionState state) { (void)state; }
    virtual void OnIceCandidate(const IceCandidate& candidate) { (void)candidate; }
    virtual void OnRenegotiationNeeded() {}
    virtual void OnTrack(const RemoteTrackInfo& track) { (void)track; }
    virtual void OnDataChannelStateChanged(const std::string& label, bool is_open) {
        (void)label;
        (void)is_open;
    }
    virtual void OnDataChannelMessage(const std::string& label, const std::string& message) {
        (void)label;
        (void)message;
    }
    virtual void OnError(const Error& error) { (void)error; }
};

}  // namespace rocc::webrtc
