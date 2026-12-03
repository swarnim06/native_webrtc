#pragma once

/**
 * @file video_track.h
 * @brief Video MediaTrack and VideoSink interface for outgoing/incoming video frames.
 */

#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/webrtc_export.h"

#include <memory>
#include <string>

namespace webrtc {
class VideoTrackInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeTrack;
}  // namespace internal

enum class VideoContentHint {
    None,
    Fluid,
    Detailed,
    Text
};

/**
 * @brief Consumer-implemented sink receiving decoded remote (or local) VideoFrames.
 *
 * Held internally via std::weak_ptr by VideoTrack; dropping the shared_ptr
 * prevents future OnFrame callbacks cleanly.
 */
class ROCC_WEBRTC_API VideoSink {
public:
    virtual ~VideoSink() = default;
    virtual void OnFrame(const VideoFrame& frame) = 0;
};

class ROCC_WEBRTC_API VideoTrack final : public MediaTrack {
public:
    class Impl;

    explicit VideoTrack(std::unique_ptr<Impl> impl);
    ~VideoTrack() override;

    VideoTrack(const VideoTrack&) = delete;
    VideoTrack& operator=(const VideoTrack&) = delete;
    VideoTrack(VideoTrack&&) = delete;
    VideoTrack& operator=(VideoTrack&&) = delete;

    [[nodiscard]] std::string Id() const override;
    [[nodiscard]] MediaKind Kind() const noexcept override { return MediaKind::Video; }
    [[nodiscard]] bool IsEnabled() const noexcept override;
    Error SetEnabled(bool enabled) override;
    [[nodiscard]] TrackState GetState() const noexcept override;

    Error SetContentHint(VideoContentHint hint);
    [[nodiscard]] VideoContentHint GetContentHint() const noexcept;

    void AddSink(std::shared_ptr<VideoSink> sink);
    void RemoveSink(const std::shared_ptr<VideoSink>& sink);
    void ClearSinks();

    [[nodiscard]] ::webrtc::MediaStreamTrackInterface* NativeTrackHandle() const noexcept override;
    [[nodiscard]] ::webrtc::VideoTrackInterface* NativeVideoTrackHandle() const noexcept;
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
