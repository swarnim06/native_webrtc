#pragma once

/**
 * @file native_peer_connection.h
 * @brief Explicit advanced opt-in access to underlying libwebrtc PeerConnection / Factory handles.
 */

#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/webrtc_client.h"

namespace rocc::webrtc::advanced {

[[nodiscard]] inline ::webrtc::PeerConnectionInterface* GetNativePeerConnection(
    const PeerConnection& peer) noexcept {
    return peer.NativeHandle();
}

[[nodiscard]] inline ::webrtc::PeerConnectionFactoryInterface*
GetNativePeerConnectionFactory(const WebRtcClient& client) noexcept {
    return client.NativeFactoryHandle();
}

}  // namespace rocc::webrtc::advanced
