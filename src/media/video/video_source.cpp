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

void* VideoSource::RetainBufferToken(void* token) {
    if (!token) return nullptr;
    const auto* sp = static_cast<const std::shared_ptr<const VideoFrameBuffer>*>(token);
    return (*sp) ? (*sp)->PinForBridge(*sp) : nullptr;
}

void VideoSource::ReleaseBufferToken(void* handle) {
    VideoFrameBuffer::UnpinFromBridge(handle);
}

Error VideoSource::PushFrame(const VideoFrame& frame) {
    return PushFrame(VideoFrameView::FromFrame(frame));
}

Error VideoSource::PushFrame(const VideoFrameView& view) {
    if (!impl_ || !impl_->native_source_) {
        return Error::Make(ErrorCode::InvalidState, "VideoSource is not initialized");
    }
    if (!view.IsValid()) {
        return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrame dimensions or buffer");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeVideoSource_PushView(
        impl_->native_source_,
        view.width,
        view.height,
        static_cast<int>(view.format),
        static_cast<int>(view.rotation),
        view.timestamp_us,
        view.plane_y,
        view.plane_u,
        view.plane_v,
        view.stride_y,
        view.stride_u,
        view.stride_v,
        view.data_size,
        nullptr,
        nullptr,
        nullptr,
        err_buf,
        sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

Error VideoSource::PushFrame(const std::shared_ptr<const VideoFrameBuffer>& buffer,
                             int64_t timestamp_us,
                             VideoRotation rotation) {
    if (!impl_ || !impl_->native_source_) {
        return Error::Make(ErrorCode::InvalidState, "VideoSource is not initialized");
    }
    if (!buffer || !buffer->IsValid()) {
        return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrameBuffer");
    }
    char err_buf[512] = {0};
    if (buffer->native_type() != NativeBufferType::None && buffer->native_handle() != nullptr) {
        const int code = internal::NativeVideoSource_PushNative(
            impl_->native_source_,
            buffer->width(),
            buffer->height(),
            static_cast<int>(buffer->format()),
            static_cast<int>(rotation),
            timestamp_us,
            static_cast<int>(buffer->native_type()),
            buffer->native_handle(),
            buffer->native_aux_handle(),
            const_cast<void*>(static_cast<const void*>(&buffer)),
            &VideoSource::RetainBufferToken,
            &VideoSource::ReleaseBufferToken,
            err_buf,
            sizeof(err_buf));
        return internal::CodeToError(code, err_buf);
    }
    const VideoFrameView view = buffer->View(timestamp_us, rotation);
    if (!view.IsValid()) {
        return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrameBuffer view");
    }
    const int code = internal::NativeVideoSource_PushView(
        impl_->native_source_,
        view.width,
        view.height,
        static_cast<int>(view.format),
        static_cast<int>(view.rotation),
        view.timestamp_us,
        view.plane_y,
        view.plane_u,
        view.plane_v,
        view.stride_y,
        view.stride_u,
        view.stride_v,
        view.data_size,
        const_cast<void*>(static_cast<const void*>(&buffer)),
        &VideoSource::RetainBufferToken,
        &VideoSource::ReleaseBufferToken,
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

namespace internal {

RoccNativeVideoSource* NativeHandleAccess::Source(const VideoSource& source) noexcept {
    return source.impl_ ? source.impl_->native_source_ : nullptr;
}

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
