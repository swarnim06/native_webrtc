#pragma once

/**
 * @file native_peer_connection.h
 * @brief Explicit advanced opt-in access to underlying libwebrtc PeerConnection / Factory handles.
 */

#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/webrtc_client.h"
#include "rocc/webrtc/webrtc_export.h"

namespace webrtc {
class PeerConnectionFactoryInterface;
class PeerConnectionInterface;
}  // namespace webrtc

namespace rocc::webrtc::advanced {

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::PeerConnectionInterface* GetNativePeerConnection(
    const PeerConnection& peer) noexcept;

[[nodiscard]] ROCC_WEBRTC_API ::webrtc::PeerConnectionFactoryInterface*
GetNativePeerConnectionFactory(const WebRtcClient& client) noexcept;

}  // namespace rocc::webrtc::advanced
