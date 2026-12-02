#pragma once

/**
 * @file ice_candidate.h
 * @brief Pure ICE candidate value type exchanged across PeerConnection signaling methods.
 */

#include <string>

namespace rocc::webrtc {

struct IceCandidate {
    std::string sdp_mid;
    int sdp_mline_index{0};
    std::string candidate;
};

}  // namespace rocc::webrtc
