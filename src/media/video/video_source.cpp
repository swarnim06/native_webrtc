#include "media/media_internal.h"
#include "rocc/webrtc/media/video_source.h"

namespace rocc::webrtc {

class VideoSource::Impl {
public:
    Impl(internal::RoccNativeVideoSource* native_source, VideoSourceConfig config)
        : native_source_(native_source), config_(config) {}

    ~Impl() {
        if (native_source_) {
            internal::NativeVideoSource_Destroy(native_source_);
            native_source_ = nullptr;
        }
    }

    internal::RoccNativeVideoSource* native_source_{nullptr};
    VideoSourceConfig config_;
};

VideoSource::VideoSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VideoSource::~VideoSource() = default;

Error VideoSource::PushFrame(const VideoFrame& frame) {
    if (!impl_ || !impl_->native_source_) {
        return Error::Make(ErrorCode::InvalidState, "VideoSource is not initialized");
    }
    if (!frame.IsValid()) {
        return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrame dimensions or buffer");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeVideoSource_PushFrame(
        impl_->native_source_,
        frame.width,
        frame.height,
        static_cast<int>(frame.format),
        static_cast<int>(frame.rotation),
        frame.timestamp_us,
        frame.data.data(),
        frame.data.size(),
        frame.stride_y,
        frame.stride_u,
        frame.stride_v,
        err_buf,
        sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

VideoSourceConfig VideoSource::Config() const noexcept {
    return impl_ ? impl_->config_ : VideoSourceConfig{};
}

uint64_t VideoSource::DeliveredFrames() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeVideoSource_DeliveredFrames(impl_->native_source_)
               : 0;
}

uint64_t VideoSource::DroppedFrames() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeVideoSource_DroppedFrames(impl_->native_source_)
               : 0;
}

::webrtc::VideoTrackSourceInterface* VideoSource::NativeVideoSourceHandle() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeVideoSource_Raw(impl_->native_source_)
               : nullptr;
}

internal::RoccNativeVideoSource* VideoSource::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_source_ : nullptr;
}

namespace internal {

Result<std::shared_ptr<VideoSource>> CreateVideoSourceInstance(RoccNativeFactory* factory,
                                                              const VideoSourceConfig& config) {
    char err_buf[512] = {0};
    auto* native_src = NativeVideoSource_Create(
        factory, config.is_screencast, config.needs_denoising, err_buf, sizeof(err_buf));
    if (!native_src) {
        return Result<std::shared_ptr<VideoSource>>::Err(
            ErrorCode::OperationFailed,
            err_buf[0] != '\0' ? err_buf : "Failed to create VideoSource");
    }
    auto impl = std::make_unique<VideoSource::Impl>(native_src, config);
    return Result<std::shared_ptr<VideoSource>>::Ok(
        std::make_shared<VideoSource>(std::move(impl)));
}

}  // namespace internal
}  // namespace rocc::webrtc
