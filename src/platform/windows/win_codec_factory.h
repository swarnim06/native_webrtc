#pragma once

#ifdef _WIN32

#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"

#include <memory>
#include <string>

namespace rocc::webrtc::internal {

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateWinVideoEncoderFactory(
    bool prefer_hw_codecs = true);
std::unique_ptr<::webrtc::VideoDecoderFactory> CreateWinVideoDecoderFactory(
    bool prefer_hw_codecs = true);

bool WinInspectAndRetainD3D11Texture(void* d3d11_texture2d,
                                      void* d3d11_device,
                                      int* out_width,
                                      int* out_height,
                                      int* out_pixel_format,
                                      void** out_retained_tex,
                                      void** out_retained_dev);
void WinReleaseD3D11Texture(void* retained_tex, void* retained_dev);

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> WinWrapD3D11Texture(
    void* d3d11_texture2d,
    void* d3d11_device,
    int adapted_width,
    int adapted_height,
    int crop_width,
    int crop_height,
    int crop_x,
    int crop_y,
    void* retain_token,
    void* (*retain_fn)(void*),
    void (*release_fn)(void*));

void WinProbeHardwareCodecSupport(bool prefer_hw_codecs,
                                  bool* h264_enc,
                                  bool* h264_dec,
                                  bool* h265_enc,
                                  bool* h265_dec,
                                  bool* av1_enc,
                                  bool* av1_dec,
                                  std::string& adapter_out);

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
