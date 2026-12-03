#pragma once

/**
 * @file media_track.h
 * @brief Base interface for local and remote audio/video tracks.
 */

#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <string>

namespace webrtc {
class MediaStreamTrackInterface;
}  // namespace webrtc

namespace rocc::webrtc {

enum class TrackState {
    Live,
    Ended
};

/**
 * @brief Polymorphic base class for AudioTrack and VideoTrack.
 */
class ROCC_WEBRTC_API MediaTrack {
public:
    virtual ~MediaTrack() = default;

    [[nodiscard]] virtual std::string Id() const = 0;
    [[nodiscard]] virtual MediaKind Kind() const noexcept = 0;
    [[nodiscard]] virtual bool IsEnabled() const noexcept = 0;
    virtual Error SetEnabled(bool enabled) = 0;
    [[nodiscard]] virtual TrackState GetState() const noexcept = 0;

    [[nodiscard]] virtual ::webrtc::MediaStreamTrackInterface* NativeTrackHandle() const noexcept = 0;
};

}  // namespace rocc::webrtc
