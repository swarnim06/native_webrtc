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

void VideoRenderer::OnFrameView(const rocc::webrtc::VideoFrameView& view) {
    if (!view.IsValid()) {
        return;
    }

    const int width = view.width;
    const int height = view.height;
    const size_t stride_argb = static_cast<size_t>(width) * 4;
    const size_t required_bytes = stride_argb * static_cast<size_t>(height);

    // Convert into the back buffer outside mutex_ so GetLatestFrame() readers
    // never stall behind BGRA conversion on the decode thread.
    size_t write_idx = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        write_idx = 1 - front_idx_;
        if (buffers_[write_idx].size() != required_bytes) {
            buffers_[write_idx].resize(required_bytes);
        }
    }

    if (!view.CopyToBGRA(buffers_[write_idx].data(), static_cast<int>(stride_argb))) {
        return;
    }

    FrameCallback callback_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        widths_[write_idx] = width;
        heights_[write_idx] = height;
        front_idx_ = write_idx;
        has_frame_ = true;
        ++frame_sequence_;
        callback_copy = frame_callback_;
    }

    if (callback_copy) {
        callback_copy(buffers_[write_idx].data(), width, height, stride_argb);
    }
}

bool VideoRenderer::GetLatestFrame(std::vector<uint8_t>& out_buffer,
                                   int& out_width,
                                   int& out_height,
                                   uint64_t* out_sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!has_frame_ || buffers_[front_idx_].empty()) {
        return false;
    }
    if (out_sequence && *out_sequence == frame_sequence_) {
        return false;
    }
    out_buffer = buffers_[front_idx_];
    out_width = widths_[front_idx_];
    out_height = heights_[front_idx_];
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
