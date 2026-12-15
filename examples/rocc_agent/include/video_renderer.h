#pragma once

#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_track.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace webrtc_demo {

// Implements rocc::webrtc::VideoSink to receive decoded VideoFrames from remote tracks
// and convert them to tightly-packed 32-bit BGRA for UI display.
class VideoRenderer final : public rocc::webrtc::VideoSink {
public:
    using FrameCallback = std::function<void(const uint8_t*, int, int, size_t)>;

    explicit VideoRenderer(FrameCallback callback = nullptr);
    ~VideoRenderer() override;

    void OnFrame(const rocc::webrtc::VideoFrame& frame) override;

    void SetFrameCallback(FrameCallback callback);
    bool GetLatestFrame(std::vector<uint8_t>& out_buffer,
                        int& out_width,
                        int& out_height,
                        uint64_t* out_sequence = nullptr);
    uint64_t FrameSequence() const;

private:
    mutable std::mutex mutex_;
    std::vector<uint8_t> rgb_buffer_;
    int width_{0};
    int height_{0};
    uint64_t frame_sequence_{0};
    FrameCallback frame_callback_;
};

} // namespace webrtc_demo
