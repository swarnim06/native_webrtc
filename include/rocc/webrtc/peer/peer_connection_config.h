#pragma once

/**
 * @file peer_connection_config.h
 * @brief Per-session configuration passed to WebRtcClient::CreatePeerConnection().
 */

#include "rocc/webrtc/network/ice_server.h"
#include "rocc/webrtc/network/network_config.h"

#include <vector>

namespace rocc::webrtc {

struct PeerConnectionConfig {
    std::vector<IceServer> ice_servers;
    NetworkConfig network;
};

}  // namespace rocc::webrtc
