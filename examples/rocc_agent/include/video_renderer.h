#pragma once

#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_track.h"

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace webrtc_demo {

// Implements rocc::webrtc::VideoFrameViewSink to receive borrowed decoded frames
// without an intermediate plane copy and convert them into double-buffered 32-bit BGRA.
class VideoRenderer final : public rocc::webrtc::VideoFrameViewSink {
public:
    using FrameCallback = std::function<void(const uint8_t*, int, int, size_t)>;

    explicit VideoRenderer(FrameCallback callback = nullptr);
    ~VideoRenderer() override;

    void OnFrameView(const rocc::webrtc::VideoFrameView& view) override;

    void SetFrameCallback(FrameCallback callback);
    bool GetLatestFrame(std::vector<uint8_t>& out_buffer,
                        int& out_width,
                        int& out_height,
                        uint64_t* out_sequence = nullptr);
    uint64_t FrameSequence() const;

private:
    mutable std::mutex mutex_;
    std::array<std::vector<uint8_t>, 2> buffers_;
    std::array<int, 2> widths_{0, 0};
    std::array<int, 2> heights_{0, 0};
    size_t front_idx_{0};
    bool has_frame_{false};
    uint64_t frame_sequence_{0};
    FrameCallback frame_callback_;
};

} // namespace webrtc_demo
