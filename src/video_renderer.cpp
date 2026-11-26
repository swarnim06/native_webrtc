#include "video_renderer.h"

// WebRTC & libyuv headers
#include "api/video/i420_buffer.h"
#include "rtc_base/logging.h"

#if __has_include(<libyuv/convert_from.h>)
#include <libyuv/convert_from.h>
#define HAVE_LIBYUV 1
#elif __has_include("third_party/libyuv/include/libyuv/convert_from.h")
#include "third_party/libyuv/include/libyuv/convert_from.h"
#define HAVE_LIBYUV 1
#else
#define HAVE_LIBYUV 0
#endif

#include <algorithm>

namespace webrtc_demo {

VideoRenderer::VideoRenderer(FrameCallback callback)
    : frame_callback_(std::move(callback)) {}

VideoRenderer::~VideoRenderer() = default;

void VideoRenderer::SetFrameCallback(FrameCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    frame_callback_ = std::move(callback);
}

void VideoRenderer::OnFrame(const webrtc::VideoFrame& frame) {
    // 1. Convert video frame buffer to standard I420 planar format
    rtc::scoped_refptr<webrtc::I420BufferInterface> i420 = frame.video_frame_buffer()->ToI420();
    if (!i420) {
        RTC_LOG(LS_ERROR) << "Failed to convert VideoFrame to I420 buffer";
        return;
    }

    const int width = i420->width();
    const int height = i420->height();
    const size_t stride_argb = width * 4;
    const size_t required_bytes = stride_argb * height;

    FrameCallback callback_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (width_ != width || height_ != height) {
            width_ = width;
            height_ = height;
            rgb_buffer_.resize(required_bytes);
        }

        // 2. Convert I420 (Y, U, V planes) to 32-bit ARGB/BGRA for Windows Display
#if HAVE_LIBYUV
        // libyuv::I420ToARGB writes BGRA memory layout on Windows (little-endian),
        // matching Windows GDI DIBs and Direct2D DXGI_FORMAT_B8G8R8A8_UNORM
        libyuv::I420ToARGB(
            i420->DataY(), i420->StrideY(),
            i420->DataU(), i420->StrideU(),
            i420->DataV(), i420->StrideV(),
            rgb_buffer_.data(),
            static_cast<int>(stride_argb),
            width, height);
#else
        // Fallback scalar conversion if libyuv headers aren't in search path
        const uint8_t* y_plane = i420->DataY();
        const uint8_t* u_plane = i420->DataU();
        const uint8_t* v_plane = i420->DataV();
        uint8_t* dst = rgb_buffer_.data();

        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                int y_val = y_plane[y * i420->StrideY() + x];
                int u_val = u_plane[(y / 2) * i420->StrideU() + (x / 2)] - 128;
                int v_val = v_plane[(y / 2) * i420->StrideV() + (x / 2)] - 128;

                int r = std::clamp(static_cast<int>(y_val + 1.402 * v_val), 0, 255);
                int g = std::clamp(static_cast<int>(y_val - 0.344136 * u_val - 0.714136 * v_val), 0, 255);
                int b = std::clamp(static_cast<int>(y_val + 1.772 * u_val), 0, 255);

                size_t pixel_idx = (y * stride_argb) + (x * 4);
                dst[pixel_idx + 0] = static_cast<uint8_t>(b);
                dst[pixel_idx + 1] = static_cast<uint8_t>(g);
                dst[pixel_idx + 2] = static_cast<uint8_t>(r);
                dst[pixel_idx + 3] = 0xFF; // Full opacity
            }
        }
#endif

        callback_copy = frame_callback_;
    }

    // 3. Dispatch to UI outside the mutex lock to prevent UI thread deadlocks
    if (callback_copy) {
        callback_copy(rgb_buffer_.data(), width, height, stride_argb);
    }
}

bool VideoRenderer::GetLatestFrame(std::vector<uint8_t>& out_buffer, int& out_width, int& out_height) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (rgb_buffer_.empty()) {
        return false;
    }
    out_buffer = rgb_buffer_;
    out_width = width_;
    out_height = height_;
    return true;
}

} // namespace webrtc_demo
