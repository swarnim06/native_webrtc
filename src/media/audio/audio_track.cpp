#include "media/media_internal.h"
#include "rocc/webrtc/media/audio_track.h"

namespace rocc::webrtc {
namespace {

void OnNativeAudioData(void* ctx,
                       const int16_t* pcm16,
                       int sample_rate_hz,
                       size_t channels,
                       size_t frames_per_channel);

}  // namespace

class AudioTrack::Impl {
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
            internal::NativeTrack_SetAudioSink(native_track_, &OnNativeAudioData, this);
            native_sink_attached_ = true;
        }
    }

    void DetachNativeSink() {
        std::lock_guard<std::mutex> lock(attach_mutex_);
        if (native_track_ && native_sink_attached_) {
            internal::NativeTrack_SetAudioSink(native_track_, nullptr, nullptr);
            native_sink_attached_ = false;
        }
    }

    void HandleData(const int16_t* pcm16,
                    int sample_rate_hz,
                    size_t channels,
                    size_t frames_per_channel) {
        if (!pcm16 || sample_rate_hz <= 0 || channels == 0 || frames_per_channel == 0) return;
        sinks_.Dispatch([=](AudioSink& sink) {
            sink.OnAudioData(pcm16, sample_rate_hz, channels, frames_per_channel);
        });
    }

    internal::RoccNativeTrack* native_track_{nullptr};
    std::mutex attach_mutex_;
    bool native_sink_attached_{false};
    internal::WeakSinkList<AudioSink> sinks_;
};

namespace {

void OnNativeAudioData(void* ctx,
                       const int16_t* pcm16,
                       int sample_rate_hz,
                       size_t channels,
                       size_t frames_per_channel) {
    if (auto* impl = static_cast<AudioTrack::Impl*>(ctx)) {
        impl->HandleData(pcm16, sample_rate_hz, channels, frames_per_channel);
    }
}

}  // namespace

AudioTrack::AudioTrack(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

AudioTrack::~AudioTrack() = default;

std::string AudioTrack::Id() const {
    std::string id;
    if (impl_ && impl_->native_track_) {
        internal::NativeTrack_Id(impl_->native_track_, &internal::AssignNativeString, &id);
    }
    return id;
}

bool AudioTrack::IsEnabled() const noexcept {
    return (impl_ && impl_->native_track_)
               ? internal::NativeTrack_IsEnabled(impl_->native_track_)
               : false;
}

Error AudioTrack::SetEnabled(bool enabled) {
    if (!impl_ || !impl_->native_track_) {
        return Error::Make(ErrorCode::InvalidState, "AudioTrack is null");
    }
    char err_buf[512] = {0};
    const int code =
        internal::NativeTrack_SetEnabled(impl_->native_track_, enabled, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

TrackState AudioTrack::GetState() const noexcept {
    if (!impl_ || !impl_->native_track_) {
        return TrackState::Ended;
    }
    return static_cast<TrackState>(internal::NativeTrack_State(impl_->native_track_));
}

void AudioTrack::AddSink(std::shared_ptr<AudioSink> sink) {
    if (!impl_ || !sink) return;
    if (impl_->sinks_.Add(std::move(sink)) > 0) {
        impl_->AttachNativeSink();
    }
}

void AudioTrack::RemoveSink(const std::shared_ptr<AudioSink>& sink) {
    if (!impl_) return;
    if (impl_->sinks_.Remove(sink) == 0) {
        impl_->DetachNativeSink();
    }
}

void AudioTrack::ClearSinks() {
    if (!impl_) return;
    impl_->sinks_.Clear();
    impl_->DetachNativeSink();
}

::webrtc::MediaStreamTrackInterface* AudioTrack::NativeTrackHandle() const noexcept {
    return (impl_ && impl_->native_track_) ? internal::NativeTrack_Raw(impl_->native_track_)
                                            : nullptr;
}

::webrtc::AudioTrackInterface* AudioTrack::NativeAudioTrackHandle() const noexcept {
    return (impl_ && impl_->native_track_) ? internal::NativeTrack_RawAudio(impl_->native_track_)
                                            : nullptr;
}

internal::RoccNativeTrack* AudioTrack::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_track_ : nullptr;
}

namespace internal {

Result<std::shared_ptr<AudioTrack>> CreateAudioTrackInstance(
    RoccNativeFactory* factory,
    const std::string& track_id,
    const std::shared_ptr<AudioSource>& source) {
    if (!factory) {
        return Result<std::shared_ptr<AudioTrack>>::Err(
            ErrorCode::NotInitialized, "WebRtcClient is not initialized");
    }
    if (track_id.empty()) {
        return Result<std::shared_ptr<AudioTrack>>::Err(
            ErrorCode::InvalidArgument, "Track ID cannot be empty");
    }
    char err_buf[512] = {0};
    auto* native_track = NativeTrack_CreateAudio(
        factory,
        track_id.c_str(),
        source ? source->NativeBridgeHandle() : nullptr,
        err_buf,
        sizeof(err_buf));
    if (!native_track) {
        return Result<std::shared_ptr<AudioTrack>>::Err(
            ErrorCode::OperationFailed,
            err_buf[0] != '\0' ? err_buf : "Failed to create AudioTrack");
    }
    return Result<std::shared_ptr<AudioTrack>>::Ok(WrapNativeAudioTrack(native_track));
}

std::shared_ptr<AudioTrack> WrapNativeAudioTrack(RoccNativeTrack* native_track) {
    if (!native_track) return nullptr;
    return std::make_shared<AudioTrack>(std::make_unique<AudioTrack::Impl>(native_track));
}

}  // namespace internal
}  // namespace rocc::webrtc
