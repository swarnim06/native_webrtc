#pragma once

#ifdef __APPLE__

#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <memory>

namespace rocc::webrtc::internal {

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateMacVideoEncoderFactory(
    bool prefer_hw_codecs = true);
std::unique_ptr<::webrtc::VideoDecoderFactory> CreateMacVideoDecoderFactory();

}  // namespace rocc::webrtc::internal

#endif  // __APPLE__
