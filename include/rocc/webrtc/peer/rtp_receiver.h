#pragma once

/**
 * @file rtp_receiver.h
 * @brief Represents an incoming RTP media receiver and its associated remote MediaTrack.
 */

#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <memory>
#include <string>
#include <vector>

namespace webrtc {
class RtpReceiverInterface;
}  // namespace webrtc

namespace rocc::webrtc {

namespace internal {
struct RoccNativeReceiver;
}  // namespace internal

/**
 * @brief RAII PImpl wrapper over webrtc::RtpReceiverInterface.
 */
class ROCC_WEBRTC_API RtpReceiver {
public:
    class Impl;

    explicit RtpReceiver(std::unique_ptr<Impl> impl);
    ~RtpReceiver();

    RtpReceiver(const RtpReceiver&) = delete;
    RtpReceiver& operator=(const RtpReceiver&) = delete;
    RtpReceiver(RtpReceiver&&) = delete;
    RtpReceiver& operator=(RtpReceiver&&) = delete;

    [[nodiscard]] std::string Id() const;
    [[nodiscard]] MediaKind Kind() const noexcept;
    [[nodiscard]] std::shared_ptr<MediaTrack> Track() const;
    [[nodiscard]] std::vector<std::string> StreamIds() const;

    [[nodiscard]] ::webrtc::RtpReceiverInterface* NativeHandle() const noexcept;
    [[nodiscard]] internal::RoccNativeReceiver* NativeBridgeHandle() const noexcept;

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
