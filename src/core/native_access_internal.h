#pragma once

#include "adapters/libwebrtc/native_bridge.h"
#include "rocc/webrtc/media/audio_source.h"
#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_source.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/webrtc_client.h"

#include <memory>

namespace rocc::webrtc::internal {

struct NativeHandleAccess {
    static ::webrtc::PeerConnectionFactoryInterface* RawFactory(const WebRtcClient& client) noexcept;
    static RoccNativePc* Peer(const PeerConnection& pc) noexcept;
    static RoccNativeVideoSource* Source(const VideoSource& source) noexcept;
    static RoccNativeAudioSource* Source(const AudioSource& source) noexcept;
    static RoccNativeTrack* Track(const VideoTrack& track) noexcept;
    static RoccNativeTrack* Track(const AudioTrack& track) noexcept;
    static RoccNativeTrack* Track(const std::shared_ptr<MediaTrack>& track) noexcept;
    static RoccNativeSender* Sender(const RtpSender& sender) noexcept;
    static RoccNativeReceiver* Receiver(const RtpReceiver& receiver) noexcept;
    static RoccNativeTransceiver* Transceiver(const RtpTransceiver& transceiver) noexcept;
};

}  // namespace rocc::webrtc::internal
