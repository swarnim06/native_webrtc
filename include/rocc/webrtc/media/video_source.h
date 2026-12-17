#pragma once

/**
 * @file video_source.h
 * @brief Externally-fed video source adapting/delivering VideoFrames into VideoTracks.
 */

#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"

#include <cstdint>
#include <memory>

namespace webrtc {
class VideoTrackSourceInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeVideoSource;
}  // namespace internal

struct VideoSourceConfig {
    bool is_screencast{false};
    bool needs_denoising{false};
};

/**
 * @brief Thread-safe external video source wrapping libwebrtc AdaptedVideoTrackSource.
 *
 * Applications supply capture frames from any external capture backend via PushFrame().
 */
class ROCC_WEBRTC_API VideoSource {
public:
    class Impl;

    explicit VideoSource(std::unique_ptr<Impl> impl);
    ~VideoSource();

    VideoSource(const VideoSource&) = delete;
    VideoSource& operator=(const VideoSource&) = delete;
    VideoSource(VideoSource&&) = delete;
    VideoSource& operator=(VideoSource&&) = delete;

    [[nodiscard]] Error PushFrame(const VideoFrame& frame);
    [[nodiscard]] Error PushFrame(const VideoFrameView& view);
    [[nodiscard]] Error PushFrame(const std::shared_ptr<const VideoFrameBuffer>& buffer,
                                  int64_t timestamp_us = 0,
                                  VideoRotation rotation = VideoRotation::Rotation0);

    [[nodiscard]] VideoSourceConfig Config() const noexcept;
    [[nodiscard]] uint64_t DeliveredFrames() const noexcept;
    [[nodiscard]] uint64_t DroppedFrames() const noexcept;
    [[nodiscard]] ::webrtc::VideoTrackSourceInterface* NativeVideoSourceHandle() const noexcept;
    [[nodiscard]] internal::RoccNativeVideoSource* NativeBridgeHandle() const noexcept;

private:
    static void* RetainBufferToken(void* token);
    static void ReleaseBufferToken(void* handle);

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
