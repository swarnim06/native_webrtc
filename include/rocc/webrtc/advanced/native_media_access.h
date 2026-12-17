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

namespace webrtc {
class AudioSourceInterface;
class AudioTrackInterface;
class MediaStreamTrackInterface;
class RtpReceiverInterface;
class RtpSenderInterface;
class RtpTransceiverInterface;
class VideoTrackInterface;
class VideoTrackSourceInterface;
}  // namespace webrtc

namespace rocc::webrtc::advanced {

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::VideoTrackSourceInterface*
GetNativeVideoSource(const VideoSource& source) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::AudioSourceInterface*
GetNativeAudioSource(const AudioSource& source) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::MediaStreamTrackInterface*
GetNativeTrack(const MediaTrack& track) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::VideoTrackInterface*
GetNativeVideoTrack(const VideoTrack& track) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::AudioTrackInterface*
GetNativeAudioTrack(const AudioTrack& track) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::RtpSenderInterface*
GetNativeRtpSender(const RtpSender& sender) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::RtpReceiverInterface*
GetNativeRtpReceiver(const RtpReceiver& receiver) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::RtpTransceiverInterface*
GetNativeRtpTransceiver(const RtpTransceiver& transceiver) noexcept;

}  // namespace rocc::webrtc::advanced
