#pragma once

#ifdef __APPLE__

#include "capture_source.h"

#include <cstddef>
#include <memory>
#include <string>

namespace webrtc_demo {

// macOS camera capture backend via AVFoundation (works when libwebrtc C++ VCM is stubbed).
class MacCameraCaptureBackend : public ICaptureBackend {
public:
    explicit MacCameraCaptureBackend(size_t device_index = 0);
    ~MacCameraCaptureBackend() override;

    bool Start(int width,
               int height,
               int fps,
               webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override;
    void Stop() override;
    std::string Name() const override { return "MacCamera"; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// macOS desktop/display capture backend via ScreenCaptureKit (macOS 12.3+).
class MacScreenCaptureBackend : public ICaptureBackend {
public:
    explicit MacScreenCaptureBackend(size_t display_index = 0);
    ~MacScreenCaptureBackend() override;

    bool Start(int width,
               int height,
               int fps,
               webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override;
    void Stop() override;
    std::string Name() const override { return "MacScreenCapture"; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace webrtc_demo

#endif // __APPLE__
