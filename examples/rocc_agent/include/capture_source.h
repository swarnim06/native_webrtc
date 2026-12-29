#pragma once

#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_source.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace webrtc_demo {

// Bounded 1-slot overwriting mailbox decoupling capture threads from synchronous
// VideoSource::PushFrame() conversion/encoder backpressure (latest-frame-wins).
template <typename ItemT>
class LatestFrameMailbox {
public:
    bool Publish(ItemT item, int64_t capture_ts_us = 0) {
        bool overwrote = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (has_item_) {
                overwrote = true;
                ++overwrites_;
            }
            item_ = std::move(item);
            capture_ts_us_ = capture_ts_us;
            has_item_ = true;
            ++published_;
        }
        cv_.notify_one();
        return overwrote;
    }

    bool WaitTake(ItemT& out_item, int64_t& out_ts_us, const std::atomic<bool>& running) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&]() { return has_item_ || !running.load(std::memory_order_acquire); });
        if (!has_item_) return false;
        out_item = std::move(item_);
        out_ts_us = capture_ts_us_;
        has_item_ = false;
        ++consumed_;
        return true;
    }

    void NotifyAll() { cv_.notify_all(); }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        item_ = ItemT{};
        capture_ts_us_ = 0;
        has_item_ = false;
    }

    uint64_t Published() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return published_;
    }
    uint64_t Consumed() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return consumed_;
    }
    uint64_t Overwrites() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return overwrites_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    ItemT item_{};
    int64_t capture_ts_us_{0};
    bool has_item_{false};
    uint64_t published_{0};
    uint64_t consumed_{0};
    uint64_t overwrites_{0};
};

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

// Wraps rocc::webrtc::VideoSource and manages an active ICaptureBackend with a
// bounded 1-slot latest-frame-wins mailbox so capture never blocks on encoding.
class ScreencastTrackSource final : public ICaptureFrameSink {
public:
    explicit ScreencastTrackSource(std::shared_ptr<rocc::webrtc::VideoSource> sdk_source,
                                   bool enable_mailbox = true);
    ~ScreencastTrackSource() override;

    bool AttachBackend(std::unique_ptr<ICaptureBackend> backend, int width, int height, int fps);
    void StopBackend();

    std::shared_ptr<rocc::webrtc::VideoSource> SdkSource() const { return sdk_source_; }
    std::uint64_t GetDeliveredFrames() const;
    std::uint64_t GetDroppedFrames() const;
    std::uint64_t GetMailboxOverwrites() const;
    std::uint64_t GetMailboxSubmitted() const;
    double GetLastFrameAgeMs() const;

    void OnCapturedFrame(const rocc::webrtc::VideoFrame& frame) override;
    void OnCapturedFrameBuffer(
        const std::shared_ptr<const rocc::webrtc::VideoFrameBuffer>& buffer,
        int64_t timestamp_us) override;
    void OnCapturedFrameView(const rocc::webrtc::VideoFrameView& view) override;

private:
    struct QueuedItem {
        std::shared_ptr<const rocc::webrtc::VideoFrameBuffer> buffer;
        std::shared_ptr<rocc::webrtc::VideoFrame> cpu_frame;
        int64_t timestamp_us{0};
    };

    void StartSubmitLoop();
    void StopSubmitLoop();

    std::shared_ptr<rocc::webrtc::VideoSource> sdk_source_;
    std::unique_ptr<ICaptureBackend> backend_;
    bool enable_mailbox_{true};
    std::atomic<bool> submit_running_{false};
    std::thread submit_thread_;
    LatestFrameMailbox<QueuedItem> mailbox_;
    std::atomic<uint64_t> last_frame_age_us_{0};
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
