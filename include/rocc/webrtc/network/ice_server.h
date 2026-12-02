#pragma once

/**
 * @file ice_server.h
 * @brief STUN/TURN ICE server configuration descriptor.
 */

#include <string>
#include <vector>

namespace rocc::webrtc {

struct IceServer {
    std::vector<std::string> urls;
    std::string username;
    std::string credential;
};

}  // namespace rocc::webrtc
