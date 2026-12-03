#pragma once

/**
 * @file native_media_access.h
 * @brief Explicit advanced opt-in access to underlying libwebrtc media/RTP handles.
 */

#include "rocc/webrtc/media/audio_source.h"
#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_source.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/webrtc_export.h"

namespace rocc::webrtc::advanced {

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::VideoTrackSourceInterface*
GetNativeVideoSource(const VideoSource& source) noexcept {
    return source.NativeVideoSourceHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::AudioSourceInterface*
GetNativeAudioSource(const AudioSource& source) noexcept {
    return source.NativeAudioSourceHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::MediaStreamTrackInterface*
GetNativeTrack(const MediaTrack& track) noexcept {
    return track.NativeTrackHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::VideoTrackInterface*
GetNativeVideoTrack(const VideoTrack& track) noexcept {
    return track.NativeVideoTrackHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::AudioTrackInterface*
GetNativeAudioTrack(const AudioTrack& track) noexcept {
    return track.NativeAudioTrackHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::RtpSenderInterface*
GetNativeRtpSender(const RtpSender& sender) noexcept {
    return sender.NativeHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::RtpReceiverInterface*
GetNativeRtpReceiver(const RtpReceiver& receiver) noexcept {
    return receiver.NativeHandle();
}

[[nodiscard]] ROCC_WEBRTC_API inline ::webrtc::RtpTransceiverInterface*
GetNativeRtpTransceiver(const RtpTransceiver& transceiver) noexcept {
    return transceiver.NativeHandle();
}

}  // namespace rocc::webrtc::advanced
