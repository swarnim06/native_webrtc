#include "capture_source.h"
#include "vcm_capturer.h"

#include "api/video/i420_buffer.h"
#include "libyuv/scale.h"
#include "rtc_base/time_utils.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>

namespace webrtc_demo {

ScreencastTrackSource::ScreencastTrackSource(bool is_screencast)
    : is_screencast_(is_screencast) {}

bool ScreencastTrackSource::AttachBackend(std::unique_ptr<ICaptureBackend> backend,
                                          int width,
                                          int height,
                                          int fps) {
    StopBackend();
    backend_ = std::move(backend);
    if (!backend_) {
        return false;
    }
    std::cout << "[Capture] Starting backend=" << backend_->Name()
              << " (" << width << "x" << height << "@" << fps << "fps"
              << ", screencast=" << (is_screencast_ ? "true" : "false") << ")" << std::endl;
    return backend_->Start(width, height, fps, this);
}

void ScreencastTrackSource::StopBackend() {
    if (backend_) {
        backend_->Stop();
        backend_.reset();
    }
}

void ScreencastTrackSource::OnFrame(const webrtc::VideoFrame& frame) {
    int adapted_width = 0;
    int adapted_height = 0;
    int crop_width = 0;
    int crop_height = 0;
    int crop_x = 0;
    int crop_y = 0;

    if (!AdaptFrame(frame.width(), frame.height(), frame.timestamp_us(),
                    &adapted_width, &adapted_height,
                    &crop_width, &crop_height, &crop_x, &crop_y)) {
        dropped_frames_.fetch_add(1, std::memory_order_relaxed);
        OnFrameDropped();
        return;
    }

    if (adapted_width == frame.width() && adapted_height == frame.height() &&
        crop_width == frame.width() && crop_height == frame.height() &&
        crop_x == 0 && crop_y == 0) {
        delivered_frames_.fetch_add(1, std::memory_order_relaxed);
        AdaptedVideoTrackSource::OnFrame(frame);
        return;
    }

    auto src_i420 = frame.video_frame_buffer()->ToI420();
    if (!src_i420) {
        dropped_frames_.fetch_add(1, std::memory_order_relaxed);
        OnFrameDropped();
        return;
    }

    auto dst_i420 = webrtc::I420Buffer::Create(adapted_width, adapted_height);
    const int x_even = crop_x & ~1;
    const int y_even = crop_y & ~1;
    const uint8_t* src_y = src_i420->DataY() + y_even * src_i420->StrideY() + x_even;
    const uint8_t* src_u = src_i420->DataU() + (y_even / 2) * src_i420->StrideU() + (x_even / 2);
    const uint8_t* src_v = src_i420->DataV() + (y_even / 2) * src_i420->StrideV() + (x_even / 2);

    libyuv::I420Scale(
        src_y, src_i420->StrideY(),
        src_u, src_i420->StrideU(),
        src_v, src_i420->StrideV(),
        crop_width, crop_height,
        dst_i420->MutableDataY(), dst_i420->StrideY(),
        dst_i420->MutableDataU(), dst_i420->StrideU(),
        dst_i420->MutableDataV(), dst_i420->StrideV(),
        adapted_width, adapted_height,
        libyuv::kFilterBox);

    webrtc::VideoFrame adapted_frame = webrtc::VideoFrame::Builder()
        .set_video_frame_buffer(dst_i420)
        .set_timestamp_us(frame.timestamp_us())
        .set_rotation(frame.rotation())
        .build();

    delivered_frames_.fetch_add(1, std::memory_order_relaxed);
    AdaptedVideoTrackSource::OnFrame(adapted_frame);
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
                                           webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) {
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

    // Precompute chroma neutral buffer once, update luma scanline + crisp grid per frame.
    while (running_) {
        auto buffer = webrtc::I420Buffer::Create(width_, height_);
        uint8_t* y_plane = buffer->MutableDataY();
        const int y_stride = buffer->StrideY();

        // Dark charcoal radiology background with crisp 64px diagnostic grid lines.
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

        // Sharp moving crosshair bar + high-contrast text-like ruler ticks.
        const int bar_x = static_cast<int>((frame_idx * 8) % std::max(1, width_ - 32));
        for (int y = 0; y < height_; ++y) {
            uint8_t* row = y_plane + y * y_stride;
            for (int dx = 0; dx < 8 && (bar_x + dx) < width_; ++dx) {
                row[bar_x + dx] = 235;
            }
        }

        // Neutral grayscale UV planes (128).
        const int uv_height = (height_ + 1) / 2;
        const int uv_width = (width_ + 1) / 2;
        for (int y = 0; y < uv_height; ++y) {
            std::memset(buffer->MutableDataU() + y * buffer->StrideU(), 128, static_cast<size_t>(uv_width));
            std::memset(buffer->MutableDataV() + y * buffer->StrideV(), 128, static_cast<size_t>(uv_width));
        }

        webrtc::VideoFrame frame = webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(buffer)
            .set_timestamp_us(webrtc::TimeMicros())
            .set_rotation(webrtc::kVideoRotation_0)
            .build();

        if (sink_) {
            sink_->OnFrame(frame);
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

// -----------------------------------------------------------------------------
// VcmCaptureBackend
// -----------------------------------------------------------------------------

VcmCaptureBackend::VcmCaptureBackend(size_t device_index)
    : device_index_(device_index) {}

VcmCaptureBackend::~VcmCaptureBackend() {
    Stop();
}

bool VcmCaptureBackend::Start(int width,
                              int height,
                              int fps,
                              webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) {
    Stop();
    if (!sink) {
        return false;
    }
    vcm_ = VcmCapturer::Create(static_cast<size_t>(width),
                               static_cast<size_t>(height),
                               static_cast<size_t>(fps),
                               device_index_);
    if (!vcm_) {
        std::cerr << "[Capture] Failed to open VCM device index " << device_index_ << std::endl;
        return false;
    }
    sink_ = sink;
    vcm_->AddOrUpdateSink(sink_, webrtc::VideoSinkWants());
    return vcm_->StartCapture();
}

void VcmCaptureBackend::Stop() {
    if (vcm_) {
        if (sink_) {
            vcm_->RemoveSink(sink_);
        }
        vcm_->StopCapture();
        vcm_ = nullptr;
    }
    sink_ = nullptr;
}

} // namespace webrtc_demo
