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

namespace rocc::webrtc::advanced {

[[nodiscard]] inline ::webrtc::VideoTrackSourceInterface*
GetNativeVideoSource(const VideoSource& source) noexcept {
    return source.NativeVideoSourceHandle();
}

[[nodiscard]] inline ::webrtc::AudioSourceInterface*
GetNativeAudioSource(const AudioSource& source) noexcept {
    return source.NativeAudioSourceHandle();
}

[[nodiscard]] inline ::webrtc::MediaStreamTrackInterface*
GetNativeTrack(const MediaTrack& track) noexcept {
    return track.NativeTrackHandle();
}

[[nodiscard]] inline ::webrtc::VideoTrackInterface*
GetNativeVideoTrack(const VideoTrack& track) noexcept {
    return track.NativeVideoTrackHandle();
}

[[nodiscard]] inline ::webrtc::AudioTrackInterface*
GetNativeAudioTrack(const AudioTrack& track) noexcept {
    return track.NativeAudioTrackHandle();
}

[[nodiscard]] inline ::webrtc::RtpSenderInterface*
GetNativeRtpSender(const RtpSender& sender) noexcept {
    return sender.NativeHandle();
}

[[nodiscard]] inline ::webrtc::RtpReceiverInterface*
GetNativeRtpReceiver(const RtpReceiver& receiver) noexcept {
    return receiver.NativeHandle();
}

[[nodiscard]] inline ::webrtc::RtpTransceiverInterface*
GetNativeRtpTransceiver(const RtpTransceiver& transceiver) noexcept {
    return transceiver.NativeHandle();
}

}  // namespace rocc::webrtc::advanced
