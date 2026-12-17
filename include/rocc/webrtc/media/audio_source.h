#pragma once

/**
 * @file audio_source.h
 * @brief Externally-driven or factory-configured audio source feeding AudioTracks.
 */

#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace webrtc {
class AudioSourceInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeAudioSource;
}  // namespace internal

enum class AudioInputMode {
    Auto,
    ExternalPcm,
    PlatformDevice
};

struct AudioSourceConfig {
    bool echo_cancellation{true};
    bool auto_gain_control{true};
    bool noise_suppression{true};
    bool highpass_filter{true};
    AudioInputMode input_mode{AudioInputMode::Auto};
};

/**
 * @brief Thread-safe audio source backed by libwebrtc AudioSourceInterface.
 *
 * Applications may push externally captured PCM16 frames via PushPcm16(), or pass
 * AudioSource into WebRtcClient::CreateAudioTrack().
 */
class ROCC_WEBRTC_API AudioSource {
public:
    class Impl;

    explicit AudioSource(std::unique_ptr<Impl> impl);
    ~AudioSource();

    AudioSource(const AudioSource&) = delete;
    AudioSource& operator=(const AudioSource&) = delete;
    AudioSource(AudioSource&&) = delete;
    AudioSource& operator=(AudioSource&&) = delete;

    [[nodiscard]] Error PushPcm16(const int16_t* samples,
                                  int sample_rate_hz,
                                  size_t channels,
                                  size_t frames_per_channel);

    Error SetVolume(double volume);
    [[nodiscard]] double Volume() const noexcept;

    [[nodiscard]] AudioSourceConfig Config() const noexcept;
    [[nodiscard]] uint64_t DeliveredSamples() const noexcept;
    [[nodiscard]] ::webrtc::AudioSourceInterface* NativeAudioSourceHandle() const noexcept;
    [[nodiscard]] internal::RoccNativeAudioSource* NativeBridgeHandle() const noexcept;

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

}  // namespace rocc::webrtc
