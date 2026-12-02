#pragma once

/**
 * @file network_config.h
 * @brief ICE/network transport policy configuration for PeerConnection.
 */

#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

namespace rocc::webrtc {

struct ROCC_WEBRTC_API NetworkConfig {
    IceTransportPolicy ice_transport_policy{IceTransportPolicy::All};
    BundlePolicy bundle_policy{BundlePolicy::MaxBundle};
    RtcpMuxPolicy rtcp_mux_policy{RtcpMuxPolicy::Require};
    int ice_candidate_pool_size{0};
};

}  // namespace rocc::webrtc
