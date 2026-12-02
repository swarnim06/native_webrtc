#pragma once

#include "api/jsep.h"
#include "api/peer_connection_interface.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "rocc/webrtc/signaling/ice_candidate.h"
#include "rocc/webrtc/signaling/session_description.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_types.h"

#include <memory>

namespace rocc::webrtc::internal {

[[nodiscard]] Error ValidatePeerConnectionConfig(const PeerConnectionConfig& config);

[[nodiscard]] ::webrtc::PeerConnectionInterface::RTCConfiguration BuildNativeRtcConfig(
    const PeerConnectionConfig& config);

void ConvertRtcConfigToChromium(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg);
void ConvertRtcConfigToApple(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg);

[[nodiscard]] ::webrtc::SdpType ToNativeSdpType(SdpType type);
[[nodiscard]] SdpType FromNativeSdpType(::webrtc::SdpType type);

[[nodiscard]] Result<std::unique_ptr<::webrtc::SessionDescriptionInterface>>
CreateNativeSessionDescription(const SessionDescription& desc);

[[nodiscard]] Result<std::unique_ptr<::webrtc::IceCandidate>> CreateNativeIceCandidate(
    const IceCandidate& candidate);

[[nodiscard]] Result<IceCandidate> FromNativeIceCandidate(const ::webrtc::IceCandidate* candidate);

}  // namespace rocc::webrtc::internal
