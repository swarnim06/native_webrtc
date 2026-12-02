#pragma once

/**
 * @file ice_server.h
 * @brief STUN/TURN ICE server configuration descriptor.
 */

#include "rocc/webrtc/webrtc_export.h"

#include <string>
#include <vector>

namespace rocc::webrtc {

struct ROCC_WEBRTC_API IceServer {
    std::vector<std::string> urls;
    std::string username;
    std::string credential;
};

}  // namespace rocc::webrtc
