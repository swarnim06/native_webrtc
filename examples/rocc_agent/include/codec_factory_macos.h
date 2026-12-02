#pragma once

#ifdef __APPLE__

#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <memory>
#include <string>

namespace webrtc_demo {

// Uses Apple's RTCDefaultVideoEncoderFactory / RTCDefaultVideoDecoderFactory (VideoToolbox H.264 + VP8/VP9/AV1).
std::unique_ptr<webrtc::VideoEncoderFactory> CreateMacVideoEncoderFactory(
    const std::string& preferred_codec = "H264");
std::unique_ptr<webrtc::VideoDecoderFactory> CreateMacVideoDecoderFactory();

} // namespace webrtc_demo

#endif // __APPLE__
