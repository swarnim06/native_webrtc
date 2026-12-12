#pragma once

#ifdef _WIN32

#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <memory>

namespace rocc::webrtc::internal {

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateWinVideoEncoderFactory(
    bool prefer_hw_codecs = true);
std::unique_ptr<::webrtc::VideoDecoderFactory> CreateWinVideoDecoderFactory();

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
