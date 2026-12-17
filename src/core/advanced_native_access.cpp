#include "rocc/webrtc/advanced/native_media_access.h"
#include "rocc/webrtc/advanced/native_peer_connection.h"

#include "core/native_access_internal.h"

namespace rocc::webrtc::internal {

RoccNativeTrack* NativeHandleAccess::Track(const std::shared_ptr<MediaTrack>& track) noexcept {
    if (!track) return nullptr;
    if (const auto* vt = dynamic_cast<const VideoTrack*>(track.get())) {
        return Track(*vt);
    }
    if (const auto* at = dynamic_cast<const AudioTrack*>(track.get())) {
        return Track(*at);
    }
    return nullptr;
}

}  // namespace rocc::webrtc::internal

namespace rocc::webrtc::advanced {

::webrtc::VideoTrackSourceInterface* GetNativeVideoSource(const VideoSource& source) noexcept {
    auto* bridge = internal::NativeHandleAccess::Source(source);
    return bridge ? internal::NativeVideoSource_Raw(bridge) : nullptr;
}

::webrtc::AudioSourceInterface* GetNativeAudioSource(const AudioSource& source) noexcept {
    auto* bridge = internal::NativeHandleAccess::Source(source);
    return bridge ? internal::NativeAudioSource_Raw(bridge) : nullptr;
}

::webrtc::MediaStreamTrackInterface* GetNativeTrack(const MediaTrack& track) noexcept {
    internal::RoccNativeTrack* bridge = nullptr;
    if (const auto* vt = dynamic_cast<const VideoTrack*>(&track)) {
        bridge = internal::NativeHandleAccess::Track(*vt);
    } else if (const auto* at = dynamic_cast<const AudioTrack*>(&track)) {
        bridge = internal::NativeHandleAccess::Track(*at);
    }
    return bridge ? internal::NativeTrack_Raw(bridge) : nullptr;
}

::webrtc::VideoTrackInterface* GetNativeVideoTrack(const VideoTrack& track) noexcept {
    auto* bridge = internal::NativeHandleAccess::Track(track);
    return bridge ? internal::NativeTrack_RawVideo(bridge) : nullptr;
}

::webrtc::AudioTrackInterface* GetNativeAudioTrack(const AudioTrack& track) noexcept {
    auto* bridge = internal::NativeHandleAccess::Track(track);
    return bridge ? internal::NativeTrack_RawAudio(bridge) : nullptr;
}

::webrtc::RtpSenderInterface* GetNativeRtpSender(const RtpSender& sender) noexcept {
    auto* bridge = internal::NativeHandleAccess::Sender(sender);
    return bridge ? internal::NativeSender_Raw(bridge) : nullptr;
}

::webrtc::RtpReceiverInterface* GetNativeRtpReceiver(const RtpReceiver& receiver) noexcept {
    auto* bridge = internal::NativeHandleAccess::Receiver(receiver);
    return bridge ? internal::NativeReceiver_Raw(bridge) : nullptr;
}

::webrtc::RtpTransceiverInterface* GetNativeRtpTransceiver(
    const RtpTransceiver& transceiver) noexcept {
    auto* bridge = internal::NativeHandleAccess::Transceiver(transceiver);
    return bridge ? internal::NativeTransceiver_Raw(bridge) : nullptr;
}

::webrtc::PeerConnectionInterface* GetNativePeerConnection(const PeerConnection& peer) noexcept {
    auto* bridge = internal::NativeHandleAccess::Peer(peer);
    return bridge ? internal::NativePc_Raw(bridge) : nullptr;
}

::webrtc::PeerConnectionFactoryInterface* GetNativePeerConnectionFactory(
    const WebRtcClient& client) noexcept {
    return internal::NativeHandleAccess::RawFactory(client);
}

}  // namespace rocc::webrtc::advanced
