#include "capture_source.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>

namespace webrtc_demo {
namespace {

int64_t NowSteadyMicros() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return us > 0 ? us : 1;
}

} // namespace

ScreencastTrackSource::ScreencastTrackSource(
    std::shared_ptr<rocc::webrtc::VideoSource> sdk_source,
    bool enable_mailbox)
    : sdk_source_(std::move(sdk_source)), enable_mailbox_(enable_mailbox) {}

ScreencastTrackSource::~ScreencastTrackSource() {
    StopBackend();
}

void ScreencastTrackSource::StartSubmitLoop() {
    if (!enable_mailbox_ || submit_running_.exchange(true)) return;
    submit_thread_ = std::thread([this]() {
        QueuedItem item;
        int64_t ts_us = 0;
        while (mailbox_.WaitTake(item, ts_us, submit_running_)) {
            const int64_t now_us = NowSteadyMicros();
            if (ts_us > 0 && now_us >= ts_us) {
                last_frame_age_us_.store(static_cast<uint64_t>(now_us - ts_us),
                                         std::memory_order_relaxed);
            }
            if (!sdk_source_) continue;
            if (item.buffer) {
                (void)sdk_source_->PushFrame(item.buffer, item.timestamp_us);
            } else if (item.cpu_frame) {
                (void)sdk_source_->PushFrame(*item.cpu_frame);
            }
            item = QueuedItem{};
        }
    });
}

void ScreencastTrackSource::StopSubmitLoop() {
    submit_running_.store(false, std::memory_order_release);
    mailbox_.NotifyAll();
    if (submit_thread_.joinable()) {
        submit_thread_.join();
    }
    mailbox_.Reset();
}

bool ScreencastTrackSource::AttachBackend(std::unique_ptr<ICaptureBackend> backend,
                                          int width,
                                          int height,
                                          int fps) {
    StopBackend();
    backend_ = std::move(backend);
    if (!backend_ || !sdk_source_) {
        return false;
    }
    StartSubmitLoop();
    const bool is_screencast = sdk_source_->Config().is_screencast;
    std::cout << "[Capture] Starting backend=" << backend_->Name()
              << " (" << width << "x" << height << "@" << fps << "fps"
              << ", screencast=" << (is_screencast ? "true" : "false")
              << ", mailbox=" << (enable_mailbox_ ? "latest-wins-1" : "direct") << ")"
              << std::endl;
    const bool ok = backend_->Start(width, height, fps, this);
    if (!ok) {
        StopSubmitLoop();
    }
    return ok;
}

void ScreencastTrackSource::StopBackend() {
    if (backend_) {
        backend_->Stop();
        backend_.reset();
    }
    StopSubmitLoop();
}

std::uint64_t ScreencastTrackSource::GetDeliveredFrames() const {
    return sdk_source_ ? sdk_source_->DeliveredFrames() : 0;
}

std::uint64_t ScreencastTrackSource::GetDroppedFrames() const {
    return sdk_source_ ? sdk_source_->DroppedFrames() : 0;
}

std::uint64_t ScreencastTrackSource::GetMailboxOverwrites() const {
    return mailbox_.Overwrites();
}

std::uint64_t ScreencastTrackSource::GetMailboxSubmitted() const {
    return mailbox_.Consumed();
}

double ScreencastTrackSource::GetLastFrameAgeMs() const {
    return static_cast<double>(last_frame_age_us_.load(std::memory_order_relaxed)) / 1000.0;
}

void ScreencastTrackSource::OnCapturedFrame(const rocc::webrtc::VideoFrame& frame) {
    if (!sdk_source_) return;
    if (!enable_mailbox_ || !submit_running_.load(std::memory_order_acquire)) {
        (void)sdk_source_->PushFrame(frame);
        return;
    }
    auto copy = std::make_shared<rocc::webrtc::VideoFrame>(frame);
    const int64_t ts_us = frame.timestamp_us > 0 ? frame.timestamp_us : NowSteadyMicros();
    QueuedItem item;
    item.cpu_frame = std::move(copy);
    item.timestamp_us = ts_us;
    (void)mailbox_.Publish(std::move(item), ts_us);
}

void ScreencastTrackSource::OnCapturedFrameBuffer(
    const std::shared_ptr<const rocc::webrtc::VideoFrameBuffer>& buffer,
    int64_t timestamp_us) {
    if (!sdk_source_ || !buffer) return;
    if (!enable_mailbox_ || !submit_running_.load(std::memory_order_acquire)) {
        (void)sdk_source_->PushFrame(buffer, timestamp_us);
        return;
    }
    const int64_t ts_us = timestamp_us > 0 ? timestamp_us : NowSteadyMicros();
    QueuedItem item;
    item.buffer = buffer;
    item.timestamp_us = ts_us;
    (void)mailbox_.Publish(std::move(item), ts_us);
}

void ScreencastTrackSource::OnCapturedFrameView(const rocc::webrtc::VideoFrameView& view) {
    if (!sdk_source_) return;
    if (!enable_mailbox_ || !submit_running_.load(std::memory_order_acquire)) {
        (void)sdk_source_->PushFrame(view);
        return;
    }
    if (auto buf = rocc::webrtc::VideoFrameBuffer::CopyFrom(view)) {
        OnCapturedFrameBuffer(std::move(buf), view.timestamp_us);
    }
}

// -----------------------------------------------------------------------------
// SyntheticPatternCaptureBackend
// -----------------------------------------------------------------------------

SyntheticPatternCaptureBackend::~SyntheticPatternCaptureBackend() {
    Stop();
}

bool SyntheticPatternCaptureBackend::Start(int width,
                                           int height,
                                           int fps,
                                           ICaptureFrameSink* sink) {
    Stop();
    if (!sink || width <= 0 || height <= 0 || fps <= 0) {
        return false;
    }
    width_ = width;
    height_ = height;
    fps_ = fps;
    sink_ = sink;
    running_ = true;
    worker_ = std::thread(&SyntheticPatternCaptureBackend::RenderLoop, this);
    return true;
}

void SyntheticPatternCaptureBackend::Stop() {
    running_ = false;
    if (worker_.joinable()) {
        worker_.join();
    }
    sink_ = nullptr;
}

void SyntheticPatternCaptureBackend::RenderLoop() {
    const auto frame_interval = std::chrono::microseconds(1000000 / std::max(1, fps_));
    auto next_tick = std::chrono::steady_clock::now();
    std::uint64_t frame_idx = 0;

    auto frame = rocc::webrtc::VideoFrame::CreateI420(width_, height_, NowSteadyMicros());

    while (running_) {
        frame.timestamp_us = NowSteadyMicros();
        uint8_t* y_plane = frame.MutablePlaneY();
        const int y_stride = frame.stride_y;

        // Dark charcoal background with crisp 128px diagnostic grid lines.
        for (int y = 0; y < height_; ++y) {
            uint8_t* row = y_plane + y * y_stride;
            if (y % 128 == 0) {
                std::memset(row, 180, static_cast<size_t>(width_));
            } else {
                std::memset(row, 24, static_cast<size_t>(width_));
                for (int x = 0; x < width_; x += 128) {
                    row[x] = 180;
                }
            }
        }

        // Moving crosshair bar.
        const int bar_x = static_cast<int>((frame_idx * 8) % std::max(1, width_ - 32));
        for (int y = 0; y < height_; ++y) {
            uint8_t* row = y_plane + y * y_stride;
            for (int dx = 0; dx < 8 && (bar_x + dx) < width_; ++dx) {
                row[bar_x + dx] = 235;
            }
        }

        const int uv_height = (height_ + 1) / 2;
        const int uv_width = (width_ + 1) / 2;
        uint8_t* u_plane = frame.MutablePlaneU();
        uint8_t* v_plane = frame.MutablePlaneV();
        for (int y = 0; y < uv_height; ++y) {
            std::memset(u_plane + y * frame.stride_u, 128, static_cast<size_t>(uv_width));
            std::memset(v_plane + y * frame.stride_v, 128, static_cast<size_t>(uv_width));
        }

        if (sink_) {
            sink_->OnCapturedFrame(frame);
        }
        ++frame_idx;

        next_tick += frame_interval;
        auto now = std::chrono::steady_clock::now();
        if (next_tick > now) {
            std::this_thread::sleep_until(next_tick);
        } else {
            next_tick = now;
        }
    }
}

} // namespace webrtc_demo
