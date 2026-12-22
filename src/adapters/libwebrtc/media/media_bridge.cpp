#include "adapters/libwebrtc/native_bridge.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "adapters/libwebrtc/native_rtc_error.h"
#include "platform/common/abi_compat.h"

#include "api/audio/audio_device.h"
#include "api/audio/audio_device_defines.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio/create_audio_device_module.h"
#include "api/audio_options.h"
#include "api/environment/environment_factory.h"
#include "api/make_ref_counted.h"
#include "api/notifier.h"
#include "api/priority.h"
#include "api/rtp_parameters.h"
#include "api/video/adapted_video_track_source.h"
#include "api/video/i420_buffer.h"
#include "api/video/nv12_buffer.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "libyuv/convert.h"
#include "libyuv/convert_argb.h"
#include "libyuv/scale.h"
#include "libyuv/scale_argb.h"
#include "modules/audio_device/include/audio_device_default.h"
#include "rtc_base/time_utils.h"

#ifdef __APPLE__
#include "platform/macos/mac_codec_factory.h"
#elif defined(_WIN32)
#include "platform/windows/win_codec_factory.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace rocc::webrtc::internal {
namespace {

using Error = NativeStatus;
using ErrorCode = NativeErrorCode;
using MediaKind = NativeMediaKind;
using PixelFormat = NativePixelFormat;
using TrackState = NativeTrackState;
using VideoContentHint = NativeVideoContentHint;
using AudioInputMode = NativeAudioInputMode;
using TransceiverDirection = NativeTransceiverDirection;
using DegradationPreference = NativeDegradationPreference;

::webrtc::VideoRotation ToNativeRotation(int rotation_deg) {
    switch (rotation_deg) {
        case 90: return ::webrtc::kVideoRotation_90;
        case 180: return ::webrtc::kVideoRotation_180;
        case 270: return ::webrtc::kVideoRotation_270;
        default: return ::webrtc::kVideoRotation_0;
    }
}

::webrtc::MediaType ToNativeMediaType(int kind) {
    return (static_cast<MediaKind>(kind) == MediaKind::Audio) ? ::webrtc::MediaType::AUDIO
                                                              : ::webrtc::MediaType::VIDEO;
}

MediaKind FromNativeMediaType(::webrtc::MediaType t) {
    return (t == ::webrtc::MediaType::AUDIO) ? MediaKind::Audio : MediaKind::Video;
}

::webrtc::RtpTransceiverDirection ToNativeDirection(int dir) {
    switch (static_cast<TransceiverDirection>(dir)) {
        case TransceiverDirection::SendRecv: return ::webrtc::RtpTransceiverDirection::kSendRecv;
        case TransceiverDirection::SendOnly: return ::webrtc::RtpTransceiverDirection::kSendOnly;
        case TransceiverDirection::RecvOnly: return ::webrtc::RtpTransceiverDirection::kRecvOnly;
        case TransceiverDirection::Inactive: return ::webrtc::RtpTransceiverDirection::kInactive;
        case TransceiverDirection::Stopped: return ::webrtc::RtpTransceiverDirection::kStopped;
    }
    return ::webrtc::RtpTransceiverDirection::kSendRecv;
}

TransceiverDirection FromNativeDirection(::webrtc::RtpTransceiverDirection dir) {
    switch (dir) {
        case ::webrtc::RtpTransceiverDirection::kSendRecv: return TransceiverDirection::SendRecv;
        case ::webrtc::RtpTransceiverDirection::kSendOnly: return TransceiverDirection::SendOnly;
        case ::webrtc::RtpTransceiverDirection::kRecvOnly: return TransceiverDirection::RecvOnly;
        case ::webrtc::RtpTransceiverDirection::kInactive: return TransceiverDirection::Inactive;
        case ::webrtc::RtpTransceiverDirection::kStopped: return TransceiverDirection::Stopped;
    }
    return TransceiverDirection::SendRecv;
}

#ifndef __APPLE__
std::string ToUpperAscii(const std::string& input) {
    std::string out = input;
    for (char& ch : out) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return out;
}

::webrtc::DegradationPreference ToNativeDegradation(int pref) {
    switch (static_cast<DegradationPreference>(pref)) {
        case DegradationPreference::Disabled:
            return ::webrtc::DegradationPreference::DISABLED;
        case DegradationPreference::MaintainFramerate:
            return ::webrtc::DegradationPreference::MAINTAIN_FRAMERATE;
        case DegradationPreference::MaintainResolution:
            return ::webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
        case DegradationPreference::Balanced:
            return ::webrtc::DegradationPreference::BALANCED;
    }
    return ::webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
}
#endif

void ApplyEncodingSpec(const NativeEncodingSpec& spec, ::webrtc::RtpEncodingParameters& dst) {
    dst.active = spec.active;
    if (spec.max_bitrate_bps > 0) {
        dst.max_bitrate_bps = spec.max_bitrate_bps;
    } else {
        dst.max_bitrate_bps.reset();
    }
    if (spec.min_bitrate_bps > 0) {
        dst.min_bitrate_bps = spec.min_bitrate_bps;
    } else {
        dst.min_bitrate_bps.reset();
    }
    if (spec.max_framerate > 0.0) {
        dst.max_framerate = spec.max_framerate;
    } else {
        dst.max_framerate.reset();
    }
    if (spec.scale_resolution_down_by >= 1.0) {
        dst.scale_resolution_down_by = spec.scale_resolution_down_by;
    } else {
        dst.scale_resolution_down_by.reset();
    }
}

::webrtc::RtpTransceiverInit BuildNativeTransceiverInit(const NativeTransceiverInitSpec* spec) {
    ::webrtc::RtpTransceiverInit init;
    if (!spec) return init;
    init.direction = ToNativeDirection(spec->direction);
    for (size_t i = 0; i < spec->stream_id_count; ++i) {
        if (spec->stream_ids && spec->stream_ids[i]) {
            init.stream_ids.emplace_back(spec->stream_ids[i]);
        }
    }
    for (size_t i = 0; i < spec->encoding_count; ++i) {
        ::webrtc::RtpEncodingParameters enc;
        ApplyEncodingSpec(spec->encodings[i], enc);
        init.send_encodings.push_back(std::move(enc));
    }
    return init;
}

constexpr size_t kMaxPooledVideoSlots = 12;
constexpr size_t kMaxPooledVideoBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxTotalPooledVideoBytes = 192u * 1024u * 1024u;

void CopyPlaneRows(const uint8_t* src,
                   int src_stride,
                   uint8_t* dst,
                   int dst_stride,
                   int row_bytes,
                   int rows) {
    if (!src || !dst || row_bytes <= 0 || rows <= 0) return;
    if (src_stride == row_bytes && dst_stride == row_bytes) {
        std::memcpy(dst, src, static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
        return;
    }
    for (int r = 0; r < rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * static_cast<size_t>(dst_stride),
                    src + static_cast<size_t>(r) * static_cast<size_t>(src_stride),
                    static_cast<size_t>(row_bytes));
    }
}

struct SdkPooledSlot {
    std::vector<uint8_t> bytes;
};

class SdkVideoFramePool : public std::enable_shared_from_this<SdkVideoFramePool> {
public:
    std::unique_ptr<SdkPooledSlot> Acquire(size_t required_bytes) {
        std::unique_ptr<SdkPooledSlot> slot;
        {
            std::lock_guard<std::mutex> lock(mu_);
            // Pick the smallest cached slot that already satisfies required_bytes
            // so small Call frames never get inflated into 1080p/4K allocations.
            size_t best_idx = slots_.size();
            size_t best_cap = (std::numeric_limits<size_t>::max)();
            for (size_t i = 0; i < slots_.size(); ++i) {
                const size_t cap = slots_[i]->bytes.capacity();
                if (cap >= required_bytes && cap < best_cap) {
                    best_idx = i;
                    best_cap = cap;
                }
            }
            if (best_idx < slots_.size()) {
                slot = std::move(slots_[best_idx]);
                total_pooled_bytes_ -= slot->bytes.capacity();
                slots_.erase(slots_.begin() + static_cast<ptrdiff_t>(best_idx));
            }
        }
        if (!slot) {
            slot = std::make_unique<SdkPooledSlot>();
        }
        if (slot->bytes.size() < required_bytes) {
            slot->bytes.resize(required_bytes);
        }
        return slot;
    }

    void Release(std::unique_ptr<SdkPooledSlot> slot) {
        if (!slot) return;
        const size_t cap = slot->bytes.capacity();
        if (cap == 0 || cap > kMaxPooledVideoBytes) return;
        std::lock_guard<std::mutex> lock(mu_);
        if (slots_.size() < kMaxPooledVideoSlots &&
            total_pooled_bytes_ <= kMaxTotalPooledVideoBytes - cap) {
            total_pooled_bytes_ += cap;
            slots_.push_back(std::move(slot));
        }
    }

private:
    std::mutex mu_;
    std::vector<std::unique_ptr<SdkPooledSlot>> slots_;
    size_t total_pooled_bytes_{0};
};

class PooledI420Buffer : public ::webrtc::I420BufferInterface {
public:
    static ::webrtc::scoped_refptr<PooledI420Buffer> Create(
        std::shared_ptr<SdkVideoFramePool> pool, int width, int height) {
        if (width <= 0 || height <= 0) return nullptr;
        const int uv_w = (width + 1) / 2;
        const int uv_h = (height + 1) / 2;
        const size_t y_bytes = static_cast<size_t>(width) * static_cast<size_t>(height);
        const size_t uv_bytes = static_cast<size_t>(uv_w) * static_cast<size_t>(uv_h);
        if (y_bytes > (std::numeric_limits<size_t>::max)() - uv_bytes * 2) return nullptr;
        const size_t total = y_bytes + uv_bytes * 2;
        auto slot = pool ? pool->Acquire(total) : std::make_unique<SdkPooledSlot>();
        if (slot->bytes.size() < total) slot->bytes.resize(total);
        return ::webrtc::make_ref_counted<PooledI420Buffer>(
            std::move(pool), std::move(slot), width, height, width, uv_w, uv_w, y_bytes, y_bytes + uv_bytes);
    }

    PooledI420Buffer(std::shared_ptr<SdkVideoFramePool> pool,
                     std::unique_ptr<SdkPooledSlot> slot,
                     int width,
                     int height,
                     int sy,
                     int su,
                     int sv,
                     size_t u_off,
                     size_t v_off)
        : pool_(std::move(pool)),
          slot_(std::move(slot)),
          width_(width),
          height_(height),
          sy_(sy),
          su_(su),
          sv_(sv),
          u_off_(u_off),
          v_off_(v_off) {}

    int width() const override { return width_; }
    int height() const override { return height_; }
    const uint8_t* DataY() const override { return slot_->bytes.data(); }
    const uint8_t* DataU() const override { return slot_->bytes.data() + u_off_; }
    const uint8_t* DataV() const override { return slot_->bytes.data() + v_off_; }
    int StrideY() const override { return sy_; }
    int StrideU() const override { return su_; }
    int StrideV() const override { return sv_; }

    uint8_t* MutableDataY() { return slot_->bytes.data(); }
    uint8_t* MutableDataU() { return slot_->bytes.data() + u_off_; }
    uint8_t* MutableDataV() { return slot_->bytes.data() + v_off_; }

protected:
    ~PooledI420Buffer() override {
        if (pool_ && slot_) {
            pool_->Release(std::move(slot_));
        }
    }

private:
    std::shared_ptr<SdkVideoFramePool> pool_;
    std::unique_ptr<SdkPooledSlot> slot_;
    int width_;
    int height_;
    int sy_;
    int su_;
    int sv_;
    size_t u_off_;
    size_t v_off_;
};

class PooledNV12Buffer : public ::webrtc::NV12BufferInterface {
public:
    static ::webrtc::scoped_refptr<PooledNV12Buffer> Create(
        std::shared_ptr<SdkVideoFramePool> pool, int width, int height) {
        if (width <= 0 || height <= 0) return nullptr;
        const int suv = ((width + 1) / 2) * 2;
        const int uv_h = (height + 1) / 2;
        const size_t y_bytes = static_cast<size_t>(width) * static_cast<size_t>(height);
        const size_t uv_bytes = static_cast<size_t>(suv) * static_cast<size_t>(uv_h);
        if (y_bytes > (std::numeric_limits<size_t>::max)() - uv_bytes) return nullptr;
        const size_t total = y_bytes + uv_bytes;
        auto slot = pool ? pool->Acquire(total) : std::make_unique<SdkPooledSlot>();
        if (slot->bytes.size() < total) slot->bytes.resize(total);
        return ::webrtc::make_ref_counted<PooledNV12Buffer>(
            std::move(pool), std::move(slot), width, height, width, suv, y_bytes);
    }

    PooledNV12Buffer(std::shared_ptr<SdkVideoFramePool> pool,
                     std::unique_ptr<SdkPooledSlot> slot,
                     int width,
                     int height,
                     int sy,
                     int suv,
                     size_t uv_off)
        : pool_(std::move(pool)),
          slot_(std::move(slot)),
          width_(width),
          height_(height),
          sy_(sy),
          suv_(suv),
          uv_off_(uv_off) {}

    int width() const override { return width_; }
    int height() const override { return height_; }
    int StrideY() const override { return sy_; }
    int StrideUV() const override { return suv_; }
    const uint8_t* DataY() const override { return slot_->bytes.data(); }
    const uint8_t* DataUV() const override { return slot_->bytes.data() + uv_off_; }

    uint8_t* MutableDataY() { return slot_->bytes.data(); }
    uint8_t* MutableDataUV() { return slot_->bytes.data() + uv_off_; }

    ::webrtc::scoped_refptr<::webrtc::I420BufferInterface> ToI420() override {
        auto i420 = PooledI420Buffer::Create(pool_, width_, height_);
        if (!i420) return nullptr;
        libyuv::NV12ToI420(DataY(), sy_, DataUV(), suv_,
                           i420->MutableDataY(), i420->StrideY(),
                           i420->MutableDataU(), i420->StrideU(),
                           i420->MutableDataV(), i420->StrideV(),
                           width_, height_);
        return i420;
    }

protected:
    ~PooledNV12Buffer() override {
        if (pool_ && slot_) {
            pool_->Release(std::move(slot_));
        }
    }

private:
    std::shared_ptr<SdkVideoFramePool> pool_;
    std::unique_ptr<SdkPooledSlot> slot_;
    int width_;
    int height_;
    int sy_;
    int suv_;
    size_t uv_off_;
};

class RetainedExternalI420Buffer : public ::webrtc::I420BufferInterface {
public:
    RetainedExternalI420Buffer(int width,
                               int height,
                               const uint8_t* y,
                               int sy,
                               const uint8_t* u,
                               int su,
                               const uint8_t* v,
                               int sv,
                               void* token,
                               void (*release_fn)(void*))
        : width_(width),
          height_(height),
          y_(y),
          sy_(sy),
          u_(u),
          su_(su),
          v_(v),
          sv_(sv),
          token_(token),
          release_fn_(release_fn) {}

    int width() const override { return width_; }
    int height() const override { return height_; }
    const uint8_t* DataY() const override { return y_; }
    const uint8_t* DataU() const override { return u_; }
    const uint8_t* DataV() const override { return v_; }
    int StrideY() const override { return sy_; }
    int StrideU() const override { return su_; }
    int StrideV() const override { return sv_; }

protected:
    ~RetainedExternalI420Buffer() override {
        if (release_fn_ && token_) {
            release_fn_(token_);
        }
    }

private:
    int width_;
    int height_;
    const uint8_t* y_;
    int sy_;
    const uint8_t* u_;
    int su_;
    const uint8_t* v_;
    int sv_;
    void* token_;
    void (*release_fn_)(void*);
};

class RetainedExternalNV12Buffer : public ::webrtc::NV12BufferInterface {
public:
    RetainedExternalNV12Buffer(std::shared_ptr<SdkVideoFramePool> pool,
                               int width,
                               int height,
                               const uint8_t* y,
                               int sy,
                               const uint8_t* uv,
                               int suv,
                               void* token,
                               void (*release_fn)(void*))
        : pool_(std::move(pool)),
          width_(width),
          height_(height),
          y_(y),
          sy_(sy),
          uv_(uv),
          suv_(suv),
          token_(token),
          release_fn_(release_fn) {}

    int width() const override { return width_; }
    int height() const override { return height_; }
    int StrideY() const override { return sy_; }
    int StrideUV() const override { return suv_; }
    const uint8_t* DataY() const override { return y_; }
    const uint8_t* DataUV() const override { return uv_; }

    ::webrtc::scoped_refptr<::webrtc::I420BufferInterface> ToI420() override {
        auto i420 = PooledI420Buffer::Create(pool_, width_, height_);
        if (!i420) return nullptr;
        libyuv::NV12ToI420(y_, sy_, uv_, suv_,
                           i420->MutableDataY(), i420->StrideY(),
                           i420->MutableDataU(), i420->StrideU(),
                           i420->MutableDataV(), i420->StrideV(),
                           width_, height_);
        return i420;
    }

protected:
    ~RetainedExternalNV12Buffer() override {
        if (release_fn_ && token_) {
            release_fn_(token_);
        }
    }

private:
    std::shared_ptr<SdkVideoFramePool> pool_;
    int width_;
    int height_;
    const uint8_t* y_;
    int sy_;
    const uint8_t* uv_;
    int suv_;
    void* token_;
    void (*release_fn_)(void*);
};

class SdkVideoTrackSource : public ::webrtc::AdaptedVideoTrackSource {
public:
    SdkVideoTrackSource(bool is_screencast, bool needs_denoising)
        : is_screencast_(is_screencast),
          needs_denoising_(needs_denoising),
          frame_pool_(std::make_shared<SdkVideoFramePool>()) {}

    bool is_screencast() const override { return is_screencast_; }
    std::optional<bool> needs_denoising() const override { return needs_denoising_; }
    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }

    Error PushRawFrame(int width,
                       int height,
                       int pixel_format,
                       int rotation_deg,
                       int64_t timestamp_us,
                       const uint8_t* data,
                       size_t data_size,
                       int stride_y,
                       int stride_u,
                       int stride_v) {
        constexpr int kMaxInt = (std::numeric_limits<int>::max)();
        if (width <= 0 || height <= 0 || width > kMaxInt - 1 || height > kMaxInt - 1 ||
            !data || data_size == 0) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrame dimensions or buffer");
        }
        const auto fmt = static_cast<PixelFormat>(pixel_format);
        if (fmt == PixelFormat::NV12) {
            const int sy = (stride_y > 0) ? stride_y : width;
            const int even_w = ((width + 1) / 2) * 2;
            const int uv_h = (height + 1) / 2;
            const int su = (stride_u > 0) ? stride_u : even_w;
            if (sy < width || su < even_w) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid NV12 stride");
            }
            const size_t y_bytes = static_cast<size_t>(sy) * static_cast<size_t>(height);
            const size_t uv_bytes = static_cast<size_t>(su) * static_cast<size_t>(uv_h);
            if (y_bytes > (std::numeric_limits<size_t>::max)() - uv_bytes ||
                data_size < y_bytes + uv_bytes) {
                return Error::Make(ErrorCode::InvalidArgument, "NV12 buffer smaller than planes");
            }
            return PushView(width, height, pixel_format, rotation_deg, timestamp_us,
                            data, data + y_bytes, nullptr, sy, su, 0, data_size,
                            nullptr, nullptr, nullptr);
        }
        if (fmt == PixelFormat::I420) {
            const int sy = (stride_y > 0) ? stride_y : width;
            const int uv_w = (width + 1) / 2;
            const int uv_h = (height + 1) / 2;
            const int su = (stride_u > 0) ? stride_u : uv_w;
            const int sv = (stride_v > 0) ? stride_v : uv_w;
            if (sy < width || su < uv_w || sv < uv_w) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid I420 stride");
            }
            const size_t y_bytes = static_cast<size_t>(sy) * static_cast<size_t>(height);
            const size_t u_bytes = static_cast<size_t>(su) * static_cast<size_t>(uv_h);
            const size_t v_bytes = static_cast<size_t>(sv) * static_cast<size_t>(uv_h);
            if (y_bytes > (std::numeric_limits<size_t>::max)() - u_bytes ||
                (y_bytes + u_bytes) > (std::numeric_limits<size_t>::max)() - v_bytes ||
                data_size < y_bytes + u_bytes + v_bytes) {
                return Error::Make(ErrorCode::InvalidArgument, "I420 buffer smaller than planes");
            }
            return PushView(width, height, pixel_format, rotation_deg, timestamp_us,
                            data, data + y_bytes, data + y_bytes + u_bytes, sy, su, sv, data_size,
                            nullptr, nullptr, nullptr);
        }
        if (fmt == PixelFormat::BGRA || fmt == PixelFormat::RGBA) {
            if (width > kMaxInt / 4) {
                return Error::Make(ErrorCode::InvalidArgument, "Packed frame width overflow");
            }
            const int src_stride = (stride_y > 0) ? stride_y : width * 4;
            if (src_stride < width * 4) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid packed frame stride");
            }
            const size_t needed = static_cast<size_t>(src_stride) * static_cast<size_t>(height);
            if (data_size < needed) {
                return Error::Make(ErrorCode::InvalidArgument, "Packed frame buffer too small");
            }
            return PushView(width, height, pixel_format, rotation_deg, timestamp_us,
                            data, nullptr, nullptr, src_stride, 0, 0, data_size,
                            nullptr, nullptr, nullptr);
        }
        return Error::Make(ErrorCode::InvalidArgument, "Unsupported PixelFormat");
    }

    Error PushView(int width,
                   int height,
                   int pixel_format,
                   int rotation_deg,
                   int64_t timestamp_us,
                   const uint8_t* plane_y,
                   const uint8_t* plane_u,
                   const uint8_t* plane_v,
                   int stride_y,
                   int stride_u,
                   int stride_v,
                   size_t total_bytes_hint,
                   void* retain_token,
                   void* (*retain_fn)(void*),
                   void (*release_fn)(void*)) {
        constexpr int kMaxInt = (std::numeric_limits<int>::max)();
        if (width <= 0 || height <= 0 || width > kMaxInt - 1 || height > kMaxInt - 1 || !plane_y) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrame dimensions or buffer");
        }
        const auto fmt = static_cast<PixelFormat>(pixel_format);
        int sy = stride_y;
        int su = stride_u;
        int sv = stride_v;

        if (fmt == PixelFormat::NV12) {
            sy = (sy > 0) ? sy : width;
            const int even_w = ((width + 1) / 2) * 2;
            const int uv_h = (height + 1) / 2;
            su = (su > 0) ? su : even_w;
            if (!plane_u || sy < width || su < even_w) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid NV12 plane or stride");
            }
            if (total_bytes_hint > 0) {
                const size_t y_bytes = static_cast<size_t>(sy) * static_cast<size_t>(height);
                const size_t uv_bytes = static_cast<size_t>(su) * static_cast<size_t>(uv_h);
                if (y_bytes > (std::numeric_limits<size_t>::max)() - uv_bytes ||
                    total_bytes_hint < y_bytes + uv_bytes) {
                    return Error::Make(ErrorCode::InvalidArgument, "NV12 buffer smaller than planes");
                }
            }
        } else if (fmt == PixelFormat::I420) {
            sy = (sy > 0) ? sy : width;
            const int uv_w = (width + 1) / 2;
            const int uv_h = (height + 1) / 2;
            su = (su > 0) ? su : uv_w;
            sv = (sv > 0) ? sv : uv_w;
            if (!plane_u || !plane_v || sy < width || su < uv_w || sv < uv_w) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid I420 plane or stride");
            }
            if (total_bytes_hint > 0) {
                const size_t y_bytes = static_cast<size_t>(sy) * static_cast<size_t>(height);
                const size_t u_bytes = static_cast<size_t>(su) * static_cast<size_t>(uv_h);
                const size_t v_bytes = static_cast<size_t>(sv) * static_cast<size_t>(uv_h);
                if (y_bytes > (std::numeric_limits<size_t>::max)() - u_bytes ||
                    (y_bytes + u_bytes) > (std::numeric_limits<size_t>::max)() - v_bytes ||
                    total_bytes_hint < y_bytes + u_bytes + v_bytes) {
                    return Error::Make(ErrorCode::InvalidArgument, "I420 buffer smaller than planes");
                }
            }
        } else if (fmt == PixelFormat::BGRA || fmt == PixelFormat::RGBA) {
            if (width > kMaxInt / 4) {
                return Error::Make(ErrorCode::InvalidArgument, "Packed frame width overflow");
            }
            sy = (sy > 0) ? sy : width * 4;
            if (sy < width * 4) {
                return Error::Make(ErrorCode::InvalidArgument, "Invalid packed frame stride");
            }
            if (total_bytes_hint > 0) {
                const size_t needed = static_cast<size_t>(sy) * static_cast<size_t>(height);
                if (total_bytes_hint < needed) {
                    return Error::Make(ErrorCode::InvalidArgument, "Packed frame buffer too small");
                }
            }
        } else {
            return Error::Make(ErrorCode::InvalidArgument, "Unsupported PixelFormat");
        }

        const int64_t ts_us = (timestamp_us > 0) ? timestamp_us : ::webrtc::TimeMicros();

        // Defer adaptation before pixel conversion, scaling, or allocation.
        int adapted_w = 0;
        int adapted_h = 0;
        int crop_w = 0;
        int crop_h = 0;
        int crop_x = 0;
        int crop_y = 0;
        if (!AdaptFrame(width,
                        height,
                        ts_us,
                        &adapted_w,
                        &adapted_h,
                        &crop_w,
                        &crop_h,
                        &crop_x,
                        &crop_y)) {
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            OnFrameDropped();
            return Error::Ok();
        }
        if (adapted_w <= 0 || adapted_h <= 0 || crop_w <= 0 || crop_h <= 0) {
            return Error::Make(ErrorCode::InternalError, "Invalid adapted frame dimensions");
        }

        const int x_even = std::max(0, crop_x & ~1);
        const int y_even = std::max(0, crop_y & ~1);
        const int safe_crop_w = std::min(crop_w, width - x_even);
        const int safe_crop_h = std::min(crop_h, height - y_even);
        if (safe_crop_w <= 0 || safe_crop_h <= 0) {
            return Error::Make(ErrorCode::InternalError, "Invalid adapted crop region");
        }
        const bool no_crop_or_scale =
            (adapted_w == width && adapted_h == height &&
             safe_crop_w == width && safe_crop_h == height &&
             x_even == 0 && y_even == 0);
        const bool crop_only = (adapted_w == safe_crop_w && adapted_h == safe_crop_h);

        ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> out_buf;

        if (fmt == PixelFormat::NV12) {
            if (no_crop_or_scale && retain_fn && retain_token) {
                if (void* retained = retain_fn(retain_token)) {
                    out_buf = ::webrtc::make_ref_counted<RetainedExternalNV12Buffer>(
                        frame_pool_, width, height, plane_y, sy, plane_u, su, retained, release_fn);
                }
            }
            if (!out_buf) {
                auto nv12 = PooledNV12Buffer::Create(frame_pool_, adapted_w, adapted_h);
                if (!nv12) {
                    return Error::Make(ErrorCode::InternalError, "Failed to allocate NV12Buffer");
                }
                const uint8_t* src_y = plane_y + static_cast<size_t>(y_even) * static_cast<size_t>(sy) + x_even;
                const uint8_t* src_uv =
                    plane_u + static_cast<size_t>(y_even / 2) * static_cast<size_t>(su) + x_even;
                if (crop_only) {
                    CopyPlaneRows(src_y, sy, nv12->MutableDataY(), nv12->StrideY(), adapted_w, adapted_h);
                    CopyPlaneRows(src_uv, su, nv12->MutableDataUV(), nv12->StrideUV(),
                                  ((adapted_w + 1) / 2) * 2, (adapted_h + 1) / 2);
                } else {
                    if (libyuv::NV12Scale(src_y, sy, src_uv, su, safe_crop_w, safe_crop_h,
                                          nv12->MutableDataY(), nv12->StrideY(),
                                          nv12->MutableDataUV(), nv12->StrideUV(),
                                          adapted_w, adapted_h, libyuv::kFilterBox) != 0) {
                        return Error::Make(ErrorCode::OperationFailed, "Failed to scale NV12 frame");
                    }
                }
                out_buf = std::move(nv12);
            }
        } else if (fmt == PixelFormat::I420) {
            if (no_crop_or_scale && retain_fn && retain_token) {
                if (void* retained = retain_fn(retain_token)) {
                    out_buf = ::webrtc::make_ref_counted<RetainedExternalI420Buffer>(
                        width, height, plane_y, sy, plane_u, su, plane_v, sv, retained, release_fn);
                }
            }
            if (!out_buf) {
                auto i420 = PooledI420Buffer::Create(frame_pool_, adapted_w, adapted_h);
                if (!i420) {
                    return Error::Make(ErrorCode::InternalError, "Failed to allocate I420Buffer");
                }
                const uint8_t* src_y = plane_y + static_cast<size_t>(y_even) * static_cast<size_t>(sy) + x_even;
                const uint8_t* src_u =
                    plane_u + static_cast<size_t>(y_even / 2) * static_cast<size_t>(su) + (x_even / 2);
                const uint8_t* src_v =
                    plane_v + static_cast<size_t>(y_even / 2) * static_cast<size_t>(sv) + (x_even / 2);
                if (crop_only) {
                    const int uv_w = (adapted_w + 1) / 2;
                    const int uv_h = (adapted_h + 1) / 2;
                    CopyPlaneRows(src_y, sy, i420->MutableDataY(), i420->StrideY(), adapted_w, adapted_h);
                    CopyPlaneRows(src_u, su, i420->MutableDataU(), i420->StrideU(), uv_w, uv_h);
                    CopyPlaneRows(src_v, sv, i420->MutableDataV(), i420->StrideV(), uv_w, uv_h);
                } else {
                    if (libyuv::I420Scale(src_y, sy, src_u, su, src_v, sv, safe_crop_w, safe_crop_h,
                                          i420->MutableDataY(), i420->StrideY(),
                                          i420->MutableDataU(), i420->StrideU(),
                                          i420->MutableDataV(), i420->StrideV(),
                                          adapted_w, adapted_h, libyuv::kFilterBox) != 0) {
                        return Error::Make(ErrorCode::OperationFailed, "Failed to scale I420 frame");
                    }
                }
                out_buf = std::move(i420);
            }
        } else {
            // BGRA / RGBA: convert cropped ROI directly into pooled I420 (and only scale if needed).
            const uint8_t* src_roi =
                plane_y + static_cast<size_t>(y_even) * static_cast<size_t>(sy) +
                static_cast<size_t>(x_even) * 4u;
            if (crop_only) {
                auto i420 = PooledI420Buffer::Create(frame_pool_, adapted_w, adapted_h);
                if (!i420) {
                    return Error::Make(ErrorCode::InternalError, "Failed to allocate I420Buffer");
                }
                const int rc = (fmt == PixelFormat::BGRA)
                                   ? libyuv::ARGBToI420(src_roi, sy,
                                                        i420->MutableDataY(), i420->StrideY(),
                                                        i420->MutableDataU(), i420->StrideU(),
                                                        i420->MutableDataV(), i420->StrideV(),
                                                        adapted_w, adapted_h)
                                   : libyuv::ABGRToI420(src_roi, sy,
                                                        i420->MutableDataY(), i420->StrideY(),
                                                        i420->MutableDataU(), i420->StrideU(),
                                                        i420->MutableDataV(), i420->StrideV(),
                                                        adapted_w, adapted_h);
                if (rc != 0) {
                    return Error::Make(ErrorCode::OperationFailed, "Failed to convert frame to I420");
                }
                out_buf = std::move(i420);
            } else {
                auto scaled = PooledI420Buffer::Create(frame_pool_, adapted_w, adapted_h);
                if (!scaled) {
                    return Error::Make(ErrorCode::InternalError, "Failed to allocate scaled I420Buffer");
                }
                // For >=2x downscales, libyuv::ARGBScale hits fast down-2 SIMD kernels
                // (2.33x faster at 2160p->1080p, 1.54x at 1080p->540p). For smaller ratios
                // (e.g. 1080p->720p), converting to I420 before scaling is faster.
                const bool prefer_argb_prescale =
                    (safe_crop_w >= adapted_w * 2) && (safe_crop_h >= adapted_h * 2);
                bool used_argb_prescale = false;
                if (prefer_argb_prescale) {
                    const size_t dst_argb_stride = static_cast<size_t>(adapted_w) * 4u;
                    const size_t dst_argb_bytes = dst_argb_stride * static_cast<size_t>(adapted_h);
                    auto argb_slot = frame_pool_
                        ? frame_pool_->Acquire(dst_argb_bytes)
                        : std::make_unique<SdkPooledSlot>();
                    if (argb_slot && argb_slot->bytes.size() < dst_argb_bytes) {
                        argb_slot->bytes.resize(dst_argb_bytes);
                    }
                    if (argb_slot && argb_slot->bytes.size() >= dst_argb_bytes &&
                        libyuv::ARGBScale(src_roi, sy, safe_crop_w, safe_crop_h,
                                          argb_slot->bytes.data(), static_cast<int>(dst_argb_stride),
                                          adapted_w, adapted_h, libyuv::kFilterBox) == 0) {
                        const int rc = (fmt == PixelFormat::BGRA)
                                           ? libyuv::ARGBToI420(argb_slot->bytes.data(),
                                                                static_cast<int>(dst_argb_stride),
                                                                scaled->MutableDataY(), scaled->StrideY(),
                                                                scaled->MutableDataU(), scaled->StrideU(),
                                                                scaled->MutableDataV(), scaled->StrideV(),
                                                                adapted_w, adapted_h)
                                           : libyuv::ABGRToI420(argb_slot->bytes.data(),
                                                                static_cast<int>(dst_argb_stride),
                                                                scaled->MutableDataY(), scaled->StrideY(),
                                                                scaled->MutableDataU(), scaled->StrideU(),
                                                                scaled->MutableDataV(), scaled->StrideV(),
                                                                adapted_w, adapted_h);
                        if (frame_pool_) frame_pool_->Release(std::move(argb_slot));
                        if (rc != 0) {
                            return Error::Make(ErrorCode::OperationFailed, "Failed to convert frame to I420");
                        }
                        used_argb_prescale = true;
                    } else if (frame_pool_ && argb_slot) {
                        frame_pool_->Release(std::move(argb_slot));
                    }
                }
                if (!used_argb_prescale) {
                    auto roi_i420 = PooledI420Buffer::Create(frame_pool_, safe_crop_w, safe_crop_h);
                    if (!roi_i420) {
                        return Error::Make(ErrorCode::InternalError, "Failed to allocate scaled I420Buffer");
                    }
                    const int rc = (fmt == PixelFormat::BGRA)
                                       ? libyuv::ARGBToI420(src_roi, sy,
                                                            roi_i420->MutableDataY(), roi_i420->StrideY(),
                                                            roi_i420->MutableDataU(), roi_i420->StrideU(),
                                                            roi_i420->MutableDataV(), roi_i420->StrideV(),
                                                            safe_crop_w, safe_crop_h)
                                       : libyuv::ABGRToI420(src_roi, sy,
                                                            roi_i420->MutableDataY(), roi_i420->StrideY(),
                                                            roi_i420->MutableDataU(), roi_i420->StrideU(),
                                                            roi_i420->MutableDataV(), roi_i420->StrideV(),
                                                            safe_crop_w, safe_crop_h);
                    if (rc != 0) {
                        return Error::Make(ErrorCode::OperationFailed, "Failed to convert frame to I420");
                    }
                    if (libyuv::I420Scale(roi_i420->DataY(), roi_i420->StrideY(),
                                          roi_i420->DataU(), roi_i420->StrideU(),
                                          roi_i420->DataV(), roi_i420->StrideV(),
                                          safe_crop_w, safe_crop_h,
                                          scaled->MutableDataY(), scaled->StrideY(),
                                          scaled->MutableDataU(), scaled->StrideU(),
                                          scaled->MutableDataV(), scaled->StrideV(),
                                          adapted_w, adapted_h, libyuv::kFilterBox) != 0) {
                        return Error::Make(ErrorCode::OperationFailed, "Failed to scale converted I420 frame");
                    }
                }
                out_buf = std::move(scaled);
            }
        }

        ::webrtc::VideoFrame out_frame = ::webrtc::VideoFrame::Builder()
                                             .set_video_frame_buffer(out_buf)
                                             .set_timestamp_us(ts_us)
                                             .set_rotation(ToNativeRotation(rotation_deg))
                                             .build();
        delivered_frames_.fetch_add(1, std::memory_order_relaxed);
        OnFrame(out_frame);
        return Error::Ok();
    }

    Error PushNative(int width,
                     int height,
                     int pixel_format,
                     int rotation_deg,
                     int64_t timestamp_us,
                     int native_type,
                     void* native_handle,
                     void* native_aux_handle,
                     void* retain_token,
                     void* (*retain_fn)(void*),
                     void (*release_fn)(void*)) {
        constexpr int kMaxInt = (std::numeric_limits<int>::max)();
        if (width <= 0 || height <= 0 || width > kMaxInt - 1 || height > kMaxInt - 1 ||
            !native_handle) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid native VideoFrame dimensions or handle");
        }
        const int64_t ts_us = (timestamp_us > 0) ? timestamp_us : ::webrtc::TimeMicros();

        int adapted_w = 0;
        int adapted_h = 0;
        int crop_w = 0;
        int crop_h = 0;
        int crop_x = 0;
        int crop_y = 0;
        if (!AdaptFrame(width,
                        height,
                        ts_us,
                        &adapted_w,
                        &adapted_h,
                        &crop_w,
                        &crop_h,
                        &crop_x,
                        &crop_y)) {
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            OnFrameDropped();
            return Error::Ok();
        }
        if (adapted_w <= 0 || adapted_h <= 0 || crop_w <= 0 || crop_h <= 0) {
            return Error::Make(ErrorCode::InternalError, "Invalid adapted frame dimensions");
        }

        const int x_even = std::max(0, crop_x & ~1);
        const int y_even = std::max(0, crop_y & ~1);
        const int safe_crop_w = std::min(crop_w, width - x_even);
        const int safe_crop_h = std::min(crop_h, height - y_even);
        if (safe_crop_w <= 0 || safe_crop_h <= 0) {
            return Error::Make(ErrorCode::InternalError, "Invalid adapted crop region");
        }

        ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> out_buf;
#ifdef __APPLE__
        (void)native_aux_handle;
        (void)retain_token;
        (void)retain_fn;
        (void)release_fn;
        if (native_type == 1 /* CvPixelBuffer */) {
            out_buf = MacWrapCvPixelBuffer(
                native_handle, adapted_w, adapted_h, safe_crop_w, safe_crop_h, x_even, y_even);
            if (!out_buf) {
                if (pixel_format == static_cast<int>(PixelFormat::NV12)) {
                    auto nv12 = PooledNV12Buffer::Create(frame_pool_, width, height);
                    if (nv12 && MacReadCvPixelBufferPlanes(
                                    native_handle,
                                    nv12->MutableDataY(),
                                    nv12->StrideY(),
                                    nv12->MutableDataUV(),
                                    nv12->StrideUV(),
                                    nullptr,
                                    0,
                                    nullptr,
                                    nullptr,
                                    nullptr)) {
                        return PushView(width, height, pixel_format, rotation_deg, ts_us,
                                        nv12->DataY(), nv12->DataUV(), nullptr,
                                        nv12->StrideY(), nv12->StrideUV(), 0, 0,
                                        nullptr, nullptr, nullptr);
                    }
                } else {
                    const size_t bgra_bytes =
                        static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
                    auto bgra_slot = frame_pool_
                        ? frame_pool_->Acquire(bgra_bytes)
                        : std::make_unique<SdkPooledSlot>();
                    if (bgra_slot->bytes.size() < bgra_bytes) {
                        bgra_slot->bytes.resize(bgra_bytes);
                    }
                    const int bgra_stride = width * 4;
                    if (MacReadCvPixelBufferPlanes(
                            native_handle,
                            nullptr, 0, nullptr, 0,
                            bgra_slot->bytes.data(), bgra_stride, nullptr, nullptr, nullptr)) {
                        Error err = PushView(width, height, pixel_format, rotation_deg, ts_us,
                                             bgra_slot->bytes.data(), nullptr, nullptr,
                                             bgra_stride, 0, 0, bgra_bytes,
                                             nullptr, nullptr, nullptr);
                        if (frame_pool_) {
                            frame_pool_->Release(std::move(bgra_slot));
                        }
                        return err;
                    }
                    if (frame_pool_) {
                        frame_pool_->Release(std::move(bgra_slot));
                    }
                }
            }
        }
#elif defined(_WIN32)
        (void)pixel_format;
        if (native_type == 2 /* D3D11Texture2D */) {
            out_buf = WinWrapD3D11Texture(
                native_handle,
                native_aux_handle,
                adapted_w,
                adapted_h,
                safe_crop_w,
                safe_crop_h,
                x_even,
                y_even,
                retain_token,
                retain_fn,
                release_fn);
        }
#else
        (void)pixel_format;
        (void)native_type;
        (void)native_aux_handle;
        (void)retain_token;
        (void)retain_fn;
        (void)release_fn;
#endif
        if (!out_buf) {
            return Error::Make(ErrorCode::Unsupported, "Unsupported native GPU VideoFrameBuffer handle");
        }

        ::webrtc::VideoFrame out_frame = ::webrtc::VideoFrame::Builder()
                                             .set_video_frame_buffer(std::move(out_buf))
                                             .set_timestamp_us(ts_us)
                                             .set_rotation(ToNativeRotation(rotation_deg))
                                             .build();
        delivered_frames_.fetch_add(1, std::memory_order_relaxed);
        OnFrame(out_frame);
        return Error::Ok();
    }

    uint64_t DeliveredFrames() const noexcept {
        return delivered_frames_.load(std::memory_order_relaxed);
    }
    uint64_t DroppedFrames() const noexcept {
        return dropped_frames_.load(std::memory_order_relaxed);
    }

protected:
    ~SdkVideoTrackSource() override = default;

private:
    bool is_screencast_{false};
    bool needs_denoising_{false};
    std::shared_ptr<SdkVideoFramePool> frame_pool_;
    std::atomic<uint64_t> delivered_frames_{0};
    std::atomic<uint64_t> dropped_frames_{0};
};

// Bounded O(1) circular ring buffer for int16_t PCM audio (no O(N) vector::erase shifts).
class Pcm16RingBuffer {
public:
    explicit Pcm16RingBuffer(size_t max_samples = 96000)
        : buf_(max_samples, 0), max_samples_(max_samples) {}

    void Clear() {
        head_ = 0;
        count_ = 0;
    }

    bool Empty() const noexcept { return count_ == 0; }
    size_t Size() const noexcept { return count_; }

    void Push(const int16_t* data, size_t n) {
        if (!data || n == 0 || max_samples_ == 0) return;
        if (n >= max_samples_) {
            const size_t skip = n - max_samples_;
            std::memcpy(buf_.data(), data + skip, max_samples_ * sizeof(int16_t));
            head_ = 0;
            count_ = max_samples_;
            return;
        }
        if (count_ + n > max_samples_) {
            const size_t drop = count_ + n - max_samples_;
            head_ = (head_ + drop) % max_samples_;
            count_ -= drop;
        }
        const size_t tail = (head_ + count_) % max_samples_;
        const size_t first = (std::min)(n, max_samples_ - tail);
        std::memcpy(buf_.data() + tail, data, first * sizeof(int16_t));
        if (first < n) {
            std::memcpy(buf_.data(), data + first, (n - first) * sizeof(int16_t));
        }
        count_ += n;
    }

    bool PopExact(int16_t* dst, size_t n) {
        if (!dst || n == 0 || count_ < n) return false;
        const size_t first = (std::min)(n, max_samples_ - head_);
        std::memcpy(dst, buf_.data() + head_, first * sizeof(int16_t));
        if (first < n) {
            std::memcpy(dst + first, buf_.data(), (n - first) * sizeof(int16_t));
        }
        head_ = (head_ + n) % max_samples_;
        count_ -= n;
        return true;
    }

private:
    std::vector<int16_t> buf_;
    size_t max_samples_{0};
    size_t head_{0};
    size_t count_{0};
};

class SdkAudioDeviceModule
    : public ::webrtc::webrtc_impl::AudioDeviceModuleDefault<::webrtc::AudioDeviceModule> {
public:
    SdkAudioDeviceModule() : transport_proxy_(this) {
        rt_mix_scratch_.reserve(8192);
        rt_mixed_out_.reserve(8192);
    }

    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> CopyPlatformAdm() const {
        std::lock_guard<std::mutex> lock(ctrl_mutex_);
        return platform_adm_;
    }

    int32_t ActiveAudioLayer(AudioLayer* audioLayer) const override {
        auto adm = CopyPlatformAdm();
        if (adm) {
            return adm->ActiveAudioLayer(audioLayer);
        }
        if (audioLayer) *audioLayer = AudioDeviceModule::kDummyAudio;
        return 0;
    }

    int32_t RegisterAudioCallback(::webrtc::AudioTransport* audioCallback) override {
        audio_transport_.store(audioCallback, std::memory_order_release);
        auto adm = CopyPlatformAdm();
        if (adm) {
            adm->RegisterAudioCallback(audioCallback ? &transport_proxy_ : nullptr);
        }
        return 0;
    }

    void EnsurePlatformAdmLocked() {
        if (platform_adm_) return;
        platform_adm_ = ::webrtc::CreateAudioDeviceModule(
            ::webrtc::CreateEnvironment(),
            ::webrtc::AudioDeviceModule::kPlatformDefaultAudio);
        if (!platform_adm_) {
            std::fprintf(stderr, "[SdkADM] CreateAudioDeviceModule(kPlatformDefaultAudio) returned null\n");
            return;
        }
        const int32_t rc = platform_adm_->Init();
        if (rc != 0) {
            std::fprintf(stderr, "[SdkADM] platform_adm_->Init() failed rc=%d\n", rc);
            platform_adm_ = nullptr;
            return;
        }
        if (audio_transport_.load(std::memory_order_acquire)) {
            platform_adm_->RegisterAudioCallback(&transport_proxy_);
        }
    }

    int32_t Init() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (initialized_.load(std::memory_order_acquire)) return 0;
        if (!external_pcm_only_.load(std::memory_order_acquire)) {
            EnsurePlatformAdmLocked();
        }
        initialized_.store(true, std::memory_order_release);
        return 0;
    }

    int32_t Terminate() override {
        recording_.store(false, std::memory_order_release);
        playing_.store(false, std::memory_order_release);
        audio_transport_.store(nullptr, std::memory_order_release);
        {
            std::unique_lock<std::mutex> push_lock(push_wait_mutex_);
            push_wait_cv_.wait(push_lock, [this] {
                return active_pcm_pushes_.load(std::memory_order_acquire) == 0;
            });
        }
        ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> old_adm;
        {
            std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
            old_adm = std::move(platform_adm_);
            initialized_.store(false, std::memory_order_release);
            recording_initialized_.store(false, std::memory_order_release);
            playout_initialized_.store(false, std::memory_order_release);
        }
        if (old_adm) {
            (void)old_adm->StopRecording();
            (void)old_adm->StopPlayout();
            (void)old_adm->RegisterAudioCallback(nullptr);
            (void)old_adm->Terminate();
        }
        platform_recording_active_.store(false, std::memory_order_release);
        return 0;
    }

    bool Initialized() const override { return initialized_.load(std::memory_order_acquire); }

    int16_t RecordingDevices() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        return platform_adm_ ? platform_adm_->RecordingDevices() : 1;
    }

    int16_t PlayoutDevices() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        return platform_adm_ ? platform_adm_->PlayoutDevices() : 1;
    }

    int32_t RecordingDeviceName(uint16_t index,
                                char name[::webrtc::kAdmMaxDeviceNameSize],
                                char guid[::webrtc::kAdmMaxGuidSize]) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (platform_adm_) {
            return platform_adm_->RecordingDeviceName(index, name, guid);
        }
        if (index != 0) return -1;
        if (name) std::snprintf(name, ::webrtc::kAdmMaxDeviceNameSize, "External PCM16");
        if (guid) std::snprintf(guid, ::webrtc::kAdmMaxGuidSize, "rocc-sdk-audio-in-0");
        return 0;
    }

    int32_t PlayoutDeviceName(uint16_t index,
                              char name[::webrtc::kAdmMaxDeviceNameSize],
                              char guid[::webrtc::kAdmMaxGuidSize]) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (platform_adm_) {
            return platform_adm_->PlayoutDeviceName(index, name, guid);
        }
        if (index != 0) return -1;
        if (name) std::snprintf(name, ::webrtc::kAdmMaxDeviceNameSize, "Virtual Speaker");
        if (guid) std::snprintf(guid, ::webrtc::kAdmMaxGuidSize, "rocc-sdk-audio-out-0");
        return 0;
    }

    int32_t SetPlayoutDevice(uint16_t index) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        selected_playout_index_ = index;
        return platform_adm_ ? platform_adm_->SetPlayoutDevice(index) : 0;
    }

    int32_t SetPlayoutDevice(WindowsDeviceType device) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        selected_playout_index_ = -1;
        return platform_adm_ ? platform_adm_->SetPlayoutDevice(device) : 0;
    }

    int32_t SetRecordingDevice(uint16_t index) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        selected_recording_index_ = index;
        return platform_adm_ ? platform_adm_->SetRecordingDevice(index) : 0;
    }

    int32_t SetRecordingDevice(WindowsDeviceType device) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        selected_recording_index_ = -1;
        return platform_adm_ ? platform_adm_->SetRecordingDevice(device) : 0;
    }

    int32_t PlayoutIsAvailable(bool* available) override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (platform_adm_) {
            bool avail = false;
            const int32_t rc = platform_adm_->PlayoutIsAvailable(&avail);
            if (available) *available = (rc == 0) ? avail : true;
            return 0;
        }
        if (available) *available = true;
        return 0;
    }

    int32_t RecordingIsAvailable(bool* available) override {
        if (available) *available = true;
        return 0;
    }

    int32_t InitPlayout() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        EnsurePlatformAdmLocked();
        if (platform_adm_) {
            PreparePlatformPlayoutLocked();
        }
        playout_initialized_.store(true, std::memory_order_release);
        return 0;
    }

    bool PlayoutIsInitialized() const override {
        return playout_initialized_.load(std::memory_order_acquire);
    }

    int32_t InitRecording() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (!external_pcm_only_.load(std::memory_order_acquire)) {
            EnsurePlatformAdmLocked();
            if (platform_adm_) {
                PreparePlatformRecordingLocked();
            }
        }
        recording_initialized_.store(true, std::memory_order_release);
        return 0;
    }

    bool RecordingIsInitialized() const override {
        return recording_initialized_.load(std::memory_order_acquire);
    }

    int32_t StereoPlayoutIsAvailable(bool* available) const override {
        if (auto adm = CopyPlatformAdm()) return adm->StereoPlayoutIsAvailable(available);
        if (available) *available = true;
        return 0;
    }
    int32_t SetStereoPlayout(bool enable) override {
        stereo_playout_.store(enable, std::memory_order_release);
        if (auto adm = CopyPlatformAdm()) (void)adm->SetStereoPlayout(enable);
        return 0;
    }
    int32_t StereoPlayout(bool* enabled) const override {
        if (auto adm = CopyPlatformAdm()) return adm->StereoPlayout(enabled);
        if (enabled) *enabled = stereo_playout_.load(std::memory_order_acquire);
        return 0;
    }
    int32_t StereoRecordingIsAvailable(bool* available) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->StereoRecordingIsAvailable(available);
        }
        if (available) *available = true;
        return 0;
    }
    int32_t SetStereoRecording(bool enable) override {
        stereo_recording_.store(enable, std::memory_order_release);
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            (void)adm->SetStereoRecording(enable);
        }
        return 0;
    }
    int32_t StereoRecording(bool* enabled) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->StereoRecording(enabled);
        }
        if (enabled) *enabled = stereo_recording_.load(std::memory_order_acquire);
        return 0;
    }

    int32_t PlayoutDelay(uint16_t* delayMS) const override {
        if (auto adm = CopyPlatformAdm()) return adm->PlayoutDelay(delayMS);
        if (delayMS) *delayMS = 0;
        return 0;
    }

    bool SpeakerIsInitialized() const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->SpeakerIsInitialized() : true;
    }
    bool MicrophoneIsInitialized() const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MicrophoneIsInitialized();
        }
        return true;
    }
    int32_t SpeakerVolumeIsAvailable(bool* available) override {
        if (auto adm = CopyPlatformAdm()) return adm->SpeakerVolumeIsAvailable(available);
        if (available) *available = false;
        return 0;
    }
    int32_t SetSpeakerVolume(uint32_t volume) override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->SetSpeakerVolume(volume) : -1;
    }
    int32_t SpeakerVolume(uint32_t* volume) const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->SpeakerVolume(volume) : -1;
    }
    int32_t MaxSpeakerVolume(uint32_t* maxVolume) const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->MaxSpeakerVolume(maxVolume) : -1;
    }
    int32_t MinSpeakerVolume(uint32_t* minVolume) const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->MinSpeakerVolume(minVolume) : -1;
    }
    int32_t MicrophoneVolumeIsAvailable(bool* available) override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MicrophoneVolumeIsAvailable(available);
        }
        if (available) *available = false;
        return 0;
    }
    int32_t SetMicrophoneVolume(uint32_t volume) override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->SetMicrophoneVolume(volume);
        }
        return -1;
    }
    int32_t MicrophoneVolume(uint32_t* volume) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MicrophoneVolume(volume);
        }
        return -1;
    }
    int32_t MaxMicrophoneVolume(uint32_t* maxVolume) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MaxMicrophoneVolume(maxVolume);
        }
        return -1;
    }
    int32_t MinMicrophoneVolume(uint32_t* minVolume) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MinMicrophoneVolume(minVolume);
        }
        return -1;
    }
    int32_t SpeakerMuteIsAvailable(bool* available) override {
        if (auto adm = CopyPlatformAdm()) return adm->SpeakerMuteIsAvailable(available);
        if (available) *available = false;
        return 0;
    }
    int32_t SetSpeakerMute(bool enable) override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->SetSpeakerMute(enable) : -1;
    }
    int32_t SpeakerMute(bool* enabled) const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->SpeakerMute(enabled) : -1;
    }
    int32_t MicrophoneMuteIsAvailable(bool* available) override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MicrophoneMuteIsAvailable(available);
        }
        if (available) *available = false;
        return 0;
    }
    int32_t SetMicrophoneMute(bool enable) override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->SetMicrophoneMute(enable);
        }
        return -1;
    }
    int32_t MicrophoneMute(bool* enabled) const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->MicrophoneMute(enabled);
        }
        return -1;
    }
    bool BuiltInAECIsAvailable() const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->BuiltInAECIsAvailable();
        }
        return false;
    }
    bool BuiltInAGCIsAvailable() const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->BuiltInAGCIsAvailable();
        }
        return false;
    }
    bool BuiltInNSIsAvailable() const override {
        auto adm = CopyPlatformAdm();
        if (adm && !external_pcm_only_.load(std::memory_order_acquire)) {
            return adm->BuiltInNSIsAvailable();
        }
        return false;
    }
    int32_t EnableBuiltInAEC(bool enable) override {
        auto adm = CopyPlatformAdm();
        return (adm && !external_pcm_only_.load(std::memory_order_acquire))
            ? adm->EnableBuiltInAEC(enable)
            : -1;
    }
    int32_t EnableBuiltInAGC(bool enable) override {
        auto adm = CopyPlatformAdm();
        return (adm && !external_pcm_only_.load(std::memory_order_acquire))
            ? adm->EnableBuiltInAGC(enable)
            : -1;
    }
    int32_t EnableBuiltInNS(bool enable) override {
        auto adm = CopyPlatformAdm();
        return (adm && !external_pcm_only_.load(std::memory_order_acquire))
            ? adm->EnableBuiltInNS(enable)
            : -1;
    }
    std::optional<Stats> GetStats() const override {
        auto adm = CopyPlatformAdm();
        return adm ? adm->GetStats() : std::nullopt;
    }

    int32_t StartPlayout() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        EnsurePlatformAdmLocked();
        if (platform_adm_ && platform_adm_->PlayoutDevices() > 0) {
            if (!platform_adm_->PlayoutIsInitialized()) {
                PreparePlatformPlayoutLocked();
            }
            const int32_t rc = platform_adm_->StartPlayout();
            if (rc != 0) {
                std::fprintf(stderr, "[SdkADM] platform_adm_->StartPlayout() failed rc=%d\n", rc);
            }
        }
        playing_.store(true, std::memory_order_release);
        return 0;
    }

    int32_t StopPlayout() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (platform_adm_) (void)platform_adm_->StopPlayout();
        playing_.store(false, std::memory_order_release);
        return 0;
    }

    bool Playing() const override { return playing_.load(std::memory_order_acquire); }

    int32_t StartRecording() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        std::lock_guard<std::mutex> acc_lock(accum_mutex_);
        StartPlatformRecordingIfEnabledLocked();
        recording_.store(true, std::memory_order_release);
        return 0;
    }

    int32_t StopRecording() override {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        recording_.store(false, std::memory_order_release);
        if (platform_adm_) (void)platform_adm_->StopRecording();
        platform_recording_active_.store(false, std::memory_order_release);
        return 0;
    }

    bool Recording() const override { return recording_.load(std::memory_order_acquire); }

    void ConfigureInputMode(int input_mode) {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        // Registering an ExternalPcm source must NOT globally suppress the hardware microphone.
        if (input_mode == static_cast<int>(AudioInputMode::PlatformDevice) &&
            !external_pcm_only_.load(std::memory_order_acquire)) {
            platform_mic_enabled_.store(true, std::memory_order_release);
            if (recording_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> acc_lock(accum_mutex_);
                StartPlatformRecordingIfEnabledLocked();
            }
        }
    }

    void SetExternalAudioInput(bool external_only) {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        if (external_only) {
            if (platform_adm_ && platform_adm_->Recording()) {
                (void)platform_adm_->StopRecording();
            }
            platform_recording_active_.store(false, std::memory_order_release);
            external_pcm_only_.store(true, std::memory_order_release);
            platform_mic_enabled_.store(false, std::memory_order_release);
            std::lock_guard<std::mutex> mix_lock(mix_mutex_);
            mix_ring_.Clear();
        } else {
            std::lock_guard<std::mutex> acc_lock(accum_mutex_);
            external_pcm_only_.store(false, std::memory_order_release);
            platform_mic_enabled_.store(true, std::memory_order_release);
            if (recording_.load(std::memory_order_acquire)) {
                StartPlatformRecordingIfEnabledLocked();
            }
        }
    }

    void EnumerateDevices(int kind, NativeAudioDeviceFn cb, void* ctx) {
        if (!cb) return;
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        EnsurePlatformAdmLocked();
        if (!platform_adm_) {
            if (kind == 0) {
                NativeAudioDeviceItem item{0, 0, "rocc-sdk-audio-in-0", "External PCM16", true};
                cb(ctx, &item);
            }
            return;
        }
        const int16_t count = (kind == 1) ? platform_adm_->PlayoutDevices() : platform_adm_->RecordingDevices();
        for (int16_t i = 0; i < count; ++i) {
            char name[::webrtc::kAdmMaxDeviceNameSize] = {0};
            char guid[::webrtc::kAdmMaxGuidSize] = {0};
            const int32_t rc = (kind == 1)
                ? platform_adm_->PlayoutDeviceName(static_cast<uint16_t>(i), name, guid)
                : platform_adm_->RecordingDeviceName(static_cast<uint16_t>(i), name, guid);
            if (rc == 0) {
                std::string fallback_id = (guid[0] != '\0') ? guid : std::to_string(i);
                NativeAudioDeviceItem item;
                item.kind = kind;
                item.index = i;
                item.id = fallback_id.c_str();
                item.name = name;
                item.is_default = (i == 0);
                cb(ctx, &item);
            }
        }
    }

    Error SelectInputDevice(const std::string& spec) {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        EnsurePlatformAdmLocked();
        if (!platform_adm_) {
            return Error::Make(ErrorCode::Unsupported, "No hardware audio device module available");
        }
        const int count = platform_adm_->RecordingDevices();
        const int idx = ResolveDeviceIndexLocked(0, count, spec);
        if (idx < 0 && !IsDefaultSpec(spec)) {
            return Error::Make(ErrorCode::InvalidArgument,
                               "Unknown audio input device: " + spec);
        }

        const int prev_idx = selected_recording_index_;
        const bool was_recording = recording_.load(std::memory_order_acquire);
        const bool adm_was_recording = platform_adm_->Recording();
        if (adm_was_recording) {
            (void)platform_adm_->StopRecording();
            platform_recording_active_.store(false, std::memory_order_release);
        }
        const int next_idx = (idx >= 0) ? idx : -1;
        const int32_t sel_rc = (next_idx >= 0)
            ? platform_adm_->SetRecordingDevice(static_cast<uint16_t>(next_idx))
            : SetDefaultRecordingDeviceLocked();
        if (sel_rc != 0) {
            if (prev_idx >= 0) {
                (void)platform_adm_->SetRecordingDevice(static_cast<uint16_t>(prev_idx));
            } else {
                (void)SetDefaultRecordingDeviceLocked();
            }
            if (adm_was_recording && count > 0) {
                (void)platform_adm_->InitMicrophone();
                (void)platform_adm_->InitRecording();
                if (platform_adm_->StartRecording() == 0) {
                    platform_recording_active_.store(true, std::memory_order_release);
                }
            }
            return Error::Make(ErrorCode::OperationFailed,
                               "Failed to select audio input device: " + spec);
        }
        std::lock_guard<std::mutex> acc_lock(accum_mutex_);
        external_pcm_only_.store(false, std::memory_order_release);
        platform_mic_enabled_.store(true, std::memory_order_release);
        selected_recording_index_ = next_idx;
        if (was_recording && count > 0) {
            (void)platform_adm_->InitMicrophone();
            (void)platform_adm_->InitRecording();
            if (platform_adm_->StartRecording() != 0) {
                platform_recording_active_.store(false, std::memory_order_release);
                return Error::Make(ErrorCode::OperationFailed,
                                   "Failed to restart recording on selected microphone");
            }
            platform_recording_active_.store(true, std::memory_order_release);
        }
        return Error::Ok();
    }

    Error SelectOutputDevice(const std::string& spec) {
        std::lock_guard<std::mutex> ctrl_lock(ctrl_mutex_);
        EnsurePlatformAdmLocked();
        if (!platform_adm_) {
            return Error::Make(ErrorCode::Unsupported, "No hardware audio device module available");
        }
        const int count = platform_adm_->PlayoutDevices();
        const int idx = ResolveDeviceIndexLocked(1, count, spec);
        if (idx < 0 && !IsDefaultSpec(spec)) {
            return Error::Make(ErrorCode::InvalidArgument,
                               "Unknown audio output device: " + spec);
        }

        const int prev_idx = selected_playout_index_;
        const bool was_playing = playing_.load(std::memory_order_acquire) || platform_adm_->Playing();
        const bool adm_was_playing = platform_adm_->Playing();
        if (adm_was_playing) {
            (void)platform_adm_->StopPlayout();
        }
        const int next_idx = (idx >= 0) ? idx : -1;
        const int32_t sel_rc = (next_idx >= 0)
            ? platform_adm_->SetPlayoutDevice(static_cast<uint16_t>(next_idx))
            : SetDefaultPlayoutDeviceLocked();
        if (sel_rc != 0) {
            if (prev_idx >= 0) {
                (void)platform_adm_->SetPlayoutDevice(static_cast<uint16_t>(prev_idx));
            } else {
                (void)SetDefaultPlayoutDeviceLocked();
            }
            if (adm_was_playing && count > 0) {
                (void)platform_adm_->InitSpeaker();
                (void)platform_adm_->InitPlayout();
                (void)platform_adm_->StartPlayout();
            }
            return Error::Make(ErrorCode::OperationFailed,
                               "Failed to select audio output device: " + spec);
        }
        selected_playout_index_ = next_idx;
        if (was_playing && count > 0) {
            (void)platform_adm_->InitSpeaker();
            (void)platform_adm_->InitPlayout();
            if (platform_adm_->StartPlayout() != 0) {
                return Error::Make(ErrorCode::OperationFailed,
                                   "Failed to restart playout on selected speaker");
            }
        }
        return Error::Ok();
    }

    bool PushRecordedPcm16(const int16_t* samples,
                           int sample_rate_hz,
                           size_t channels,
                           size_t frames_per_channel) {
        if (!samples || sample_rate_hz <= 0 || channels == 0 || frames_per_channel == 0) {
            return false;
        }
        // Check size_t overflow on sample counts before accumulator push.
        if (frames_per_channel > (std::numeric_limits<size_t>::max)() / channels) {
            return false;
        }
        struct ActivePushGuard {
            std::atomic<uint32_t>& counter;
            std::mutex& wait_mu;
            std::condition_variable& wait_cv;
            explicit ActivePushGuard(std::atomic<uint32_t>& c,
                                     std::mutex& m,
                                     std::condition_variable& cv)
                : counter(c), wait_mu(m), wait_cv(cv) {
                counter.fetch_add(1, std::memory_order_acq_rel);
            }
            ~ActivePushGuard() {
                if (counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lock(wait_mu);
                    wait_cv.notify_all();
                }
            }
        } push_guard(active_pcm_pushes_, push_wait_mutex_, push_wait_cv_);

        if (!initialized_.load(std::memory_order_acquire) ||
            !recording_.load(std::memory_order_acquire)) {
            return false;
        }
        ::webrtc::AudioTransport* transport = audio_transport_.load(std::memory_order_acquire);
        if (!transport) return false;

        // Hold accum_mutex_ before invoking RecordedDataIsAvailable only when
        // HW mic capture is NOT active (guaranteed no concurrent CoreAudio callback).
        std::lock_guard<std::mutex> acc_lock(accum_mutex_);
        if (!external_pcm_only_.load(std::memory_order_acquire) &&
            platform_recording_active_.load(std::memory_order_acquire)) {
            const int dst_rate = hw_sample_rate_.load(std::memory_order_acquire);
            const size_t dst_channels = hw_channels_.load(std::memory_order_acquire);
            std::lock_guard<std::mutex> mix_lock(mix_mutex_);
            if (dst_rate > 0 && dst_channels > 0 &&
                (dst_rate != sample_rate_hz || dst_channels != channels)) {
                const size_t out_frames = std::max<size_t>(
                    1,
                    static_cast<size_t>((static_cast<uint64_t>(frames_per_channel) *
                                         static_cast<uint64_t>(dst_rate)) /
                                        static_cast<uint64_t>(sample_rate_hz)));
                if (mix_resample_scratch_.size() < out_frames * dst_channels) {
                    mix_resample_scratch_.resize(out_frames * dst_channels);
                }
                const double ratio =
                    static_cast<double>(frames_per_channel) / static_cast<double>(out_frames);
                for (size_t i = 0; i < out_frames; ++i) {
                    const size_t src_idx = (std::min)(
                        frames_per_channel - 1,
                        static_cast<size_t>(static_cast<double>(i) * ratio));
                    for (size_t ch = 0; ch < dst_channels; ++ch) {
                        int16_t s = 0;
                        if (ch < channels) {
                            s = samples[src_idx * channels + ch];
                        } else if (channels == 1) {
                            s = samples[src_idx];
                        }
                        mix_resample_scratch_[i * dst_channels + ch] = s;
                    }
                }
                mix_ring_.Push(mix_resample_scratch_.data(), out_frames * dst_channels);
            } else {
                mix_ring_.Push(samples, frames_per_channel * channels);
            }
            return true;
        }

        const size_t chunk_10ms = static_cast<size_t>(sample_rate_hz / 100);
        if (chunk_10ms == 0) return false;

        // Fast path: aligned 10ms multiples with empty ring avoid staging buffer copies.
        if (accum_ring_.Empty() && (frames_per_channel % chunk_10ms) == 0) {
            for (size_t offset = 0; offset < frames_per_channel; offset += chunk_10ms) {
                uint32_t new_mic_level = 0;
                transport->RecordedDataIsAvailable(
                    samples + offset * channels,
                    chunk_10ms,
                    sizeof(int16_t) * channels,
                    channels,
                    static_cast<uint32_t>(sample_rate_hz),
                    10,
                    0,
                    0,
                    false,
                    new_mic_level);
            }
            return true;
        }
        if (accum_rate_ != sample_rate_hz || accum_channels_ != channels) {
            accum_ring_.Clear();
            accum_rate_ = sample_rate_hz;
            accum_channels_ = channels;
        }
        const size_t slice_samples = chunk_10ms * channels;
        if (accum_scratch_.size() < slice_samples) {
            accum_scratch_.resize(slice_samples);
        }
        accum_ring_.Push(samples, frames_per_channel * channels);
        while (accum_ring_.PopExact(accum_scratch_.data(), slice_samples)) {
            uint32_t new_mic_level = 0;
            transport->RecordedDataIsAvailable(
                accum_scratch_.data(),
                chunk_10ms,
                sizeof(int16_t) * channels,
                channels,
                static_cast<uint32_t>(sample_rate_hz),
                10,
                0,
                0,
                false,
                new_mic_level);
        }
        return true;
    }

    std::mutex& TransportSerializationMutex() noexcept { return accum_mutex_; }

protected:
    ~SdkAudioDeviceModule() override = default;

private:
    class PlatformTransportProxy final : public ::webrtc::AudioTransport {
    public:
        explicit PlatformTransportProxy(SdkAudioDeviceModule* owner) : owner_(owner) {}

        int32_t RecordedDataIsAvailable(const void* audioSamples,
                                        size_t nSamples,
                                        size_t nBytesPerSample,
                                        size_t nChannels,
                                        uint32_t samplesPerSec,
                                        uint32_t totalDelayMS,
                                        int32_t clockDrift,
                                        uint32_t currentMicLevel,
                                        bool keyPressed,
                                        uint32_t& newMicLevel) override {
            return owner_->OnPlatformRecordedData(
                audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec,
                totalDelayMS, clockDrift, currentMicLevel, keyPressed, newMicLevel, std::nullopt);
        }

        int32_t RecordedDataIsAvailable(const void* audioSamples,
                                        size_t nSamples,
                                        size_t nBytesPerSample,
                                        size_t nChannels,
                                        uint32_t samplesPerSec,
                                        uint32_t totalDelayMS,
                                        int32_t clockDrift,
                                        uint32_t currentMicLevel,
                                        bool keyPressed,
                                        uint32_t& newMicLevel,
                                        std::optional<int64_t> estimatedCaptureTimeNS) override {
            return owner_->OnPlatformRecordedData(
                audioSamples, nSamples, nBytesPerSample, nChannels, samplesPerSec,
                totalDelayMS, clockDrift, currentMicLevel, keyPressed, newMicLevel,
                estimatedCaptureTimeNS);
        }

        int32_t NeedMorePlayData(size_t nSamples,
                                 size_t nBytesPerSample,
                                 size_t nChannels,
                                 uint32_t samplesPerSec,
                                 void* audioSamples,
                                 size_t& nSamplesOut,
                                 int64_t* elapsed_time_ms,
                                 int64_t* ntp_time_ms) override {
            return owner_->OnPlatformNeedMorePlayData(
                nSamples, nBytesPerSample, nChannels, samplesPerSec,
                audioSamples, nSamplesOut, elapsed_time_ms, ntp_time_ms);
        }

        void PullRenderData(int bits_per_sample,
                            int sample_rate,
                            size_t number_of_channels,
                            size_t number_of_frames,
                            void* audio_data,
                            int64_t* elapsed_time_ms,
                            int64_t* ntp_time_ms) override {
            owner_->OnPlatformPullRenderData(
                bits_per_sample, sample_rate, number_of_channels,
                number_of_frames, audio_data, elapsed_time_ms, ntp_time_ms);
        }

    private:
        SdkAudioDeviceModule* owner_;
    };

    static bool IsDefaultSpec(const std::string& spec) {
        if (spec.empty()) return true;
        std::string lower = spec;
        for (char& ch : lower) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return lower == "default";
    }

    int32_t SetDefaultRecordingDeviceLocked() {
        if (!platform_adm_) return 0;
#ifdef _WIN32
        return platform_adm_->SetRecordingDevice(kDefaultDevice);
#else
        return platform_adm_->SetRecordingDevice(static_cast<uint16_t>(0));
#endif
    }

    int32_t SetDefaultPlayoutDeviceLocked() {
        if (!platform_adm_) return 0;
#ifdef _WIN32
        return platform_adm_->SetPlayoutDevice(kDefaultDevice);
#else
        return platform_adm_->SetPlayoutDevice(static_cast<uint16_t>(0));
#endif
    }

    void PreparePlatformRecordingLocked() {
        if (!platform_adm_) return;
        const int32_t dev_rc = (selected_recording_index_ >= 0)
            ? platform_adm_->SetRecordingDevice(static_cast<uint16_t>(selected_recording_index_))
            : SetDefaultRecordingDeviceLocked();
        if (dev_rc != 0) {
            std::fprintf(stderr, "[SdkADM] SetRecordingDevice failed rc=%d\n", dev_rc);
        }
        const int32_t mic_rc = platform_adm_->InitMicrophone();
        if (mic_rc != 0) {
            std::fprintf(stderr, "[SdkADM] InitMicrophone failed rc=%d\n", mic_rc);
        }
        const int32_t rec_rc = platform_adm_->InitRecording();
        if (rec_rc != 0) {
            std::fprintf(stderr, "[SdkADM] InitRecording failed rc=%d\n", rec_rc);
        }
    }

    void PreparePlatformPlayoutLocked() {
        if (!platform_adm_) return;
        const int32_t dev_rc = (selected_playout_index_ >= 0)
            ? platform_adm_->SetPlayoutDevice(static_cast<uint16_t>(selected_playout_index_))
            : SetDefaultPlayoutDeviceLocked();
        if (dev_rc != 0) {
            std::fprintf(stderr, "[SdkADM] SetPlayoutDevice failed rc=%d\n", dev_rc);
        }
        const int32_t spk_rc = platform_adm_->InitSpeaker();
        if (spk_rc != 0) {
            std::fprintf(stderr, "[SdkADM] InitSpeaker failed rc=%d\n", spk_rc);
        }
        const int32_t ply_rc = platform_adm_->InitPlayout();
        if (ply_rc != 0) {
            std::fprintf(stderr, "[SdkADM] InitPlayout failed rc=%d\n", ply_rc);
        }
    }

    void StartPlatformRecordingIfEnabledLocked() {
        if (!platform_mic_enabled_.load(std::memory_order_acquire) ||
            external_pcm_only_.load(std::memory_order_acquire)) {
            return;
        }
        EnsurePlatformAdmLocked();
        if (!platform_adm_ || platform_adm_->RecordingDevices() <= 0 || platform_adm_->Recording()) {
            if (platform_adm_ && platform_adm_->Recording()) {
                platform_recording_active_.store(true, std::memory_order_release);
            }
            return;
        }
        if (!platform_adm_->RecordingIsInitialized()) {
            PreparePlatformRecordingLocked();
        }
        platform_recording_active_.store(true, std::memory_order_release);
        const int32_t rc = platform_adm_->StartRecording();
        if (rc != 0) {
            platform_recording_active_.store(false, std::memory_order_release);
            std::fprintf(stderr, "[SdkADM] platform_adm_->StartRecording() failed rc=%d\n", rc);
        }
    }

    int ResolveDeviceIndexLocked(int kind, int count, const std::string& spec) {
        if (count <= 0) return -1;
        if (IsDefaultSpec(spec)) {
#ifdef _WIN32
            return -1; // Maps to WindowsDeviceType::kDefaultDevice
#else
            return 0;
#endif
        }
        bool all_digits = true;
        for (unsigned char ch : spec) {
            if (!std::isdigit(ch)) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            try {
                const int idx = std::stoi(spec);
                return (idx >= 0 && idx < count) ? idx : -1;
            } catch (...) {
                return -1;
            }
        }

        std::string needle = spec;
        for (char& ch : needle) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }

        int substr_match = -1;
        for (int i = 0; i < count; ++i) {
            char name[::webrtc::kAdmMaxDeviceNameSize] = {0};
            char guid[::webrtc::kAdmMaxGuidSize] = {0};
            const int32_t rc = (kind == 1)
                ? platform_adm_->PlayoutDeviceName(static_cast<uint16_t>(i), name, guid)
                : platform_adm_->RecordingDeviceName(static_cast<uint16_t>(i), name, guid);
            if (rc != 0) continue;
            if (guid[0] != '\0' && spec == guid) return i;
            std::string n = name;
            for (char& ch : n) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (n == needle) return i;
            if (substr_match < 0 && n.find(needle) != std::string::npos) {
                substr_match = i;
            }
        }
        return substr_match;
    }

    int32_t OnPlatformRecordedData(const void* audioSamples,
                                   size_t nSamples,
                                   size_t nBytesPerSample,
                                   size_t nChannels,
                                   uint32_t samplesPerSec,
                                   uint32_t totalDelayMS,
                                   int32_t clockDrift,
                                   uint32_t currentMicLevel,
                                   bool keyPressed,
                                   uint32_t& newMicLevel,
                                   std::optional<int64_t> estimatedCaptureTimeNS) {
        if (external_pcm_only_.load(std::memory_order_acquire) ||
            !recording_.load(std::memory_order_acquire)) {
            return 0;
        }
        platform_recording_active_.store(true, std::memory_order_release);
        hw_sample_rate_.store(static_cast<int>(samplesPerSec), std::memory_order_relaxed);
        hw_channels_.store(nChannels, std::memory_order_relaxed);

        ::webrtc::AudioTransport* transport = audio_transport_.load(std::memory_order_acquire);
        if (!transport) return 0;

        // Serialize AudioTransport::RecordedDataIsAvailable() against PushRecordedPcm16() without
        // blocking the CoreAudio/WASAPI real-time callback thread.
        std::unique_lock<std::mutex> acc_lock(accum_mutex_, std::try_to_lock);
        if (!acc_lock.owns_lock()) {
            return 0;
        }

        const void* deliver_samples = audioSamples;
        const size_t total_samples = nSamples * nChannels;
        // Real-time safe mixing: try_to_lock avoids blocking CoreAudio/WASAPI thread.
        if (audioSamples && nBytesPerSample == sizeof(int16_t) * nChannels &&
            total_samples > 0 && total_samples <= rt_mix_scratch_.capacity()) {
            bool popped_mix = false;
            {
                std::unique_lock<std::mutex> mix_lock(mix_mutex_, std::try_to_lock);
                if (mix_lock.owns_lock() && mix_ring_.Size() >= total_samples) {
                    rt_mix_scratch_.resize(total_samples);
                    popped_mix = mix_ring_.PopExact(rt_mix_scratch_.data(), total_samples);
                }
            }
            if (popped_mix) {
                const auto* hw_pcm = static_cast<const int16_t*>(audioSamples);
                rt_mixed_out_.resize(total_samples);
                for (size_t i = 0; i < total_samples; ++i) {
                    const int32_t mixed =
                        static_cast<int32_t>(hw_pcm[i]) + static_cast<int32_t>(rt_mix_scratch_[i]);
                    rt_mixed_out_[i] = static_cast<int16_t>(
                        (std::max)(static_cast<int32_t>(-32768),
                                   (std::min)(static_cast<int32_t>(32767), mixed)));
                }
                deliver_samples = rt_mixed_out_.data();
            }
        }

        return transport->RecordedDataIsAvailable(
            deliver_samples, nSamples, nBytesPerSample, nChannels, samplesPerSec,
            totalDelayMS, clockDrift, currentMicLevel, keyPressed, newMicLevel,
            estimatedCaptureTimeNS);
    }

    int32_t OnPlatformNeedMorePlayData(size_t nSamples,
                                       size_t nBytesPerSample,
                                       size_t nChannels,
                                       uint32_t samplesPerSec,
                                       void* audioSamples,
                                       size_t& nSamplesOut,
                                       int64_t* elapsed_time_ms,
                                       int64_t* ntp_time_ms) {
        ::webrtc::AudioTransport* transport = audio_transport_.load(std::memory_order_acquire);
        if (!transport) {
            nSamplesOut = 0;
            return 0;
        }
        return transport->NeedMorePlayData(
            nSamples, nBytesPerSample, nChannels, samplesPerSec,
            audioSamples, nSamplesOut, elapsed_time_ms, ntp_time_ms);
    }

    void OnPlatformPullRenderData(int bits_per_sample,
                                  int sample_rate,
                                  size_t number_of_channels,
                                  size_t number_of_frames,
                                  void* audio_data,
                                  int64_t* elapsed_time_ms,
                                  int64_t* ntp_time_ms) {
        ::webrtc::AudioTransport* transport = audio_transport_.load(std::memory_order_acquire);
        if (!transport) return;
        transport->PullRenderData(
            bits_per_sample, sample_rate, number_of_channels,
            number_of_frames, audio_data, elapsed_time_ms, ntp_time_ms);
    }

    PlatformTransportProxy transport_proxy_;
    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> platform_adm_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> recording_initialized_{false};
    std::atomic<bool> playout_initialized_{false};
    std::atomic<bool> recording_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> stereo_recording_{false};
    std::atomic<bool> stereo_playout_{false};
    std::atomic<bool> external_pcm_only_{false};
    std::atomic<bool> platform_mic_enabled_{true};
    std::atomic<bool> platform_recording_active_{false};
    std::atomic<int> hw_sample_rate_{0};
    std::atomic<size_t> hw_channels_{0};
    int selected_recording_index_{-1};
    int selected_playout_index_{-1};
    mutable std::mutex ctrl_mutex_;
    std::mutex accum_mutex_;
    int accum_rate_{0};
    size_t accum_channels_{0};
    Pcm16RingBuffer accum_ring_;
    std::vector<int16_t> accum_scratch_;
    std::mutex mix_mutex_;
    Pcm16RingBuffer mix_ring_;
    std::vector<int16_t> mix_resample_scratch_;
    std::vector<int16_t> rt_mix_scratch_;
    std::vector<int16_t> rt_mixed_out_;
    std::atomic<::webrtc::AudioTransport*> audio_transport_{nullptr};
    std::atomic<uint32_t> active_pcm_pushes_{0};
    std::mutex push_wait_mutex_;
    std::condition_variable push_wait_cv_;
};

class SdkAudioSource : public ::webrtc::Notifier<::webrtc::AudioSourceInterface> {
public:
    SdkAudioSource(const ::webrtc::AudioOptions& options,
                   ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm)
        : options_(options), adm_(std::move(adm)) {}

    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }
    const ::webrtc::AudioOptions options() const override { return options_; }

    void MarkUserSink(::webrtc::AudioTrackSinkInterface* sink, bool is_user) {
        if (!sink) return;
        std::lock_guard<std::mutex> lock(sink_mutex_);
        if (is_user) {
            if (std::find(user_sinks_.begin(), user_sinks_.end(), sink) == user_sinks_.end()) {
                user_sinks_.push_back(sink);
            }
            for (const auto& entry : sinks_) {
                if (entry->sink == sink) entry->is_user_sink = true;
            }
        } else {
            user_sinks_.erase(std::remove(user_sinks_.begin(), user_sinks_.end(), sink),
                              user_sinks_.end());
        }
    }

    void AddSink(::webrtc::AudioTrackSinkInterface* sink) override {
        if (!sink) return;
        std::lock_guard<std::mutex> lock(sink_mutex_);
        for (const auto& entry : sinks_) {
            if (entry->active && entry->sink == sink) {
                return;
            }
        }
        auto entry = std::make_shared<SinkEntry>();
        entry->sink = sink;
        entry->active = true;
        entry->is_user_sink =
            (std::find(user_sinks_.begin(), user_sinks_.end(), sink) != user_sinks_.end());
        sinks_.push_back(std::move(entry));
    }

    void RemoveSink(::webrtc::AudioTrackSinkInterface* sink) override {
        if (!sink) return;
        const auto self_tid = std::this_thread::get_id();
        std::unique_lock<std::mutex> lock(sink_mutex_);
        for (const auto& entry : sinks_) {
            if (entry->sink == sink) {
                entry->active = false;
            }
        }
        sink_cv_.wait(lock, [&]() { return !HasOtherNonExemptThreadLocked(sink, self_tid); });
        PruneIdleInactiveLocked();
    }

    void PrepareProxyRemoveSink(::webrtc::AudioTrackSinkInterface* sink, std::thread::id caller_tid) {
        if (!sink) return;
        std::unique_lock<std::mutex> lock(sink_mutex_);
        for (const auto& entry : sinks_) {
            if (entry->sink == sink) {
                entry->active = false;
                if (std::find(entry->proxy_exempt_threads.begin(),
                              entry->proxy_exempt_threads.end(),
                              caller_tid) == entry->proxy_exempt_threads.end()) {
                    entry->proxy_exempt_threads.push_back(caller_tid);
                }
            }
        }
        sink_cv_.wait(lock, [&]() { return !HasOtherNonExemptThreadLocked(sink, caller_tid); });
    }

    void FinishProxyRemoveSink(::webrtc::AudioTrackSinkInterface* sink, std::thread::id caller_tid) {
        if (!sink) return;
        std::lock_guard<std::mutex> lock(sink_mutex_);
        for (const auto& entry : sinks_) {
            if (entry->sink == sink) {
                auto& ex = entry->proxy_exempt_threads;
                ex.erase(std::remove(ex.begin(), ex.end(), caller_tid), ex.end());
            }
        }
        PruneIdleInactiveLocked();
        sink_cv_.notify_all();
    }

    bool HasActiveDispatchesFor(::webrtc::AudioTrackSinkInterface* sink) const {
        if (!sink) return false;
        std::lock_guard<std::mutex> lock(sink_mutex_);
        for (const auto& entry : sinks_) {
            if (entry->sink == sink && !entry->active_threads.empty()) {
                return true;
            }
        }
        return false;
    }

    void DetachAdm() {
        std::lock_guard<std::mutex> lock(adm_mutex_);
        adm_ = nullptr;
    }

    void SetVolume(double volume) override {
        const double clamped = (std::max)(0.0, (std::min)(10.0, volume));
        volume_.store(clamped, std::memory_order_release);
    }

    double Volume() const noexcept {
        return volume_.load(std::memory_order_acquire);
    }

    Error PushPcm16(const int16_t* samples,
                    int sample_rate_hz,
                    size_t channels,
                    size_t frames_per_channel) {
        if (!samples || sample_rate_hz <= 0 || channels == 0 || frames_per_channel == 0) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid PCM16 audio buffer arguments");
        }
        if (frames_per_channel > (std::numeric_limits<size_t>::max)() / channels) {
            return Error::Make(ErrorCode::InvalidArgument, "PCM16 sample count overflow");
        }
        const int16_t* dispatch_samples = samples;
        const double vol = volume_.load(std::memory_order_acquire);
        std::vector<int16_t> scaled_buf;
        if (vol != 1.0) {
            const size_t total = frames_per_channel * channels;
            scaled_buf.resize(total);
            if (vol == 0.0) {
                std::fill_n(scaled_buf.data(), total, static_cast<int16_t>(0));
            } else {
                for (size_t i = 0; i < total; ++i) {
                    const double scaled = static_cast<double>(samples[i]) * vol;
                    scaled_buf[i] = static_cast<int16_t>(
                        (std::max)(-32768.0, (std::min)(32767.0, scaled)));
                }
            }
            dispatch_samples = scaled_buf.data();
        }

        // Fast zero-allocation snapshot for common <=4 sinks while holding sink_mutex_
        // only to collect entries and track active per-sink dispatching threads.
        std::array<std::shared_ptr<SinkEntry>, 4> inline_entries;
        size_t inline_count = 0;
        std::vector<std::shared_ptr<SinkEntry>> overflow_entries;
        {
            std::lock_guard<std::mutex> lock(sink_mutex_);
            for (const auto& entry : sinks_) {
                if (!entry->active) continue;
                if (inline_count < inline_entries.size()) {
                    inline_entries[inline_count++] = entry;
                } else {
                    overflow_entries.push_back(entry);
                }
            }
        }

        ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm;
        {
            std::lock_guard<std::mutex> lock(adm_mutex_);
            adm = adm_;
        }

        bool delivered = false;
        const auto self_tid = std::this_thread::get_id();
        auto dispatch_entry = [&](const std::shared_ptr<SinkEntry>& entry) {
            bool is_user_sink = true;
            {
                std::lock_guard<std::mutex> lock(sink_mutex_);
                if (!entry->active) {
                    return;
                }
                is_user_sink = entry->is_user_sink;
                entry->active_threads.push_back(self_tid);
            }
            struct EntryGuard {
                std::mutex& mu;
                std::condition_variable& cv;
                std::vector<std::shared_ptr<SinkEntry>>& sinks;
                const std::shared_ptr<SinkEntry>& entry;
                std::thread::id tid;
                ~EntryGuard() {
                    std::lock_guard<std::mutex> lock(mu);
                    auto& threads = entry->active_threads;
                    for (auto it = threads.begin(); it != threads.end(); ++it) {
                        if (*it == tid) {
                            threads.erase(it);
                            break;
                        }
                    }
                    if (!entry->active && threads.empty() && entry->proxy_exempt_threads.empty()) {
                        sinks.erase(
                            std::remove_if(sinks.begin(), sinks.end(),
                                           [&](const std::shared_ptr<SinkEntry>& candidate) {
                                               return candidate.get() == entry.get();
                                           }),
                            sinks.end());
                    }
                    cv.notify_all();
                }
            } guard{sink_mutex_, sink_cv_, sinks_, entry, self_tid};

            // Internal libwebrtc audio sinks (WebRtcAudioSendStream::OnData) share AudioSendStream's
            // RaceChecker with AudioTransportImpl::RecordedDataIsAvailable; serialize against CoreAudio's
            // try_to_lock without holding any mutex across user callbacks or sink_mutex_.
            std::unique_lock<std::mutex> tx_lock;
            if (!is_user_sink && adm) {
                tx_lock = std::unique_lock<std::mutex>(
                    static_cast<SdkAudioDeviceModule*>(adm.get())->TransportSerializationMutex());
            }
            entry->sink->OnData(dispatch_samples, 16, sample_rate_hz, channels, frames_per_channel, std::nullopt);
            delivered = true;
        };

        for (size_t i = 0; i < inline_count; ++i) {
            dispatch_entry(inline_entries[i]);
        }
        for (const auto& entry : overflow_entries) {
            dispatch_entry(entry);
        }
        if (adm) {
            if (static_cast<SdkAudioDeviceModule*>(adm.get())->PushRecordedPcm16(
                    dispatch_samples, sample_rate_hz, channels, frames_per_channel)) {
                delivered = true;
            }
        }
        if (delivered) {
            delivered_samples_.fetch_add(frames_per_channel, std::memory_order_relaxed);
        }
        return Error::Ok();
    }

    uint64_t DeliveredSamples() const noexcept {
        return delivered_samples_.load(std::memory_order_relaxed);
    }

protected:
    ~SdkAudioSource() override = default;

private:
    struct SinkEntry {
        ::webrtc::AudioTrackSinkInterface* sink{nullptr};
        bool active{true};
        bool is_user_sink{false};
        std::vector<std::thread::id> active_threads;
        std::vector<std::thread::id> proxy_exempt_threads;
    };

    bool HasOtherNonExemptThreadLocked(::webrtc::AudioTrackSinkInterface* sink,
                                       std::thread::id self_tid) const {
        for (const auto& entry : sinks_) {
            if (entry->sink != sink) continue;
            for (const auto& tid : entry->active_threads) {
                if (tid == self_tid) continue;
                const auto& ex = entry->proxy_exempt_threads;
                if (std::find(ex.begin(), ex.end(), tid) == ex.end()) {
                    return true;
                }
            }
        }
        return false;
    }

    void PruneIdleInactiveLocked() {
        sinks_.erase(
            std::remove_if(sinks_.begin(), sinks_.end(),
                           [](const std::shared_ptr<SinkEntry>& entry) {
                               return !entry->active && entry->active_threads.empty() &&
                                      entry->proxy_exempt_threads.empty();
                           }),
            sinks_.end());
    }

    ::webrtc::AudioOptions options_;
    std::mutex adm_mutex_;
    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm_;
    mutable std::mutex sink_mutex_;
    std::condition_variable sink_cv_;
    std::vector<std::shared_ptr<SinkEntry>> sinks_;
    std::vector<::webrtc::AudioTrackSinkInterface*> user_sinks_;
    std::atomic<double> volume_{1.0};
    std::atomic<uint64_t> delivered_samples_{0};
};

class SdkVideoSinkBridge final : public ::webrtc::VideoSinkInterface<::webrtc::VideoFrame> {
public:
    SdkVideoSinkBridge(NativeVideoFrameFn cb, void* ctx) : cb_(cb), ctx_(ctx) {}

    void OnFrame(const ::webrtc::VideoFrame& frame) override {
        if (!cb_) return;
        auto buf = frame.video_frame_buffer();
        if (!buf) return;
        if (buf->type() == ::webrtc::VideoFrameBuffer::Type::kNV12) {
            const auto* nv12 = buf->GetNV12();
            if (nv12) {
                cb_(ctx_,
                    static_cast<int>(PixelFormat::NV12),
                    nv12->width(),
                    nv12->height(),
                    static_cast<int>(frame.rotation()),
                    frame.timestamp_us(),
                    nv12->DataY(),
                    nv12->StrideY(),
                    nv12->DataUV(),
                    nv12->StrideUV(),
                    nullptr,
                    0);
                return;
            }
        }
#ifdef __APPLE__
        if (buf->type() == ::webrtc::VideoFrameBuffer::Type::kNative) {
            struct MappedCtx {
                NativeVideoFrameFn cb;
                void* ctx;
                int rotation;
                int64_t ts_us;
            } mapped{cb_, ctx_, static_cast<int>(frame.rotation()), frame.timestamp_us()};
            const bool ok = MacTryMapCvPixelBufferNV12(
                buf,
                [](void* raw, int w, int h, const uint8_t* y, int sy, const uint8_t* uv, int suv) {
                    auto* m = static_cast<MappedCtx*>(raw);
                    m->cb(m->ctx,
                          static_cast<int>(PixelFormat::NV12),
                          w,
                          h,
                          m->rotation,
                          m->ts_us,
                          y,
                          sy,
                          uv,
                          suv,
                          nullptr,
                          0);
                },
                &mapped);
            if (ok) return;
        }
#endif
        auto i420 = buf->ToI420();
        if (!i420) return;
        cb_(ctx_,
            static_cast<int>(PixelFormat::I420),
            i420->width(),
            i420->height(),
            static_cast<int>(frame.rotation()),
            frame.timestamp_us(),
            i420->DataY(),
            i420->StrideY(),
            i420->DataU(),
            i420->StrideU(),
            i420->DataV(),
            i420->StrideV());
    }

private:
    NativeVideoFrameFn cb_{nullptr};
    void* ctx_{nullptr};
};

class SdkAudioSinkBridge final : public ::webrtc::AudioTrackSinkInterface {
public:
    SdkAudioSinkBridge(NativeAudioDataFn cb, void* ctx) : cb_(cb), ctx_(ctx) {}

    void Disable() noexcept { active_.store(false, std::memory_order_release); }

    void OnData(const void* audio_data,
                int bits_per_sample,
                int sample_rate,
                size_t number_of_channels,
                size_t number_of_frames) override {
        if (!active_.load(std::memory_order_acquire) || !cb_ || !audio_data || bits_per_sample != 16) {
            return;
        }
        cb_(ctx_,
            static_cast<const int16_t*>(audio_data),
            sample_rate,
            number_of_channels,
            number_of_frames);
    }

private:
    std::atomic<bool> active_{true};
    NativeAudioDataFn cb_{nullptr};
    void* ctx_{nullptr};
};

}  // namespace

struct RoccNativeVideoSource {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<SdkVideoTrackSource> source;
};

struct RoccNativeAudioSource {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<SdkAudioSource> source;
};

struct RoccNativeTrack {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track;
    ::webrtc::scoped_refptr<SdkAudioSource> local_audio_source;
    std::unique_ptr<SdkVideoSinkBridge> video_sink;
    std::shared_ptr<SdkAudioSinkBridge> audio_sink;
    std::vector<std::shared_ptr<SdkAudioSinkBridge>> retired_audio_sinks;
};

namespace {

::webrtc::scoped_refptr<SdkVideoTrackSource> CopyVideoSourceRef(RoccNativeVideoSource* src) {
    if (!src) return nullptr;
    std::lock_guard<std::mutex> lock(src->mutex);
    return src->source;
}

::webrtc::scoped_refptr<SdkAudioSource> CopyAudioSourceRef(RoccNativeAudioSource* src) {
    if (!src) return nullptr;
    std::lock_guard<std::mutex> lock(src->mutex);
    return src->source;
}

void ReleaseNativeVideoSourceResources(void* raw) {
    if (auto* s = static_cast<RoccNativeVideoSource*>(raw)) {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->source = nullptr;
    }
}

void ReleaseNativeAudioSourceResources(void* raw) {
    if (auto* s = static_cast<RoccNativeAudioSource*>(raw)) {
        ::webrtc::scoped_refptr<SdkAudioSource> src;
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            src = std::move(s->source);
        }
        if (src) {
            src->DetachAdm();
        }
    }
}

::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> CopyTrackRef(RoccNativeTrack* track) {
    if (!track) return nullptr;
    std::lock_guard<std::mutex> lock(track->mutex);
    return track->track;
}

::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> CopySenderRef(RoccNativeSender* sender) {
    if (!sender) return nullptr;
    std::lock_guard<std::mutex> lock(sender->mutex);
    return sender->sender;
}

::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> CopyReceiverRef(RoccNativeReceiver* receiver) {
    if (!receiver) return nullptr;
    std::lock_guard<std::mutex> lock(receiver->mutex);
    return receiver->receiver;
}

::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> CopyTransceiverRef(
    RoccNativeTransceiver* tx) {
    if (!tx) return nullptr;
    std::lock_guard<std::mutex> lock(tx->mutex);
    return tx->transceiver;
}

void ReleaseNativeTrackResources(void* raw) {
    auto* track = static_cast<RoccNativeTrack*>(raw);
    if (!track) return;
    NativeTrack_SetVideoSink(track, nullptr, nullptr);
    NativeTrack_SetAudioSink(track, nullptr, nullptr);
    std::lock_guard<std::mutex> lock(track->mutex);
    track->retired_audio_sinks.clear();
    track->local_audio_source = nullptr;
    track->track = nullptr;
}

void ReleaseNativeSenderResources(void* raw) {
    if (auto* s = static_cast<RoccNativeSender*>(raw)) {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->sender = nullptr;
        s->objc_factory = nullptr;
    }
}

void ReleaseNativeReceiverResources(void* raw) {
    if (auto* r = static_cast<RoccNativeReceiver*>(raw)) {
        std::lock_guard<std::mutex> lock(r->mutex);
        r->receiver = nullptr;
    }
}

void ReleaseNativeTransceiverResources(void* raw) {
    if (auto* tx = static_cast<RoccNativeTransceiver*>(raw)) {
        std::lock_guard<std::mutex> lock(tx->mutex);
        tx->transceiver = nullptr;
        tx->factory = nullptr;
        tx->objc_factory = nullptr;
    }
}

template <typename HandleT>
void DestroyNativeHandle(HandleT* handle, void (*release_fn)(void*)) {
    if (!handle) return;
    auto reg = handle->registry;
    if (reg) {
        reg->DestroyHandle(handle, release_fn);
        return;
    }
    if (release_fn) release_fn(handle);
    delete handle;
}

}  // namespace

::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> CreateSdkAudioDeviceModule() {
    return ::webrtc::make_ref_counted<SdkAudioDeviceModule>();
}

::webrtc::scoped_refptr<::webrtc::AudioProcessing> CreateSdkAudioProcessing() {
    ::webrtc::AudioProcessing::Config cfg;
    cfg.high_pass_filter.enabled = true;
    cfg.echo_canceller.enabled = true;
    cfg.noise_suppression.enabled = true;
    cfg.noise_suppression.level = ::webrtc::AudioProcessing::Config::NoiseSuppression::kHigh;
    cfg.gain_controller2.enabled = true;
    cfg.gain_controller2.adaptive_digital.enabled = true;
    return ::webrtc::BuiltinAudioProcessingBuilder(cfg).Build(::webrtc::CreateEnvironment());
}

RoccNativeTrack* WrapNativeMediaTrack(
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!track) return nullptr;
    auto* wrapped = new RoccNativeTrack();
    wrapped->registry = registry;
    wrapped->track = std::move(track);
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeTrackResources);
    }
    return wrapped;
}

RoccNativeSender* WrapNativeSenderHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender,
    const std::shared_ptr<FactoryResourceRegistry>& registry,
    void* objc_factory) {
    if (!sender) return nullptr;
    auto* wrapped = new RoccNativeSender();
    wrapped->registry = registry;
    wrapped->sender = std::move(sender);
    wrapped->objc_factory = objc_factory;
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeSenderResources);
    }
    return wrapped;
}

RoccNativeReceiver* WrapNativeReceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!receiver) return nullptr;
    auto* wrapped = new RoccNativeReceiver();
    wrapped->registry = registry;
    wrapped->receiver = std::move(receiver);
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeReceiverResources);
    }
    return wrapped;
}

RoccNativeTransceiver* WrapNativeTransceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> tx,
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
    const std::shared_ptr<FactoryResourceRegistry>& registry,
    void* objc_factory) {
    if (!tx) return nullptr;
    auto* wrapped = new RoccNativeTransceiver();
    wrapped->registry = registry;
    wrapped->transceiver = std::move(tx);
    wrapped->factory = std::move(factory);
    wrapped->objc_factory = objc_factory;
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeTransceiverResources);
    }
    return wrapped;
}

// -----------------------------------------------------------------------------
// VideoSource
// -----------------------------------------------------------------------------

RoccNativeVideoSource* NativeVideoSource_Create(
    RoccNativeFactory* factory, bool is_screencast, bool needs_denoising, char* err_buf, size_t err_cap) {
    if (!factory || !factory->factory) {
        WriteNativeErr(err_buf, err_cap, "Factory is not initialized");
        return nullptr;
    }
    auto src = ::webrtc::make_ref_counted<SdkVideoTrackSource>(is_screencast, needs_denoising);
    if (!src) {
        WriteNativeErr(err_buf, err_cap, "Failed to create SdkVideoTrackSource");
        return nullptr;
    }
    auto* handle = new RoccNativeVideoSource();
    handle->registry = factory->registry;
    handle->source = std::move(src);
    if (handle->registry) {
        handle->registry->Register(handle, &ReleaseNativeVideoSourceResources);
    }
    return handle;
}

void NativeVideoSource_Destroy(RoccNativeVideoSource* src) {
    DestroyNativeHandle(src, &ReleaseNativeVideoSourceResources);
}

int NativeVideoSource_PushFrame(RoccNativeVideoSource* src,
                                int width,
                                int height,
                                int pixel_format,
                                int rotation_deg,
                                int64_t timestamp_us,
                                const uint8_t* data,
                                size_t data_size,
                                int stride_y,
                                int stride_u,
                                int stride_v,
                                char* err_buf,
                                size_t err_cap) {
    auto s = CopyVideoSourceRef(src);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "VideoSource is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = s->PushRawFrame(width,
                                height,
                                pixel_format,
                                rotation_deg,
                                timestamp_us,
                                data,
                                data_size,
                                stride_y,
                                stride_u,
                                stride_v);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

int NativeVideoSource_PushView(RoccNativeVideoSource* src,
                               int width,
                               int height,
                               int pixel_format,
                               int rotation_deg,
                               int64_t timestamp_us,
                               const uint8_t* plane_y,
                               const uint8_t* plane_u,
                               const uint8_t* plane_v,
                               int stride_y,
                               int stride_u,
                               int stride_v,
                               size_t total_bytes_hint,
                               void* retain_token,
                               void* (*retain_fn)(void*),
                               void (*release_fn)(void*),
                               char* err_buf,
                               size_t err_cap) {
    auto s = CopyVideoSourceRef(src);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "VideoSource is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = s->PushView(width,
                            height,
                            pixel_format,
                            rotation_deg,
                            timestamp_us,
                            plane_y,
                            plane_u,
                            plane_v,
                            stride_y,
                            stride_u,
                            stride_v,
                            total_bytes_hint,
                            retain_token,
                            retain_fn,
                            release_fn);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

int NativeVideoSource_PushNative(RoccNativeVideoSource* src,
                                 int width,
                                 int height,
                                 int pixel_format,
                                 int rotation_deg,
                                 int64_t timestamp_us,
                                 int native_type,
                                 void* native_handle,
                                 void* native_aux_handle,
                                 void* retain_token,
                                 void* (*retain_fn)(void*),
                                 void (*release_fn)(void*),
                                 char* err_buf,
                                 size_t err_cap) {
    auto s = CopyVideoSourceRef(src);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "VideoSource is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = s->PushNative(width,
                              height,
                              pixel_format,
                              rotation_deg,
                              timestamp_us,
                              native_type,
                              native_handle,
                              native_aux_handle,
                              retain_token,
                              retain_fn,
                              release_fn);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

uint64_t NativeVideoSource_DeliveredFrames(RoccNativeVideoSource* src) {
    auto s = CopyVideoSourceRef(src);
    return s ? s->DeliveredFrames() : 0;
}

uint64_t NativeVideoSource_DroppedFrames(RoccNativeVideoSource* src) {
    auto s = CopyVideoSourceRef(src);
    return s ? s->DroppedFrames() : 0;
}

::webrtc::VideoTrackSourceInterface* NativeVideoSource_Raw(RoccNativeVideoSource* src) {
    return CopyVideoSourceRef(src).get();
}

// -----------------------------------------------------------------------------
// AudioSource
// -----------------------------------------------------------------------------

RoccNativeAudioSource* NativeAudioSource_Create(RoccNativeFactory* factory,
                                                bool echo_cancellation,
                                                bool auto_gain_control,
                                                bool noise_suppression,
                                                bool highpass_filter,
                                                int input_mode,
                                                char* err_buf,
                                                size_t err_cap) {
    if (!factory || !factory->factory) {
        WriteNativeErr(err_buf, err_cap, "Factory is not initialized");
        return nullptr;
    }
    ::webrtc::AudioOptions opts;
    opts.echo_cancellation = echo_cancellation;
    opts.auto_gain_control = auto_gain_control;
    opts.noise_suppression = noise_suppression;
    opts.highpass_filter = highpass_filter;
    if (factory->adm) {
        auto* sdk_adm = static_cast<SdkAudioDeviceModule*>(factory->adm.get());
        if (factory->worker_thread_raw) {
            factory->worker_thread_raw->BlockingCall([&] { sdk_adm->ConfigureInputMode(input_mode); });
        } else {
            sdk_adm->ConfigureInputMode(input_mode);
        }
    }
    auto src = ::webrtc::make_ref_counted<SdkAudioSource>(opts, factory->adm);
    if (!src) {
        WriteNativeErr(err_buf, err_cap, "Failed to create SdkAudioSource");
        return nullptr;
    }
    auto* handle = new RoccNativeAudioSource();
    handle->registry = factory->registry;
    handle->source = std::move(src);
    if (handle->registry) {
        handle->registry->Register(handle, &ReleaseNativeAudioSourceResources);
    }
    return handle;
}

int NativeFactory_ListAudioDevices(RoccNativeFactory* factory,
                                   int kind,
                                   NativeAudioDeviceFn cb,
                                   void* ctx,
                                   char* err_buf,
                                   size_t err_cap) {
    if (!factory || !factory->adm) {
        WriteNativeErr(err_buf, err_cap, "AudioDeviceModule is not enabled for this client");
        return static_cast<int>(ErrorCode::Unsupported);
    }
    auto* sdk_adm = static_cast<SdkAudioDeviceModule*>(factory->adm.get());
    if (factory->worker_thread_raw) {
        factory->worker_thread_raw->BlockingCall([&] { sdk_adm->EnumerateDevices(kind, cb, ctx); });
    } else {
        sdk_adm->EnumerateDevices(kind, cb, ctx);
    }
    return 0;
}

int NativeFactory_SetAudioInputDevice(RoccNativeFactory* factory,
                                      const char* device_id_or_index,
                                      char* err_buf,
                                      size_t err_cap) {
    if (!factory || !factory->adm) {
        WriteNativeErr(err_buf, err_cap, "AudioDeviceModule is not enabled for this client");
        return static_cast<int>(ErrorCode::Unsupported);
    }
    auto* sdk_adm = static_cast<SdkAudioDeviceModule*>(factory->adm.get());
    const std::string spec = device_id_or_index ? device_id_or_index : "";
    Error err = Error::Ok();
    if (factory->worker_thread_raw) {
        factory->worker_thread_raw->BlockingCall([&] { err = sdk_adm->SelectInputDevice(spec); });
    } else {
        err = sdk_adm->SelectInputDevice(spec);
    }
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

int NativeFactory_SetAudioOutputDevice(RoccNativeFactory* factory,
                                       const char* device_id_or_index,
                                       char* err_buf,
                                       size_t err_cap) {
    if (!factory || !factory->adm) {
        WriteNativeErr(err_buf, err_cap, "AudioDeviceModule is not enabled for this client");
        return static_cast<int>(ErrorCode::Unsupported);
    }
    auto* sdk_adm = static_cast<SdkAudioDeviceModule*>(factory->adm.get());
    const std::string spec = device_id_or_index ? device_id_or_index : "";
    Error err = Error::Ok();
    if (factory->worker_thread_raw) {
        factory->worker_thread_raw->BlockingCall([&] { err = sdk_adm->SelectOutputDevice(spec); });
    } else {
        err = sdk_adm->SelectOutputDevice(spec);
    }
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

int NativeFactory_SetExternalAudioInput(RoccNativeFactory* factory,
                                        bool external_only,
                                        char* err_buf,
                                        size_t err_cap) {
    if (!factory || !factory->adm) {
        WriteNativeErr(err_buf, err_cap, "AudioDeviceModule is not enabled for this client");
        return static_cast<int>(ErrorCode::Unsupported);
    }
    auto* sdk_adm = static_cast<SdkAudioDeviceModule*>(factory->adm.get());
    if (factory->worker_thread_raw) {
        factory->worker_thread_raw->BlockingCall([&] { sdk_adm->SetExternalAudioInput(external_only); });
    } else {
        sdk_adm->SetExternalAudioInput(external_only);
    }
    return 0;
}

void NativeAudioSource_Destroy(RoccNativeAudioSource* src) {
    DestroyNativeHandle(src, &ReleaseNativeAudioSourceResources);
}

int NativeAudioSource_PushPcm16(RoccNativeAudioSource* src,
                                const int16_t* samples,
                                int sample_rate_hz,
                                size_t channels,
                                size_t frames_per_channel,
                                char* err_buf,
                                size_t err_cap) {
    auto s = CopyAudioSourceRef(src);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "AudioSource is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = s->PushPcm16(samples, sample_rate_hz, channels, frames_per_channel);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

int NativeAudioSource_SetVolume(RoccNativeAudioSource* src,
                                double volume,
                                char* err_buf,
                                size_t err_cap) {
    auto s = CopyAudioSourceRef(src);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "AudioSource is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (volume < 0.0 || volume > 10.0) {
        WriteNativeErr(err_buf, err_cap, "AudioSource volume must be in [0.0, 10.0]");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    s->SetVolume(volume);
    return 0;
}

double NativeAudioSource_Volume(RoccNativeAudioSource* src) {
    auto s = CopyAudioSourceRef(src);
    return s ? s->Volume() : 1.0;
}

uint64_t NativeAudioSource_DeliveredSamples(RoccNativeAudioSource* src) {
    auto s = CopyAudioSourceRef(src);
    return s ? s->DeliveredSamples() : 0;
}

::webrtc::AudioSourceInterface* NativeAudioSource_Raw(RoccNativeAudioSource* src) {
    return CopyAudioSourceRef(src).get();
}

// -----------------------------------------------------------------------------
// MediaTrack (Video / Audio)
// -----------------------------------------------------------------------------

RoccNativeTrack* NativeTrack_CreateVideo(RoccNativeFactory* factory,
                                         const char* track_id,
                                         RoccNativeVideoSource* source,
                                         char* err_buf,
                                         size_t err_cap) {
    auto s = CopyVideoSourceRef(source);
    if (!factory || !factory->factory || !track_id || track_id[0] == '\0' || !s) {
        WriteNativeErr(err_buf, err_cap, "Invalid factory, track_id, or VideoSource");
        return nullptr;
    }
    auto vt = factory->factory->CreateVideoTrack(s, track_id);
    if (!vt) {
        WriteNativeErr(err_buf, err_cap, "PeerConnectionFactory::CreateVideoTrack failed");
        return nullptr;
    }
    return WrapNativeMediaTrack(vt, factory->registry);
}

RoccNativeTrack* NativeTrack_CreateAudio(RoccNativeFactory* factory,
                                         const char* track_id,
                                         RoccNativeAudioSource* source,
                                         char* err_buf,
                                         size_t err_cap) {
    if (!factory || !factory->factory || !track_id || track_id[0] == '\0') {
        WriteNativeErr(err_buf, err_cap, "Invalid factory or track_id");
        return nullptr;
    }
    auto s = CopyAudioSourceRef(source);
    auto at = factory->factory->CreateAudioTrack(
        std::string(track_id), s.get());
    if (!at) {
        WriteNativeErr(err_buf, err_cap, "PeerConnectionFactory::CreateAudioTrack failed");
        return nullptr;
    }
    auto* wrapped = new RoccNativeTrack();
    wrapped->registry = factory->registry;
    wrapped->track = std::move(at);
    wrapped->local_audio_source = std::move(s);
    if (factory->registry) {
        factory->registry->Register(wrapped, &ReleaseNativeTrackResources);
    }
    return wrapped;
}

void NativeTrack_Destroy(RoccNativeTrack* track) {
    DestroyNativeHandle(track, &ReleaseNativeTrackResources);
}

int NativeTrack_Kind(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    if (!t) return static_cast<int>(MediaKind::Video);
    return (t->kind() == ::webrtc::MediaStreamTrackInterface::kAudioKind)
               ? static_cast<int>(MediaKind::Audio)
               : static_cast<int>(MediaKind::Video);
}

void NativeTrack_Id(RoccNativeTrack* track, NativeStringItemFn cb, void* ctx) {
    auto t = CopyTrackRef(track);
    if (!t || !cb) return;
    const std::string id = t->id();
    cb(ctx, id.c_str());
}

bool NativeTrack_IsEnabled(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    return t ? t->enabled() : false;
}

int NativeTrack_SetEnabled(RoccNativeTrack* track, bool enabled, char* err_buf, size_t err_cap) {
    auto t = CopyTrackRef(track);
    if (!t) {
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!t->set_enabled(enabled)) {
        WriteNativeErr(err_buf, err_cap, "set_enabled failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

int NativeTrack_State(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    if (!t) return static_cast<int>(TrackState::Ended);
    return (t->state() == ::webrtc::MediaStreamTrackInterface::kLive)
               ? static_cast<int>(TrackState::Live)
               : static_cast<int>(TrackState::Ended);
}

int NativeTrack_GetContentHint(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    if (!t || t->kind() != ::webrtc::MediaStreamTrackInterface::kVideoKind) {
        return static_cast<int>(VideoContentHint::None);
    }
    auto* vt = static_cast<::webrtc::VideoTrackInterface*>(t.get());
    switch (vt->content_hint()) {
        case ::webrtc::VideoTrackInterface::ContentHint::kFluid:
            return static_cast<int>(VideoContentHint::Fluid);
        case ::webrtc::VideoTrackInterface::ContentHint::kDetailed:
            return static_cast<int>(VideoContentHint::Detailed);
        case ::webrtc::VideoTrackInterface::ContentHint::kText:
            return static_cast<int>(VideoContentHint::Text);
        case ::webrtc::VideoTrackInterface::ContentHint::kNone:
            return static_cast<int>(VideoContentHint::None);
    }
    return static_cast<int>(VideoContentHint::None);
}

int NativeTrack_SetContentHint(
    RoccNativeTrack* track, int hint, char* err_buf, size_t err_cap) {
    auto t = CopyTrackRef(track);
    if (!t || t->kind() != ::webrtc::MediaStreamTrackInterface::kVideoKind) {
        WriteNativeErr(err_buf, err_cap, "Not a VideoTrack");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto* vt = static_cast<::webrtc::VideoTrackInterface*>(t.get());
    ::webrtc::VideoTrackInterface::ContentHint native_hint =
        ::webrtc::VideoTrackInterface::ContentHint::kNone;
    switch (static_cast<VideoContentHint>(hint)) {
        case VideoContentHint::Fluid:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kFluid;
            break;
        case VideoContentHint::Detailed:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kDetailed;
            break;
        case VideoContentHint::Text:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kText;
            break;
        case VideoContentHint::None:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kNone;
            break;
    }
    vt->set_content_hint(native_hint);
    return 0;
}

void NativeTrack_SetVideoSink(RoccNativeTrack* track, NativeVideoFrameFn cb, void* ctx) {
    if (!track) return;
    std::lock_guard<std::mutex> lock(track->mutex);
    auto* vt = (track->track &&
                track->track->kind() == ::webrtc::MediaStreamTrackInterface::kVideoKind)
                   ? static_cast<::webrtc::VideoTrackInterface*>(track->track.get())
                   : nullptr;
    if (track->video_sink) {
        if (vt) vt->RemoveSink(track->video_sink.get());
        track->video_sink.reset();
    }
    if (vt && cb) {
        track->video_sink = std::make_unique<SdkVideoSinkBridge>(cb, ctx);
        vt->AddOrUpdateSink(track->video_sink.get(), ::webrtc::VideoSinkWants());
    }
}

void NativeTrack_SetAudioSink(RoccNativeTrack* track, NativeAudioDataFn cb, void* ctx) {
    if (!track) return;
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> native_track;
    ::webrtc::scoped_refptr<SdkAudioSource> local_src;
    std::shared_ptr<SdkAudioSinkBridge> old_sink;
    std::shared_ptr<SdkAudioSinkBridge> new_sink;
    {
        std::lock_guard<std::mutex> lock(track->mutex);
        native_track = track->track;
        local_src = track->local_audio_source;
        old_sink = std::move(track->audio_sink);
        auto* at = (native_track &&
                    native_track->kind() == ::webrtc::MediaStreamTrackInterface::kAudioKind)
                       ? static_cast<::webrtc::AudioTrackInterface*>(native_track.get())
                       : nullptr;
        if (at && cb) {
            new_sink = std::make_shared<SdkAudioSinkBridge>(cb, ctx);
            track->audio_sink = new_sink;
        }
        if (local_src) {
            track->retired_audio_sinks.erase(
                std::remove_if(track->retired_audio_sinks.begin(),
                               track->retired_audio_sinks.end(),
                               [&](const std::shared_ptr<SdkAudioSinkBridge>& retired) {
                                   return !local_src->HasActiveDispatchesFor(retired.get());
                               }),
                track->retired_audio_sinks.end());
        }
    }

    auto* at = (native_track &&
                native_track->kind() == ::webrtc::MediaStreamTrackInterface::kAudioKind)
                   ? static_cast<::webrtc::AudioTrackInterface*>(native_track.get())
                   : nullptr;
    if (old_sink) {
        old_sink->Disable();
        if (at) {
            if (local_src) {
                const auto self_tid = std::this_thread::get_id();
                local_src->PrepareProxyRemoveSink(old_sink.get(), self_tid);
                at->RemoveSink(old_sink.get());
                local_src->FinishProxyRemoveSink(old_sink.get(), self_tid);
                local_src->MarkUserSink(old_sink.get(), false);
            } else {
                at->RemoveSink(old_sink.get());
            }
        }
        if (local_src && local_src->HasActiveDispatchesFor(old_sink.get())) {
            std::lock_guard<std::mutex> lock(track->mutex);
            track->retired_audio_sinks.push_back(std::move(old_sink));
        } else {
            old_sink.reset();
        }
    }
    if (at && new_sink) {
        if (local_src) {
            local_src->MarkUserSink(new_sink.get(), true);
        }
        at->AddSink(new_sink.get());
    }
}

::webrtc::MediaStreamTrackInterface* NativeTrack_Raw(RoccNativeTrack* track) {
    return CopyTrackRef(track).get();
}

::webrtc::VideoTrackInterface* NativeTrack_RawVideo(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    if (!t || t->kind() != ::webrtc::MediaStreamTrackInterface::kVideoKind) return nullptr;
    return static_cast<::webrtc::VideoTrackInterface*>(t.get());
}

::webrtc::AudioTrackInterface* NativeTrack_RawAudio(RoccNativeTrack* track) {
    auto t = CopyTrackRef(track);
    if (!t || t->kind() != ::webrtc::MediaStreamTrackInterface::kAudioKind) return nullptr;
    return static_cast<::webrtc::AudioTrackInterface*>(t.get());
}

// -----------------------------------------------------------------------------
// PeerConnection Media & Transceivers
// -----------------------------------------------------------------------------

RoccNativeSender* NativePc_AddTrack(RoccNativePc* pc,
                                    RoccNativeTrack* track,
                                    const char* const* stream_ids,
                                    size_t stream_id_count,
                                    int* out_err_code,
                                    char* err_buf,
                                    size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    auto native_track = CopyTrackRef(track);
    if (!native_track) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidArgument);
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return nullptr;
    }

    std::vector<std::string> ids;
    ids.reserve(stream_id_count);
    for (size_t i = 0; i < stream_id_count; ++i) {
        if (stream_ids && stream_ids[i]) ids.emplace_back(stream_ids[i]);
    }
    ToChromiumVector(ids);
    auto res = snap.pc->AddTrack(native_track, ids);
    ToAppleVector(ids);

    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeSenderHandle(res.MoveValue(), pc->registry, snap.objc_factory);
}

int NativePc_RemoveTrack(
    RoccNativePc* pc, RoccNativeSender* sender, char* err_buf, size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto native_sender = CopySenderRef(sender);
    if (!native_sender) {
        WriteNativeErr(err_buf, err_cap, "RtpSender is null");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    auto err = snap.pc->RemoveTrackOrError(native_sender);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return FromNativeRtcErrorType(err.type());
    }
    return 0;
}

RoccNativeTransceiver* NativePc_AddTransceiverByKind(RoccNativePc* pc,
                                                     int kind,
                                                     const NativeTransceiverInitSpec* init,
                                                     int* out_err_code,
                                                     char* err_buf,
                                                     size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    auto native_init = BuildNativeTransceiverInit(init);
    ToChromiumVector(native_init.stream_ids);
    ToChromiumVector(native_init.send_encodings);
    auto res = snap.pc->AddTransceiver(ToNativeMediaType(kind), native_init);
    ToAppleVector(native_init.send_encodings);
    ToAppleVector(native_init.stream_ids);
    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeTransceiverHandle(res.MoveValue(), snap.factory, pc->registry, snap.objc_factory);
}

RoccNativeTransceiver* NativePc_AddTransceiverByTrack(RoccNativePc* pc,
                                                      RoccNativeTrack* track,
                                                      const NativeTransceiverInitSpec* init,
                                                      int* out_err_code,
                                                      char* err_buf,
                                                      size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    auto native_track = CopyTrackRef(track);
    if (!native_track) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidArgument);
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return nullptr;
    }
    auto native_init = BuildNativeTransceiverInit(init);
    ToChromiumVector(native_init.stream_ids);
    ToChromiumVector(native_init.send_encodings);
    auto res = snap.pc->AddTransceiver(native_track, native_init);
    ToAppleVector(native_init.send_encodings);
    ToAppleVector(native_init.stream_ids);
    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeTransceiverHandle(res.MoveValue(), snap.factory, pc->registry, snap.objc_factory);
}

void NativePc_ForEachSender(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeSender*), void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap || !cb) return;
    auto senders = snap.pc->GetSenders();
    ToAppleVector(senders);
    for (auto& s : senders) {
        if (s) cb(ctx, WrapNativeSenderHandle(s, pc->registry, snap.objc_factory));
    }
}

void NativePc_ForEachReceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeReceiver*), void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap || !cb) return;
    auto receivers = snap.pc->GetReceivers();
    ToAppleVector(receivers);
    for (auto& r : receivers) {
        if (r) cb(ctx, WrapNativeReceiverHandle(r, pc->registry));
    }
}

void NativePc_ForEachTransceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeTransceiver*), void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap || !cb) return;
    auto transceivers = snap.pc->GetTransceivers();
    ToAppleVector(transceivers);
    for (auto& tx : transceivers) {
        if (tx) cb(ctx, WrapNativeTransceiverHandle(tx, snap.factory, pc->registry, snap.objc_factory));
    }
}

// -----------------------------------------------------------------------------
// RtpSender / RtpReceiver / RtpTransceiver
// -----------------------------------------------------------------------------

void NativeSender_Destroy(RoccNativeSender* sender) {
    DestroyNativeHandle(sender, &ReleaseNativeSenderResources);
}

void NativeSender_Id(RoccNativeSender* sender, NativeStringItemFn cb, void* ctx) {
    auto s = CopySenderRef(sender);
    if (!s || !cb) return;
    const std::string id = s->id();
    cb(ctx, id.c_str());
}

int NativeSender_Kind(RoccNativeSender* sender) {
    auto s = CopySenderRef(sender);
    if (!s) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(s->media_type()));
}

uint32_t NativeSender_Ssrc(RoccNativeSender* sender) {
    auto s = CopySenderRef(sender);
    return s ? s->ssrc() : 0;
}

RoccNativeTrack* NativeSender_Track(RoccNativeSender* sender) {
    auto s = CopySenderRef(sender);
    if (!s) return nullptr;
    return WrapNativeMediaTrack(s->track(), sender->registry);
}

int NativeSender_SetTrack(
    RoccNativeSender* sender, RoccNativeTrack* track, char* err_buf, size_t err_cap) {
    auto s = CopySenderRef(sender);
    if (!s) {
        WriteNativeErr(err_buf, err_cap, "Sender is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto native_track = CopyTrackRef(track);
    if (!s->SetTrack(native_track.get())) {
        WriteNativeErr(err_buf, err_cap, "RtpSender::SetTrack failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

void NativeSender_ForEachStreamId(
    RoccNativeSender* sender, NativeStringItemFn cb, void* ctx) {
    auto s = CopySenderRef(sender);
    if (!s || !cb) return;
    auto ids = s->stream_ids();
    ToAppleVector(ids);
    for (const auto& id : ids) {
        cb(ctx, id.c_str());
    }
}

int NativeSender_SetEncodingConfig(RoccNativeSender* sender,
                                   const NativeEncodingSpec* encoding,
                                   int degradation_pref,
                                   char* err_buf,
                                   size_t err_cap) {
    auto s = CopySenderRef(sender);
    if (!s || !encoding) {
        WriteNativeErr(err_buf, err_cap, "Invalid RtpSender or encoding spec");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    if (encoding->max_bitrate_bps < 0 || encoding->min_bitrate_bps < 0 ||
        (encoding->min_bitrate_bps > 0 && encoding->max_bitrate_bps > 0 &&
         encoding->min_bitrate_bps > encoding->max_bitrate_bps)) {
        WriteNativeErr(err_buf, err_cap,
                       "Invalid bitrate range: min_bitrate_bps exceeds max_bitrate_bps");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    if (encoding->max_framerate < 0.0) {
        WriteNativeErr(err_buf, err_cap, "Invalid max_framerate: must be non-negative");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    if (encoding->scale_resolution_down_by < 0.0 ||
        (encoding->scale_resolution_down_by > 0.0 && encoding->scale_resolution_down_by < 1.0)) {
        WriteNativeErr(err_buf, err_cap, "Invalid scale_resolution_down_by: must be >= 1.0");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
#ifdef __APPLE__
    void* objc_factory = nullptr;
    {
        std::lock_guard<std::mutex> lock(sender->mutex);
        objc_factory = sender->objc_factory;
    }
    return MacSetSenderEncodingConfig(objc_factory,
                                      s.get(),
                                      encoding->max_bitrate_bps,
                                      encoding->min_bitrate_bps,
                                      encoding->max_framerate,
                                      encoding->scale_resolution_down_by,
                                      encoding->active,
                                      degradation_pref,
                                      err_buf,
                                      err_cap);
#else
    ::webrtc::RtpParameters params = s->GetParameters();
    if (params.encodings.empty()) {
        params.encodings.emplace_back();
    }
    ApplyEncodingSpec(*encoding, params.encodings[0]);
    params.degradation_preference = ToNativeDegradation(degradation_pref);

    ::webrtc::RTCError err = s->SetParameters(params);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return FromNativeRtcErrorType(err.type());
    }
    return 0;
#endif
}

::webrtc::RtpSenderInterface* NativeSender_Raw(RoccNativeSender* sender) {
    return CopySenderRef(sender).get();
}

void NativeReceiver_Destroy(RoccNativeReceiver* receiver) {
    DestroyNativeHandle(receiver, &ReleaseNativeReceiverResources);
}

void NativeReceiver_Id(RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx) {
    auto r = CopyReceiverRef(receiver);
    if (!r || !cb) return;
    const std::string id = r->id();
    cb(ctx, id.c_str());
}

int NativeReceiver_Kind(RoccNativeReceiver* receiver) {
    auto r = CopyReceiverRef(receiver);
    if (!r) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(r->media_type()));
}

RoccNativeTrack* NativeReceiver_Track(RoccNativeReceiver* receiver) {
    auto r = CopyReceiverRef(receiver);
    if (!r) return nullptr;
    return WrapNativeMediaTrack(r->track(), receiver->registry);
}

void NativeReceiver_ForEachStreamId(
    RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx) {
    auto r = CopyReceiverRef(receiver);
    if (!r || !cb) return;
    auto ids = r->stream_ids();
    ToAppleVector(ids);
    for (const auto& id : ids) {
        cb(ctx, id.c_str());
    }
}

::webrtc::RtpReceiverInterface* NativeReceiver_Raw(RoccNativeReceiver* receiver) {
    return CopyReceiverRef(receiver).get();
}

void NativeTransceiver_Destroy(RoccNativeTransceiver* tx) {
    DestroyNativeHandle(tx, &ReleaseNativeTransceiverResources);
}

bool NativeTransceiver_Mid(RoccNativeTransceiver* tx, NativeStringItemFn cb, void* ctx) {
    auto t = CopyTransceiverRef(tx);
    if (!t) return false;
    auto m = t->mid();
    if (!m.has_value()) return false;
    if (cb) cb(ctx, m->c_str());
    return true;
}

int NativeTransceiver_Kind(RoccNativeTransceiver* tx) {
    auto t = CopyTransceiverRef(tx);
    if (!t) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(t->media_type()));
}

int NativeTransceiver_Direction(RoccNativeTransceiver* tx) {
    auto t = CopyTransceiverRef(tx);
    if (!t) return static_cast<int>(TransceiverDirection::Stopped);
    return static_cast<int>(FromNativeDirection(t->direction()));
}

int NativeTransceiver_SetDirection(
    RoccNativeTransceiver* tx, int direction, char* err_buf, size_t err_cap) {
    auto t = CopyTransceiverRef(tx);
    if (!t) {
        WriteNativeErr(err_buf, err_cap, "Transceiver is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto err = t->SetDirectionWithError(ToNativeDirection(direction));
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return FromNativeRtcErrorType(err.type());
    }
    return 0;
}

bool NativeTransceiver_CurrentDirection(RoccNativeTransceiver* tx, int* out_direction) {
    auto t = CopyTransceiverRef(tx);
    if (!t || !out_direction) return false;
    auto dir = t->current_direction();
    if (!dir.has_value()) return false;
    *out_direction = static_cast<int>(FromNativeDirection(*dir));
    return true;
}

bool NativeTransceiver_IsStopped(RoccNativeTransceiver* tx) {
    auto t = CopyTransceiverRef(tx);
    return t ? t->stopped() : true;
}

int NativeTransceiver_Stop(RoccNativeTransceiver* tx, char* err_buf, size_t err_cap) {
    auto t = CopyTransceiverRef(tx);
    if (!t) {
        WriteNativeErr(err_buf, err_cap, "Transceiver is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto err = t->StopStandard();
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return FromNativeRtcErrorType(err.type());
    }
    return 0;
}

RoccNativeSender* NativeTransceiver_Sender(RoccNativeTransceiver* tx) {
    auto t = CopyTransceiverRef(tx);
    if (!t) return nullptr;
    void* objc_factory = nullptr;
    {
        std::lock_guard<std::mutex> lock(tx->mutex);
        objc_factory = tx->objc_factory;
    }
    return WrapNativeSenderHandle(t->sender(), tx->registry, objc_factory);
}

RoccNativeReceiver* NativeTransceiver_Receiver(RoccNativeTransceiver* tx) {
    auto t = CopyTransceiverRef(tx);
    if (!t) return nullptr;
    return WrapNativeReceiverHandle(t->receiver(), tx->registry);
}

int NativeTransceiver_SetCodecPreferences(RoccNativeTransceiver* tx,
                                          const char* const* codec_names,
                                          size_t count,
                                          char* err_buf,
                                          size_t err_cap) {
    auto t = CopyTransceiverRef(tx);
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
#ifdef __APPLE__
    void* objc_factory = nullptr;
#endif
    if (tx) {
        std::lock_guard<std::mutex> lock(tx->mutex);
        factory = tx->factory;
#ifdef __APPLE__
        objc_factory = tx->objc_factory;
#endif
    }
    if (!t || !factory) {
        WriteNativeErr(err_buf, err_cap, "Transceiver or factory is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!codec_names || count == 0) {
        WriteNativeErr(err_buf, err_cap, "Codec preference list must not be empty");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }

#ifdef __APPLE__
    return MacSetTransceiverCodecPreferences(
        objc_factory, t.get(), codec_names, count, err_buf, err_cap);
#else
    auto canonical_codec = [](const std::string& name) -> std::string {
        std::string upper = ToUpperAscii(name);
        if (upper == "HEVC") return "H265";
        return upper;
    };

    std::vector<std::string> wanted;
    wanted.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (codec_names[i] && codec_names[i][0] != '\0') {
            wanted.push_back(canonical_codec(codec_names[i]));
        }
    }
    if (wanted.empty()) {
        WriteNativeErr(err_buf, err_cap, "Codec preference names must not be empty");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }

    auto caps = factory->GetRtpSenderCapabilities(t->media_type());
    auto rank_codec = [&wanted, &canonical_codec](const std::string& name) -> size_t {
        const std::string upper = canonical_codec(name);
        for (size_t i = 0; i < wanted.size(); ++i) {
            if (wanted[i] == upper) return i;
        }
        return wanted.size();
    };

    bool found_any = false;
    for (const auto& c : caps.codecs) {
        if (rank_codec(c.name) < wanted.size()) {
            found_any = true;
            break;
        }
    }
    if (!found_any) {
        WriteNativeErr(err_buf, err_cap, "No matching codec found in sender capabilities");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    std::stable_sort(caps.codecs.begin(), caps.codecs.end(), [&](const auto& a, const auto& b) {
        return rank_codec(a.name) < rank_codec(b.name);
    });
    auto err = t->SetCodecPreferences(
        std::span<::webrtc::RtpCodecCapability>(caps.codecs.data(), caps.codecs.size()));

    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return FromNativeRtcErrorType(err.type());
    }
    return 0;
#endif
}

::webrtc::RtpTransceiverInterface* NativeTransceiver_Raw(RoccNativeTransceiver* tx) {
    return CopyTransceiverRef(tx).get();
}

bool NativeVideoFrame_ConvertToBgra(int pixel_format,
                                    int width,
                                    int height,
                                    const uint8_t* plane_y,
                                    int stride_y,
                                    const uint8_t* plane_u,
                                    int stride_u,
                                    const uint8_t* plane_v,
                                    int stride_v,
                                    uint8_t* dst_bgra,
                                    int dst_stride_bytes) {
    if (width <= 0 || height <= 0 || !plane_y || !dst_bgra || dst_stride_bytes < width * 4) {
        return false;
    }
    switch (static_cast<PixelFormat>(pixel_format)) {
        case PixelFormat::I420: {
            if (!plane_u || !plane_v) return false;
            return libyuv::I420ToARGB(
                       plane_y, stride_y, plane_u, stride_u, plane_v, stride_v,
                       dst_bgra, dst_stride_bytes, width, height) == 0;
        }
        case PixelFormat::NV12: {
            if (!plane_u) return false;
            return libyuv::NV12ToARGB(
                       plane_y, stride_y, plane_u, stride_u,
                       dst_bgra, dst_stride_bytes, width, height) == 0;
        }
        case PixelFormat::BGRA: {
            libyuv::CopyPlane(plane_y, stride_y, dst_bgra, dst_stride_bytes, width * 4, height);
            return true;
        }
        case PixelFormat::RGBA: {
            return libyuv::ABGRToARGB(
                       plane_y, stride_y, dst_bgra, dst_stride_bytes, width, height) == 0;
        }
    }
    return false;
}

bool NativeVideoFrame_ConvertToI420(int pixel_format,
                                    int width,
                                    int height,
                                    const uint8_t* plane_y,
                                    int stride_y,
                                    const uint8_t* plane_u,
                                    int stride_u,
                                    const uint8_t* plane_v,
                                    int stride_v,
                                    uint8_t* dst_y,
                                    int dst_stride_y,
                                    uint8_t* dst_u,
                                    int dst_stride_u,
                                    uint8_t* dst_v,
                                    int dst_stride_v) {
    if (width <= 0 || height <= 0 || !plane_y || !dst_y || !dst_u || !dst_v ||
        dst_stride_y < width || dst_stride_u < (width + 1) / 2 || dst_stride_v < (width + 1) / 2) {
        return false;
    }
    switch (static_cast<PixelFormat>(pixel_format)) {
        case PixelFormat::I420: {
            if (!plane_u || !plane_v) return false;
            const int uv_w = (width + 1) / 2;
            const int uv_h = (height + 1) / 2;
            CopyPlaneRows(plane_y, stride_y, dst_y, dst_stride_y, width, height);
            CopyPlaneRows(plane_u, stride_u, dst_u, dst_stride_u, uv_w, uv_h);
            CopyPlaneRows(plane_v, stride_v, dst_v, dst_stride_v, uv_w, uv_h);
            return true;
        }
        case PixelFormat::NV12: {
            if (!plane_u) return false;
            return libyuv::NV12ToI420(plane_y, stride_y, plane_u, stride_u,
                                      dst_y, dst_stride_y, dst_u, dst_stride_u,
                                      dst_v, dst_stride_v, width, height) == 0;
        }
        case PixelFormat::BGRA: {
            return libyuv::ARGBToI420(plane_y, stride_y,
                                      dst_y, dst_stride_y, dst_u, dst_stride_u,
                                      dst_v, dst_stride_v, width, height) == 0;
        }
        case PixelFormat::RGBA: {
            return libyuv::ABGRToI420(plane_y, stride_y,
                                      dst_y, dst_stride_y, dst_u, dst_stride_u,
                                      dst_v, dst_stride_v, width, height) == 0;
        }
    }
    return false;
}

bool NativeVideoBuffer_InspectCvPixelBuffer(void* cv_pixel_buffer,
                                            int* out_width,
                                            int* out_height,
                                            int* out_pixel_format,
                                            void** out_retained_handle) {
#ifdef __APPLE__
    return MacInspectAndRetainCvPixelBuffer(
        cv_pixel_buffer, out_width, out_height, out_pixel_format, out_retained_handle);
#else
    (void)cv_pixel_buffer;
    (void)out_width;
    (void)out_height;
    (void)out_pixel_format;
    (void)out_retained_handle;
    return false;
#endif
}

void NativeVideoBuffer_ReleaseCvPixelBuffer(void* handle) {
#ifdef __APPLE__
    MacReleaseCvPixelBuffer(handle, nullptr);
#else
    (void)handle;
#endif
}

bool NativeVideoBuffer_InspectD3D11Texture(void* d3d11_texture2d,
                                           void* d3d11_device,
                                           int* out_width,
                                           int* out_height,
                                           int* out_pixel_format,
                                           void** out_retained_tex,
                                           void** out_retained_dev) {
#ifdef _WIN32
    return WinInspectAndRetainD3D11Texture(
        d3d11_texture2d,
        d3d11_device,
        out_width,
        out_height,
        out_pixel_format,
        out_retained_tex,
        out_retained_dev);
#else
    (void)d3d11_texture2d;
    (void)d3d11_device;
    (void)out_width;
    (void)out_height;
    (void)out_pixel_format;
    (void)out_retained_tex;
    (void)out_retained_dev;
    return false;
#endif
}

void NativeVideoBuffer_ReleaseD3D11Texture(void* retained_tex, void* retained_dev) {
#ifdef _WIN32
    WinReleaseD3D11Texture(retained_tex, retained_dev);
#else
    (void)retained_tex;
    (void)retained_dev;
#endif
}

}  // namespace rocc::webrtc::internal
