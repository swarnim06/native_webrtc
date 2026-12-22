#pragma once

#ifdef __APPLE__

#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <cstddef>
#include <memory>
#include <string>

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
bool MacIsOnLibWebRtcThread(void* objc_factory);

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

bool MacInspectAndRetainCvPixelBuffer(void* cv_pixel_buffer,
                                      int* out_width,
                                      int* out_height,
                                      int* out_pixel_format,
                                      void** out_retained_handle);
void MacReleaseCvPixelBuffer(void* handle, void* ctx);

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> MacWrapCvPixelBuffer(
    void* cv_pixel_buffer,
    int adapted_width,
    int adapted_height,
    int crop_width,
    int crop_height,
    int crop_x,
    int crop_y);

bool MacReadCvPixelBufferPlanes(void* cv_pixel_buffer,
                                void* dst_nv12_y,
                                int dst_nv12_sy,
                                void* dst_nv12_uv,
                                int dst_nv12_suv,
                                void* dst_bgra,
                                int dst_bgra_stride,
                                int* out_is_nv12,
                                int* out_width,
                                int* out_height);

using MacMappedNV12Fn = void (*)(void* ctx,
                                 int width,
                                 int height,
                                 const uint8_t* y,
                                 int stride_y,
                                 const uint8_t* uv,
                                 int stride_uv);

bool MacTryMapCvPixelBufferNV12(const ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer>& buf,
                                MacMappedNV12Fn cb,
                                void* ctx);

void MacProbeHardwareCodecSupport(void* objc_factory,
                                  bool* h264_enc,
                                  bool* h264_dec,
                                  bool* h265_enc,
                                  bool* h265_dec,
                                  bool* av1_enc,
                                  bool* av1_dec,
                                  std::string& adapter_out);

}  // namespace rocc::webrtc::internal

#endif  // __APPLE__
