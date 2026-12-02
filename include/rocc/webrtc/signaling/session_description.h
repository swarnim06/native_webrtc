#pragma once

/**
 * @file session_description.h
 * @brief Pure SDP value type exchanged across PeerConnection signaling methods.
 */

#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <string>

namespace rocc::webrtc {

struct ROCC_WEBRTC_API SessionDescription {
    SdpType type{SdpType::Offer};
    std::string sdp;
};

}  // namespace rocc::webrtc
