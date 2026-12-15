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
        if (native_track_) {
            internal::NativeTrack_SetVideoSink(native_track_, nullptr, nullptr);
            internal::NativeTrack_Destroy(native_track_);
            native_track_ = nullptr;
        }
    }

    void AttachNativeSink() {
        if (native_track_) {
            internal::NativeTrack_SetVideoSink(native_track_, &OnNativeVideoFrame, this);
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

        VideoFrame frame;
        {
            std::lock_guard<std::mutex> lock(frame_mutex_);
            const auto fmt = static_cast<PixelFormat>(pixel_format);
            if (fmt == PixelFormat::NV12) {
                scratch_frame_.PrepareNV12(width, height, timestamp_us);
                if (!scratch_frame_.IsValid()) return;
                scratch_frame_.rotation = static_cast<VideoRotation>(rotation_deg);
                const int uv_width_bytes = ((width + 1) / 2) * 2;
                const int uv_height = (height + 1) / 2;
                uint8_t* dst_y = scratch_frame_.MutablePlaneY();
                uint8_t* dst_uv = scratch_frame_.MutablePlaneU();
                for (int row = 0; row < height; ++row) {
                    std::memcpy(dst_y + row * scratch_frame_.stride_y,
                                y + row * sy,
                                static_cast<size_t>(width));
                }
                for (int row = 0; row < uv_height; ++row) {
                    std::memcpy(dst_uv + row * scratch_frame_.stride_u,
                                u + row * su,
                                static_cast<size_t>(uv_width_bytes));
                }
            } else {
                if (!v || sv <= 0) return;
                scratch_frame_.PrepareI420(width, height, timestamp_us);
                if (!scratch_frame_.IsValid()) return;
                scratch_frame_.rotation = static_cast<VideoRotation>(rotation_deg);
                const int uv_width = (width + 1) / 2;
                const int uv_height = (height + 1) / 2;
                uint8_t* dst_y = scratch_frame_.MutablePlaneY();
                uint8_t* dst_u = scratch_frame_.MutablePlaneU();
                uint8_t* dst_v = scratch_frame_.MutablePlaneV();
                for (int row = 0; row < height; ++row) {
                    std::memcpy(dst_y + row * scratch_frame_.stride_y,
                                y + row * sy,
                                static_cast<size_t>(width));
                }
                for (int row = 0; row < uv_height; ++row) {
                    std::memcpy(dst_u + row * scratch_frame_.stride_u,
                                u + row * su,
                                static_cast<size_t>(uv_width));
                    std::memcpy(dst_v + row * scratch_frame_.stride_v,
                                v + row * sv,
                                static_cast<size_t>(uv_width));
                }
            }
            frame = scratch_frame_;
        }

        sinks_.Dispatch([&frame](VideoSink& sink) { sink.OnFrame(frame); });
    }

    internal::RoccNativeTrack* native_track_{nullptr};
    std::mutex frame_mutex_;
    VideoFrame scratch_frame_;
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

VideoTrack::VideoTrack(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
    if (impl_) {
        impl_->AttachNativeSink();
    }
}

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
    if (impl_) impl_->sinks_.Add(std::move(sink));
}

void VideoTrack::RemoveSink(const std::shared_ptr<VideoSink>& sink) {
    if (impl_) impl_->sinks_.Remove(sink);
}

void VideoTrack::ClearSinks() {
    if (impl_) impl_->sinks_.Clear();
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
