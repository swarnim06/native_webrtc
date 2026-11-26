#pragma once

#include "api/scoped_refptr.h"
#include "api/video/adapted_video_track_source.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace webrtc_demo {

class VcmCapturer;

// Abstract video capture backend (synthetic pattern, VCM/DirectShow, Media Foundation, etc.).
class ICaptureBackend {
public:
    virtual ~ICaptureBackend() = default;
    virtual bool Start(int width,
                       int height,
                       int fps,
                       webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) = 0;
    virtual void Stop() = 0;
    virtual std::string Name() const = 0;
};

// WebRTC VideoTrackSourceInterface tailored for ROCC console screen/capture-card streams.
// Uses AdaptedVideoTrackSource (is_screencast() == true, needs_denoising() == false)
// and zero-copy fast path when input matches adapted output dimensions.
class ScreencastTrackSource : public webrtc::AdaptedVideoTrackSource,
                              public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    explicit ScreencastTrackSource(bool is_screencast = true);
    ~ScreencastTrackSource() override = default;

    bool AttachBackend(std::unique_ptr<ICaptureBackend> backend, int width, int height, int fps);
    void StopBackend();

    std::uint64_t GetDeliveredFrames() const { return delivered_frames_.load(); }
    std::uint64_t GetDroppedFrames() const { return dropped_frames_.load(); }

    // VideoTrackSourceInterface
    bool is_screencast() const override { return is_screencast_; }
    std::optional<bool> needs_denoising() const override { return false; }
    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }

    // VideoSinkInterface<VideoFrame>
    void OnFrame(const webrtc::VideoFrame& frame) override;

private:
    bool is_screencast_{true};
    std::unique_ptr<ICaptureBackend> backend_;
    std::atomic<std::uint64_t> delivered_frames_{0};
    std::atomic<std::uint64_t> dropped_frames_{0};
};

// Deterministic high-contrast console pattern generator (1080p/4K CI & interop testing).
class SyntheticPatternCaptureBackend : public ICaptureBackend {
public:
    SyntheticPatternCaptureBackend() = default;
    ~SyntheticPatternCaptureBackend() override;

    bool Start(int width,
               int height,
               int fps,
               webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override;
    void Stop() override;
    std::string Name() const override { return "SyntheticPattern"; }

private:
    void RenderLoop();

    int width_{1920};
    int height_{1080};
    int fps_{30};
    webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink_{nullptr};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

// Wraps WebRTC's VcmCapturer (DirectShow on Windows / AVFoundation on macOS).
class VcmCaptureBackend : public ICaptureBackend {
public:
    explicit VcmCaptureBackend(size_t device_index = 0);
    ~VcmCaptureBackend() override;

    bool Start(int width,
               int height,
               int fps,
               webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override;
    void Stop() override;
    std::string Name() const override { return "VcmCapturer"; }

private:
    size_t device_index_{0};
    webrtc::scoped_refptr<VcmCapturer> vcm_;
    webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink_{nullptr};
};

} // namespace webrtc_demo
