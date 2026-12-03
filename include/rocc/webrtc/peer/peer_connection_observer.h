#pragma once

/**
 * @file peer_connection_observer.h
 * @brief Observer interface receiving asynchronous PeerConnection lifecycle, ICE, and track events.
 */

#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/signaling/ice_candidate.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <memory>
#include <string>

namespace rocc::webrtc {

/**
 * @brief Track and transceiver metadata emitted when a remote track is negotiated.
 */
struct RemoteTrackInfo {
    std::string track_id;
    std::string mid;
    MediaKind kind{MediaKind::Video};
    std::shared_ptr<MediaTrack> track;
    std::shared_ptr<VideoTrack> video_track;
    std::shared_ptr<AudioTrack> audio_track;
    std::shared_ptr<RtpReceiver> receiver;
    std::shared_ptr<RtpTransceiver> transceiver;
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
