#pragma once

#include "adapters/libwebrtc/native_bridge.h"
#include "adapters/libwebrtc/native_internal_handles.h"

#include "api/jsep.h"
#include "api/peer_connection_interface.h"

#include <memory>
#include <string>

namespace rocc::webrtc::internal {

[[nodiscard]] NativeStatus ValidateNativePcConfig(const NativePcConfig& config);

[[nodiscard]] ::webrtc::PeerConnectionInterface::RTCConfiguration BuildNativeRtcConfig(
    const NativePcConfig& config);

void ConvertRtcConfigToChromium(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg);
void ConvertRtcConfigToApple(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg);

[[nodiscard]] bool TryToNativeSdpType(int type, ::webrtc::SdpType& out);
[[nodiscard]] int FromNativeSdpType(::webrtc::SdpType type);

[[nodiscard]] std::unique_ptr<::webrtc::SessionDescriptionInterface>
CreateNativeSessionDescription(int sdp_type, const char* sdp, NativeStatus* out_err);

[[nodiscard]] std::unique_ptr<::webrtc::IceCandidate> CreateNativeIceCandidate(
    const char* sdp_mid,
    int sdp_mline_index,
    const char* candidate,
    NativeStatus* out_err);

[[nodiscard]] bool FromNativeIceCandidate(const ::webrtc::IceCandidate* candidate,
                                          std::string& out_mid,
                                          int& out_mline,
                                          std::string& out_cand,
                                          NativeStatus* out_err);

}  // namespace rocc::webrtc::internal
