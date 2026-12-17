#include "media/media_internal.h"
#include "rocc/webrtc/media/audio_source.h"

namespace rocc::webrtc {

class AudioSource::Impl {
public:
    Impl(internal::RoccNativeAudioSource* native_source, AudioSourceConfig config)
        : native_source_(native_source), config_(config) {}

    ~Impl() {
        if (native_source_) {
            internal::NativeAudioSource_Destroy(native_source_);
            native_source_ = nullptr;
        }
    }

    internal::RoccNativeAudioSource* native_source_{nullptr};
    AudioSourceConfig config_;
};

AudioSource::AudioSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AudioSource::~AudioSource() = default;

Error AudioSource::PushPcm16(const int16_t* samples,
                             int sample_rate_hz,
                             size_t channels,
                             size_t frames_per_channel) {
    if (!impl_ || !impl_->native_source_) {
        return Error::Make(ErrorCode::InvalidState, "AudioSource is not initialized");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeAudioSource_PushPcm16(impl_->native_source_,
                                                           samples,
                                                           sample_rate_hz,
                                                           channels,
                                                           frames_per_channel,
                                                           err_buf,
                                                           sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

Error AudioSource::SetVolume(double volume) {
    if (!impl_ || !impl_->native_source_) {
        return Error::Make(ErrorCode::InvalidState, "AudioSource is not initialized");
    }
    char err_buf[512] = {0};
    const int code =
        internal::NativeAudioSource_SetVolume(impl_->native_source_, volume, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

double AudioSource::Volume() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeAudioSource_Volume(impl_->native_source_)
               : 1.0;
}

AudioSourceConfig AudioSource::Config() const noexcept {
    return impl_ ? impl_->config_ : AudioSourceConfig{};
}

uint64_t AudioSource::DeliveredSamples() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeAudioSource_DeliveredSamples(impl_->native_source_)
               : 0;
}

::webrtc::AudioSourceInterface* AudioSource::NativeAudioSourceHandle() const noexcept {
    return (impl_ && impl_->native_source_)
               ? internal::NativeAudioSource_Raw(impl_->native_source_)
               : nullptr;
}

internal::RoccNativeAudioSource* AudioSource::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_source_ : nullptr;
}

namespace internal {

Result<std::shared_ptr<AudioSource>> CreateAudioSourceInstance(RoccNativeFactory* factory,
                                                             const AudioSourceConfig& config) {
    char err_buf[512] = {0};
    auto* native_src = NativeAudioSource_Create(factory,
                                                config.echo_cancellation,
                                                config.auto_gain_control,
                                                config.noise_suppression,
                                                config.highpass_filter,
                                                static_cast<int>(config.input_mode),
                                                err_buf,
                                                sizeof(err_buf));
    if (!native_src) {
        return Result<std::shared_ptr<AudioSource>>::Err(
            ErrorCode::OperationFailed,
            err_buf[0] != '\0' ? err_buf : "Failed to create AudioSource");
    }
    auto impl = std::make_unique<AudioSource::Impl>(native_src, config);
    return Result<std::shared_ptr<AudioSource>>::Ok(
        std::make_shared<AudioSource>(std::move(impl)));
}

}  // namespace internal
}  // namespace rocc::webrtc
