#include "video_renderer.h"

#include <algorithm>
#include <cstring>

namespace webrtc_demo {

VideoRenderer::VideoRenderer(FrameCallback callback)
    : frame_callback_(std::move(callback)) {}

VideoRenderer::~VideoRenderer() = default;

void VideoRenderer::SetFrameCallback(FrameCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    frame_callback_ = std::move(callback);
}

void VideoRenderer::OnFrame(const rocc::webrtc::VideoFrame& frame) {
    if (!frame.IsValid()) {
        return;
    }

    const int width = frame.width;
    const int height = frame.height;
    const size_t stride_argb = static_cast<size_t>(width) * 4;
    const size_t required_bytes = stride_argb * static_cast<size_t>(height);

    FrameCallback callback_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (width_ != width || height_ != height) {
            width_ = width;
            height_ = height;
            rgb_buffer_.resize(required_bytes);
        }

        if (frame.format == rocc::webrtc::PixelFormat::BGRA) {
            const uint8_t* src = frame.PlaneY();
            for (int y = 0; y < height; ++y) {
                std::memcpy(rgb_buffer_.data() + static_cast<size_t>(y) * stride_argb,
                            src + static_cast<size_t>(y) * static_cast<size_t>(frame.stride_y),
                            stride_argb);
            }
        } else if (frame.format == rocc::webrtc::PixelFormat::I420) {
            const uint8_t* y_plane = frame.PlaneY();
            const uint8_t* u_plane = frame.PlaneU();
            const uint8_t* v_plane = frame.PlaneV();
            uint8_t* dst = rgb_buffer_.data();

            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const int y_val = y_plane[y * frame.stride_y + x];
                    const int u_val = u_plane[(y / 2) * frame.stride_u + (x / 2)] - 128;
                    const int v_val = v_plane[(y / 2) * frame.stride_v + (x / 2)] - 128;

                    const int r = std::clamp(static_cast<int>(y_val + 1.402 * v_val), 0, 255);
                    const int g = std::clamp(
                        static_cast<int>(y_val - 0.344136 * u_val - 0.714136 * v_val), 0, 255);
                    const int b = std::clamp(static_cast<int>(y_val + 1.772 * u_val), 0, 255);

                    const size_t pixel_idx = static_cast<size_t>(y) * stride_argb + static_cast<size_t>(x) * 4;
                    dst[pixel_idx + 0] = static_cast<uint8_t>(b);
                    dst[pixel_idx + 1] = static_cast<uint8_t>(g);
                    dst[pixel_idx + 2] = static_cast<uint8_t>(r);
                    dst[pixel_idx + 3] = 0xFF;
                }
            }
        }

        callback_copy = frame_callback_;
    }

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
