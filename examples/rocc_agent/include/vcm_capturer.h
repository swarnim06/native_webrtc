#pragma once

#include <memory>
#include <string>
#include <vector>

// WebRTC includes
#include "webrtc_compat.h"
#include "api/scoped_refptr.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "modules/video_capture/video_capture.h"
#include "modules/video_capture/video_capture_factory.h"
#include "pc/video_track_source.h"

namespace webrtc_demo {

class VcmCapturer : public webrtc::VideoTrackSource,
                    public rtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    static rtc::scoped_refptr<VcmCapturer> Create(
        size_t width = 640,
        size_t height = 480,
        size_t target_fps = 30,
        size_t capture_device_index = 0);

    ~VcmCapturer() override;

    // Control capture
    bool StartCapture();
    void StopCapture();

    // rtc::VideoSinkInterface<webrtc::VideoFrame> implementation
    void OnFrame(const webrtc::VideoFrame& frame) override;

    SourceState state() const override {
        return SourceState::kLive;
    }

    bool remote() const override {
        return false;
    }

    bool is_screencast() const override {
        return false;
    }

protected:
    rtc::VideoSourceInterface<webrtc::VideoFrame>* source() override {
        return &broadcaster_;
    }

protected:
    explicit VcmCapturer();

private:
    bool Init(size_t width, size_t height, size_t target_fps, size_t capture_device_index);

    rtc::VideoBroadcaster broadcaster_;
    rtc::scoped_refptr<webrtc::VideoCaptureModule> vcm_;
    webrtc::VideoCaptureCapability capability_;
};

} // namespace webrtc_demo
