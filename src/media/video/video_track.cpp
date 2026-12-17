#include "media/media_internal.h"
#include "rocc/webrtc/media/video_track.h"

#include <cstring>

namespace rocc::webrtc {
namespace {

void OnNativeVideoFrame(void* ctx,
                        int pixel_format,
                        int width,
                        int height,
                        int rotation_deg,
                        int64_t timestamp_us,
                        const uint8_t* y,
                        int sy,
                        const uint8_t* u,
                        int su,
                        const uint8_t* v,
                        int sv);

}  // namespace

class VideoTrack::Impl {
public:
    explicit Impl(internal::RoccNativeTrack* native_track) : native_track_(native_track) {}

    ~Impl() {
        DetachNativeSink();
        if (native_track_) {
            internal::NativeTrack_Destroy(native_track_);
            native_track_ = nullptr;
        }
    }

    void AttachNativeSink() {
        std::lock_guard<std::mutex> lock(attach_mutex_);
        if (native_track_ && !native_sink_attached_) {
            internal::NativeTrack_SetVideoSink(native_track_, &OnNativeVideoFrame, this);
            native_sink_attached_ = true;
        }
    }

    void DetachNativeSink() {
        std::lock_guard<std::mutex> lock(attach_mutex_);
        if (native_track_ && native_sink_attached_) {
            internal::NativeTrack_SetVideoSink(native_track_, nullptr, nullptr);
            native_sink_attached_ = false;
        }
    }

    void HandleFrame(int pixel_format,
                     int width,
                     int height,
                     int rotation_deg,
                     int64_t timestamp_us,
                     const uint8_t* y,
                     int sy,
                     const uint8_t* u,
                     int su,
                     const uint8_t* v,
                     int sv) {
        if (width <= 0 || height <= 0 || !y || !u || sy <= 0 || su <= 0) return;
        if (sinks_.Empty()) return;

        VideoFrame frame;
        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            if (!recycled_buffers_.empty()) {
                frame.data = std::move(recycled_buffers_.back());
                recycled_buffers_.pop_back();
            }
        }

        const auto fmt = static_cast<PixelFormat>(pixel_format);
        if (fmt == PixelFormat::NV12) {
            frame.PrepareNV12(width, height, timestamp_us);
            if (!frame.IsValid()) return;
            frame.rotation = static_cast<VideoRotation>(rotation_deg);
            const int uv_width_bytes = ((width + 1) / 2) * 2;
            const int uv_height = (height + 1) / 2;
            uint8_t* dst_y = frame.MutablePlaneY();
            uint8_t* dst_uv = frame.MutablePlaneU();
            if (sy == width && frame.stride_y == width) {
                std::memcpy(dst_y, y, static_cast<size_t>(width) * static_cast<size_t>(height));
            } else {
                for (int row = 0; row < height; ++row) {
                    std::memcpy(dst_y + row * frame.stride_y,
                                y + row * sy,
                                static_cast<size_t>(width));
                }
            }
            if (su == uv_width_bytes && frame.stride_u == uv_width_bytes) {
                std::memcpy(dst_uv, u, static_cast<size_t>(uv_width_bytes) * static_cast<size_t>(uv_height));
            } else {
                for (int row = 0; row < uv_height; ++row) {
                    std::memcpy(dst_uv + row * frame.stride_u,
                                u + row * su,
                                static_cast<size_t>(uv_width_bytes));
                }
            }
        } else {
            if (!v || sv <= 0) return;
            frame.PrepareI420(width, height, timestamp_us);
            if (!frame.IsValid()) return;
            frame.rotation = static_cast<VideoRotation>(rotation_deg);
            const int uv_width = (width + 1) / 2;
            const int uv_height = (height + 1) / 2;
            uint8_t* dst_y = frame.MutablePlaneY();
            uint8_t* dst_u = frame.MutablePlaneU();
            uint8_t* dst_v = frame.MutablePlaneV();
            if (sy == width && frame.stride_y == width) {
                std::memcpy(dst_y, y, static_cast<size_t>(width) * static_cast<size_t>(height));
            } else {
                for (int row = 0; row < height; ++row) {
                    std::memcpy(dst_y + row * frame.stride_y,
                                y + row * sy,
                                static_cast<size_t>(width));
                }
            }
            if (su == uv_width && frame.stride_u == uv_width &&
                sv == uv_width && frame.stride_v == uv_width) {
                const size_t uv_bytes = static_cast<size_t>(uv_width) * static_cast<size_t>(uv_height);
                std::memcpy(dst_u, u, uv_bytes);
                std::memcpy(dst_v, v, uv_bytes);
            } else {
                for (int row = 0; row < uv_height; ++row) {
                    std::memcpy(dst_u + row * frame.stride_u,
                                u + row * su,
                                static_cast<size_t>(uv_width));
                    std::memcpy(dst_v + row * frame.stride_v,
                                v + row * sv,
                                static_cast<size_t>(uv_width));
                }
            }
        }

        sinks_.Dispatch([&frame](VideoSink& sink) { sink.OnFrame(frame); });

        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            if (recycled_buffers_.size() < 2) {
                recycled_buffers_.push_back(std::move(frame.data));
            }
        }
    }

    internal::RoccNativeTrack* native_track_{nullptr};
    std::mutex attach_mutex_;
    bool native_sink_attached_{false};
    std::mutex frame_mutex_;
    std::vector<std::vector<uint8_t>> recycled_buffers_;
    internal::WeakSinkList<VideoSink> sinks_;
};

namespace {

void OnNativeVideoFrame(void* ctx,
                        int pixel_format,
                        int width,
                        int height,
                        int rotation_deg,
                        int64_t timestamp_us,
                        const uint8_t* y,
                        int sy,
                        const uint8_t* u,
                        int su,
                        const uint8_t* v,
                        int sv) {
    if (auto* impl = static_cast<VideoTrack::Impl*>(ctx)) {
        impl->HandleFrame(
            pixel_format, width, height, rotation_deg, timestamp_us, y, sy, u, su, v, sv);
    }
}

}  // namespace

VideoTrack::VideoTrack(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

VideoTrack::~VideoTrack() = default;

std::string VideoTrack::Id() const {
    std::string id;
    if (impl_ && impl_->native_track_) {
        internal::NativeTrack_Id(impl_->native_track_, &internal::AssignNativeString, &id);
    }
    return id;
}

bool VideoTrack::IsEnabled() const noexcept {
    return (impl_ && impl_->native_track_)
               ? internal::NativeTrack_IsEnabled(impl_->native_track_)
               : false;
}

Error VideoTrack::SetEnabled(bool enabled) {
    if (!impl_ || !impl_->native_track_) {
        return Error::Make(ErrorCode::InvalidState, "VideoTrack is null");
    }
    char err_buf[512] = {0};
    const int code =
        internal::NativeTrack_SetEnabled(impl_->native_track_, enabled, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

TrackState VideoTrack::GetState() const noexcept {
    if (!impl_ || !impl_->native_track_) {
        return TrackState::Ended;
    }
    return static_cast<TrackState>(internal::NativeTrack_State(impl_->native_track_));
}

Error VideoTrack::SetContentHint(VideoContentHint hint) {
    if (!impl_ || !impl_->native_track_) {
        return Error::Make(ErrorCode::InvalidState, "VideoTrack is null");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeTrack_SetContentHint(
        impl_->native_track_, static_cast<int>(hint), err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

VideoContentHint VideoTrack::GetContentHint() const noexcept {
    if (!impl_ || !impl_->native_track_) {
        return VideoContentHint::None;
    }
    return static_cast<VideoContentHint>(
        internal::NativeTrack_GetContentHint(impl_->native_track_));
}

void VideoTrack::AddSink(std::shared_ptr<VideoSink> sink) {
    if (!impl_ || !sink) return;
    if (impl_->sinks_.Add(std::move(sink)) > 0) {
        impl_->AttachNativeSink();
    }
}

void VideoTrack::RemoveSink(const std::shared_ptr<VideoSink>& sink) {
    if (!impl_) return;
    if (impl_->sinks_.Remove(sink) == 0) {
        impl_->DetachNativeSink();
    }
}

void VideoTrack::ClearSinks() {
    if (!impl_) return;
    impl_->sinks_.Clear();
    impl_->DetachNativeSink();
}

::webrtc::MediaStreamTrackInterface* VideoTrack::NativeTrackHandle() const noexcept {
    return (impl_ && impl_->native_track_) ? internal::NativeTrack_Raw(impl_->native_track_)
                                            : nullptr;
}

::webrtc::VideoTrackInterface* VideoTrack::NativeVideoTrackHandle() const noexcept {
    return (impl_ && impl_->native_track_) ? internal::NativeTrack_RawVideo(impl_->native_track_)
                                            : nullptr;
}

internal::RoccNativeTrack* VideoTrack::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_track_ : nullptr;
}

namespace internal {

Result<std::shared_ptr<VideoTrack>> CreateVideoTrackInstance(
    RoccNativeFactory* factory,
    const std::string& track_id,
    const std::shared_ptr<VideoSource>& source) {
    if (!factory) {
        return Result<std::shared_ptr<VideoTrack>>::Err(
            ErrorCode::NotInitialized, "WebRtcClient is not initialized");
    }
    if (track_id.empty()) {
        return Result<std::shared_ptr<VideoTrack>>::Err(
            ErrorCode::InvalidArgument, "Track ID cannot be empty");
    }
    if (!source || !source->NativeBridgeHandle()) {
        return Result<std::shared_ptr<VideoTrack>>::Err(
            ErrorCode::InvalidArgument, "VideoSource cannot be null");
    }
    char err_buf[512] = {0};
    auto* native_track = NativeTrack_CreateVideo(
        factory, track_id.c_str(), source->NativeBridgeHandle(), err_buf, sizeof(err_buf));
    if (!native_track) {
        return Result<std::shared_ptr<VideoTrack>>::Err(
            ErrorCode::OperationFailed,
            err_buf[0] != '\0' ? err_buf : "Failed to create VideoTrack");
    }
    return Result<std::shared_ptr<VideoTrack>>::Ok(WrapNativeVideoTrack(native_track));
}

std::shared_ptr<VideoTrack> WrapNativeVideoTrack(RoccNativeTrack* native_track) {
    if (!native_track) return nullptr;
    return std::make_shared<VideoTrack>(std::make_unique<VideoTrack::Impl>(native_track));
}

}  // namespace internal
}  // namespace rocc::webrtc
