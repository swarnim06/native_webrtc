#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

// WebRTC includes
#include "webrtc_compat.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"

namespace webrtc_demo {

// ============================================================================
// VideoRenderer
// Implements rtc::VideoSinkInterface<webrtc::VideoFrame>
//
// Receives decoded remote (or local preview) video frames from WebRTC.
// Converts incoming I420 planar buffers to 32-bit BGRA/ARGB for Windows UI
// rendering (GDI, Direct2D, or Qt QImage).
//
// [HEADLESS ARCHITECTURE NOTE]:
// When transitioning to a HEADLESS service:
// 1. If you don't need remote video: set transceiver direction to kSendOnly
//    so WebRTC won't waste CPU/GPU decoding video tracks.
// 2. If you DO need video in headless (e.g., Computer Vision, AI inference,
//    or frame dumps to disk/pipe):
//    Keep this sink, but replace the UI callback with your pipeline callback
//    (e.g., cv::Mat or raw buffer processor).
// 3. For zero-overhead headless operation, simply DO NOT attach this sink to
//    remote video tracks in webrtc::PeerConnectionObserver::OnTrack().
// ============================================================================
class VideoRenderer : public rtc::VideoSinkInterface<webrtc::VideoFrame>,
                      public rtc::RefCountInterface {
public:
    // Callback signature for rendered frame dispatch:
    // (const uint8_t* rgba_buffer, int width, int height, size_t stride)
    using FrameCallback = std::function<void(const uint8_t*, int, int, size_t)>;

    explicit VideoRenderer(FrameCallback callback = nullptr);
    ~VideoRenderer() override;

    // rtc::VideoSinkInterface<webrtc::VideoFrame> implementation
    void OnFrame(const webrtc::VideoFrame& frame) override;

    // Set or replace callback for UI rendering
    void SetFrameCallback(FrameCallback callback);

    // Retrieve the most recent frame buffer (thread-safe copy)
    bool GetLatestFrame(std::vector<uint8_t>& out_buffer, int& out_width, int& out_height);

private:
    std::mutex mutex_;
    std::vector<uint8_t> rgb_buffer_;
    int width_{0};
    int height_{0};
    FrameCallback frame_callback_;
};

} // namespace webrtc_demo
