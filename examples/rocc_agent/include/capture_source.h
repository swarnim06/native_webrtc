#pragma once

#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_source.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace webrtc_demo {

class ICaptureFrameSink {
public:
    virtual ~ICaptureFrameSink() = default;
    virtual void OnCapturedFrame(const rocc::webrtc::VideoFrame& frame) = 0;
    virtual void OnCapturedFrameBuffer(
        const std::shared_ptr<const rocc::webrtc::VideoFrameBuffer>& buffer,
        int64_t timestamp_us) {
        if (buffer) {
            OnCapturedFrameView(buffer->View(timestamp_us));
        }
    }
    virtual void OnCapturedFrameView(const rocc::webrtc::VideoFrameView& view) {
        if (auto copy = rocc::webrtc::VideoFrameBuffer::CopyFrom(view)) {
            rocc::webrtc::VideoFrame fallback;
            const auto v = copy->View(view.timestamp_us, view.rotation);
            if (copy->format() == rocc::webrtc::PixelFormat::I420) {
                fallback = rocc::webrtc::VideoFrame::CreateI420(copy->width(), copy->height(), view.timestamp_us);
            } else if (copy->format() == rocc::webrtc::PixelFormat::NV12) {
                fallback = rocc::webrtc::VideoFrame::CreateNV12(copy->width(), copy->height(), view.timestamp_us);
            } else {
                fallback = rocc::webrtc::VideoFrame::CreatePacked(copy->format(), copy->width(), copy->height(), view.timestamp_us);
            }
            if (fallback.data.size() == copy->DataSize() && copy->PlaneY()) {
                std::memcpy(fallback.data.data(), copy->PlaneY(), copy->DataSize());
                OnCapturedFrame(fallback);
            }
            (void)v;
        }
    }
};

// Abstract video capture backend (synthetic pattern, macOS AVFoundation/ScreenCaptureKit, Win32 MF).
class ICaptureBackend {
public:
    virtual ~ICaptureBackend() = default;
    virtual bool Start(int width, int height, int fps, ICaptureFrameSink* sink) = 0;
    virtual void Stop() = 0;
    virtual std::string Name() const = 0;
};

// Wraps rocc::webrtc::VideoSource and manages an active ICaptureBackend.
class ScreencastTrackSource final : public ICaptureFrameSink {
public:
    explicit ScreencastTrackSource(std::shared_ptr<rocc::webrtc::VideoSource> sdk_source);
    ~ScreencastTrackSource() override;

    bool AttachBackend(std::unique_ptr<ICaptureBackend> backend, int width, int height, int fps);
    void StopBackend();

    std::shared_ptr<rocc::webrtc::VideoSource> SdkSource() const { return sdk_source_; }
    std::uint64_t GetDeliveredFrames() const;
    std::uint64_t GetDroppedFrames() const;

    void OnCapturedFrame(const rocc::webrtc::VideoFrame& frame) override;
    void OnCapturedFrameBuffer(
        const std::shared_ptr<const rocc::webrtc::VideoFrameBuffer>& buffer,
        int64_t timestamp_us) override;
    void OnCapturedFrameView(const rocc::webrtc::VideoFrameView& view) override;

private:
    std::shared_ptr<rocc::webrtc::VideoSource> sdk_source_;
    std::unique_ptr<ICaptureBackend> backend_;
};

// Deterministic high-contrast console pattern generator (1080p/4K CI & interop testing).
class SyntheticPatternCaptureBackend final : public ICaptureBackend {
public:
    SyntheticPatternCaptureBackend() = default;
    ~SyntheticPatternCaptureBackend() override;

    bool Start(int width, int height, int fps, ICaptureFrameSink* sink) override;
    void Stop() override;
    std::string Name() const override { return "SyntheticPattern"; }

private:
    void RenderLoop();

    int width_{1920};
    int height_{1080};
    int fps_{30};
    ICaptureFrameSink* sink_{nullptr};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

#ifdef _WIN32
// Windows camera capture backend via Media Foundation (IMFSourceReader).
class WinCameraCaptureBackend final : public ICaptureBackend {
public:
    explicit WinCameraCaptureBackend(size_t device_index = 0);
    ~WinCameraCaptureBackend() override;

    bool Start(int width, int height, int fps, ICaptureFrameSink* sink) override;
    void Stop() override;
    std::string Name() const override { return "WinMediaFoundationCamera"; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Windows screen capture backend via DXGI Desktop Duplication (IDXGIOutputDuplication).
class WinScreenCaptureBackend final : public ICaptureBackend {
public:
    explicit WinScreenCaptureBackend(size_t display_index = 0);
    ~WinScreenCaptureBackend() override;

    bool Start(int width, int height, int fps, ICaptureFrameSink* sink) override;
    void Stop() override;
    std::string Name() const override { return "WinDxgiScreen"; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif

} // namespace webrtc_demo
