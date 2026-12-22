#pragma once

/**
 * @file network_config.h
 * @brief ICE/network transport policy configuration for PeerConnection.
 */

#include "rocc/webrtc/webrtc_types.h"

namespace rocc::webrtc {

enum class ContinualGatheringPolicy {
    GatherOnce = 0,
    GatherContinually = 1
};

struct NetworkConfig {
    IceTransportPolicy ice_transport_policy{IceTransportPolicy::All};
    BundlePolicy bundle_policy{BundlePolicy::MaxBundle};
    RtcpMuxPolicy rtcp_mux_policy{RtcpMuxPolicy::Require};
    int ice_candidate_pool_size{0};
    ContinualGatheringPolicy continual_gathering_policy{ContinualGatheringPolicy::GatherOnce};
    // -1 keeps libwebrtc's default timing; otherwise valid ranges are enforced in ValidateNativePcConfig.
    int ice_connection_receiving_timeout_ms{-1};
    int ice_backup_candidate_pair_ping_interval_ms{-1};
    int ice_check_min_interval_ms{-1};
    bool disable_ipv6_on_wifi{false};
};

}  // namespace rocc::webrtc
