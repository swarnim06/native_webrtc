#pragma once

/**
 * @file audio_track.h
 * @brief Audio MediaTrack and AudioSink interface for outgoing/incoming audio.
 */

#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/webrtc_export.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace webrtc {
class AudioTrackInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeTrack;
}  // namespace internal

/**
 * @brief Consumer-implemented sink receiving decoded/local PCM16 audio frames.
 */
class ROCC_WEBRTC_API AudioSink {
public:
    virtual ~AudioSink() = default;

    virtual void OnAudioData(const int16_t* pcm16,
                             int sample_rate_hz,
                             size_t channels,
                             size_t frames_per_channel) = 0;
};

class ROCC_WEBRTC_API AudioTrack final : public MediaTrack {
public:
    class Impl;

    explicit AudioTrack(std::unique_ptr<Impl> impl);
    ~AudioTrack() override;

    AudioTrack(const AudioTrack&) = delete;
    AudioTrack& operator=(const AudioTrack&) = delete;
    AudioTrack(AudioTrack&&) = delete;
    AudioTrack& operator=(AudioTrack&&) = delete;

    [[nodiscard]] std::string Id() const override;
    [[nodiscard]] MediaKind Kind() const noexcept override { return MediaKind::Audio; }
    [[nodiscard]] bool IsEnabled() const noexcept override;
    Error SetEnabled(bool enabled) override;
    [[nodiscard]] TrackState GetState() const noexcept override;

    void AddSink(std::shared_ptr<AudioSink> sink);
    void RemoveSink(const std::shared_ptr<AudioSink>& sink);
    void ClearSinks();

    [[nodiscard]] ::webrtc::MediaStreamTrackInterface* NativeTrackHandle() const noexcept override;
    [[nodiscard]] ::webrtc::AudioTrackInterface* NativeAudioTrackHandle() const noexcept;
    [[nodiscard]] internal::RoccNativeTrack* NativeBridgeHandle() const noexcept;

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
