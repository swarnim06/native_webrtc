#pragma once

#ifdef __APPLE__

#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <cstddef>
#include <memory>

namespace webrtc {
class RtpSenderInterface;
class RtpTransceiverInterface;
}  // namespace webrtc

namespace rocc::webrtc::internal {

struct RoccNativeFactory;

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateMacVideoEncoderFactory(
    bool prefer_hw_codecs = true);
std::unique_ptr<::webrtc::VideoDecoderFactory> CreateMacVideoDecoderFactory();

bool CreateMacPeerConnectionFactory(RoccNativeFactory* out_factory,
                                    bool enable_video,
                                    bool prefer_hw_codecs);
void DestroyMacPeerConnectionFactory(RoccNativeFactory* factory);

int MacSetTransceiverCodecPreferences(void* objc_factory,
                                      ::webrtc::RtpTransceiverInterface* transceiver,
                                      const char* const* codec_names,
                                      size_t count,
                                      char* err_buf,
                                      size_t err_cap);

int MacSetSenderEncodingConfig(void* objc_factory,
                               ::webrtc::RtpSenderInterface* sender,
                               int max_bitrate_bps,
                               int min_bitrate_bps,
                               double max_framerate,
                               double scale_resolution_down_by,
                               bool active,
                               int degradation_pref,
                               char* err_buf,
                               size_t err_cap);

int MacForEachRtpCapability(void* objc_factory,
                            bool sender,
                            int kind,
                            void (*cb)(void* ctx,
                                       const char* name,
                                       const char* mime_type,
                                       int clock_rate,
                                       int channels,
                                       const char* sdp_fmtp_line),
                            void* ctx,
                            char* err_buf,
                            size_t err_cap);

}  // namespace rocc::webrtc::internal

#endif  // __APPLE__
