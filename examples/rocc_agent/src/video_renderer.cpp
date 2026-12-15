#include "video_renderer.h"

#include <utility>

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
        if (width_ != width || height_ != height || rgb_buffer_.size() != required_bytes) {
            width_ = width;
            height_ = height;
            rgb_buffer_.resize(required_bytes);
        }

        if (!frame.CopyToBGRA(rgb_buffer_.data(), static_cast<int>(stride_argb))) {
            return;
        }

        ++frame_sequence_;
        callback_copy = frame_callback_;
    }

    if (callback_copy) {
        callback_copy(rgb_buffer_.data(), width, height, stride_argb);
    }
}

bool VideoRenderer::GetLatestFrame(std::vector<uint8_t>& out_buffer,
                                   int& out_width,
                                   int& out_height,
                                   uint64_t* out_sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (rgb_buffer_.empty()) {
        return false;
    }
    if (out_sequence && *out_sequence == frame_sequence_) {
        return false;
    }
    out_buffer = rgb_buffer_;
    out_width = width_;
    out_height = height_;
    if (out_sequence) {
        *out_sequence = frame_sequence_;
    }
    return true;
}

uint64_t VideoRenderer::FrameSequence() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_sequence_;
}

} // namespace webrtc_demo
