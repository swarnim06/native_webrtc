#pragma once

/**
 * @file peer_connection_config.h
 * @brief Per-session configuration passed to WebRtcClient::CreatePeerConnection().
 */

#include "rocc/webrtc/network/ice_server.h"
#include "rocc/webrtc/network/network_config.h"
#include "rocc/webrtc/webrtc_export.h"

#include <vector>

namespace rocc::webrtc {

struct ROCC_WEBRTC_API PeerConnectionConfig {
    std::vector<IceServer> ice_servers;
    NetworkConfig network;
};

}  // namespace rocc::webrtc
