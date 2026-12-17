#pragma once

/**
 * @file rtp_transceiver.h
 * @brief Paired RTP sender/receiver transceiver control (direction and codec preferences).
 */

#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rocc::webrtc {

namespace internal {
struct NativeHandleAccess;
}  // namespace internal

enum class TransceiverDirection {
    SendRecv,
    SendOnly,
    RecvOnly,
    Inactive,
    Stopped
};

struct RtpCodecCapabilityInfo {
    std::string name;
    std::string mime_type;
    int clock_rate{0};
    int channels{0};
    std::string sdp_fmtp_line;
};

struct RtpTransceiverInit {
    TransceiverDirection direction{TransceiverDirection::SendRecv};
    std::vector<std::string> stream_ids;
    std::vector<RtpEncodingConfig> send_encodings;
};

/**
 * @brief RAII PImpl wrapper over webrtc::RtpTransceiverInterface.
 */
class ROCC_WEBRTC_API RtpTransceiver {
public:
    class Impl;

    explicit RtpTransceiver(std::unique_ptr<Impl> impl);
    ~RtpTransceiver();

    RtpTransceiver(const RtpTransceiver&) = delete;
    RtpTransceiver& operator=(const RtpTransceiver&) = delete;
    RtpTransceiver(RtpTransceiver&&) = delete;
    RtpTransceiver& operator=(RtpTransceiver&&) = delete;

    [[nodiscard]] std::optional<std::string> Mid() const;
    [[nodiscard]] MediaKind Kind() const noexcept;
    [[nodiscard]] TransceiverDirection Direction() const noexcept;
    [[nodiscard]] Error SetDirection(TransceiverDirection direction);
    [[nodiscard]] std::optional<TransceiverDirection> CurrentDirection() const noexcept;
    [[nodiscard]] bool IsStopped() const noexcept;
    [[nodiscard]] Error Stop();

    [[nodiscard]] std::shared_ptr<RtpSender> Sender() const;
    [[nodiscard]] std::shared_ptr<RtpReceiver> Receiver() const;

    /**
     * @brief Prioritizes the specified codec names (case-insensitive, e.g. {"H264", "VP8"}).
     */
    [[nodiscard]] Error SetCodecPreferences(const std::vector<std::string>& preferred_codec_names);

private:
    friend struct internal::NativeHandleAccess;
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
