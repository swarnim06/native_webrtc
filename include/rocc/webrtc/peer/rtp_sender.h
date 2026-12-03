#pragma once

/**
 * @file rtp_sender.h
 * @brief Controls an outgoing RTP media stream and its encoding parameters.
 */

#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace webrtc {
class RtpSenderInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeSender;
}  // namespace internal

enum class DegradationPreference {
    Disabled,
    MaintainFramerate,
    MaintainResolution,
    Balanced
};

struct RtpEncodingConfig {
    int max_bitrate_bps{0};
    int min_bitrate_bps{0};
    double max_framerate{0.0};
    bool active{true};
};

/**
 * @brief RAII PImpl wrapper over webrtc::RtpSenderInterface.
 */
class ROCC_WEBRTC_API RtpSender {
public:
    class Impl;

    explicit RtpSender(std::unique_ptr<Impl> impl);
    ~RtpSender();

    RtpSender(const RtpSender&) = delete;
    RtpSender& operator=(const RtpSender&) = delete;
    RtpSender(RtpSender&&) = delete;
    RtpSender& operator=(RtpSender&&) = delete;

    [[nodiscard]] std::string Id() const;
    [[nodiscard]] MediaKind Kind() const noexcept;
    [[nodiscard]] uint32_t Ssrc() const noexcept;
    [[nodiscard]] std::shared_ptr<MediaTrack> Track() const;
    [[nodiscard]] Error SetTrack(const std::shared_ptr<MediaTrack>& track);
    [[nodiscard]] std::vector<std::string> StreamIds() const;

    [[nodiscard]] Error SetEncodingConfig(
        const RtpEncodingConfig& encoding,
        DegradationPreference degradation = DegradationPreference::MaintainResolution);

    [[nodiscard]] ::webrtc::RtpSenderInterface* NativeHandle() const noexcept;
    [[nodiscard]] internal::RoccNativeSender* NativeBridgeHandle() const noexcept;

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
