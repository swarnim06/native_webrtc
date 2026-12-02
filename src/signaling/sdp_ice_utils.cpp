#include "signaling/sdp_ice_utils.h"
#include "platform/common/abi_compat.h"

namespace rocc::webrtc::internal {

Error ValidatePeerConnectionConfig(const PeerConnectionConfig& config) {
    if (config.network.ice_candidate_pool_size < 0 ||
        config.network.ice_candidate_pool_size > 255) {
        return Error::Make(ErrorCode::InvalidArgument,
                           "ice_candidate_pool_size must be in range [0, 255]");
    }
    for (size_t i = 0; i < config.ice_servers.size(); ++i) {
        if (config.ice_servers[i].urls.empty()) {
            return Error::Make(ErrorCode::InvalidArgument,
                               "ice_servers[" + std::to_string(i) + "] has empty urls");
        }
        for (const auto& url : config.ice_servers[i].urls) {
            if (url.empty()) {
                return Error::Make(ErrorCode::InvalidArgument,
                                   "ice_servers[" + std::to_string(i) + "] contains empty URL");
            }
        }
    }
    return Error::Ok();
}

::webrtc::PeerConnectionInterface::RTCConfiguration BuildNativeRtcConfig(
    const PeerConnectionConfig& config) {
    ::webrtc::PeerConnectionInterface::RTCConfiguration rtc_cfg;
    rtc_cfg.sdp_semantics = ::webrtc::SdpSemantics::kUnifiedPlan;
    rtc_cfg.ice_candidate_pool_size = config.network.ice_candidate_pool_size;

    switch (config.network.ice_transport_policy) {
        case IceTransportPolicy::Relay:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kRelay;
            break;
        case IceTransportPolicy::NoHost:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kNoHost;
            break;
        case IceTransportPolicy::All:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kAll;
            break;
    }

    switch (config.network.bundle_policy) {
        case BundlePolicy::Balanced:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyBalanced;
            break;
        case BundlePolicy::MaxBundle:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
            break;
        case BundlePolicy::MaxCompat:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyMaxCompat;
            break;
    }

    switch (config.network.rtcp_mux_policy) {
        case RtcpMuxPolicy::Negotiate:
            rtc_cfg.rtcp_mux_policy = ::webrtc::PeerConnectionInterface::kRtcpMuxPolicyNegotiate;
            break;
        case RtcpMuxPolicy::Require:
            rtc_cfg.rtcp_mux_policy = ::webrtc::PeerConnectionInterface::kRtcpMuxPolicyRequire;
            break;
    }

    rtc_cfg.servers.resize(config.ice_servers.size());
    for (size_t i = 0; i < config.ice_servers.size(); ++i) {
        rtc_cfg.servers[i].urls = config.ice_servers[i].urls;
        rtc_cfg.servers[i].username = config.ice_servers[i].username;
        rtc_cfg.servers[i].password = config.ice_servers[i].credential;
    }
    return rtc_cfg;
}

void ConvertRtcConfigToChromium(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg) {
    for (auto& srv : cfg.servers) {
        ToChromiumVector(srv.urls);
    }
    ToChromiumVector(cfg.servers);
}

void ConvertRtcConfigToApple(::webrtc::PeerConnectionInterface::RTCConfiguration& cfg) {
    ToAppleVector(cfg.servers);
    for (auto& srv : cfg.servers) {
        ToAppleVector(srv.urls);
    }
}

::webrtc::SdpType ToNativeSdpType(SdpType type) {
    switch (type) {
        case SdpType::Offer: return ::webrtc::SdpType::kOffer;
        case SdpType::PrAnswer: return ::webrtc::SdpType::kPrAnswer;
        case SdpType::Answer: return ::webrtc::SdpType::kAnswer;
        case SdpType::Rollback: return ::webrtc::SdpType::kRollback;
    }
    return ::webrtc::SdpType::kOffer;
}

SdpType FromNativeSdpType(::webrtc::SdpType type) {
    switch (type) {
        case ::webrtc::SdpType::kOffer: return SdpType::Offer;
        case ::webrtc::SdpType::kPrAnswer: return SdpType::PrAnswer;
        case ::webrtc::SdpType::kAnswer: return SdpType::Answer;
        case ::webrtc::SdpType::kRollback: return SdpType::Rollback;
    }
    return SdpType::Offer;
}

Result<std::unique_ptr<::webrtc::SessionDescriptionInterface>> CreateNativeSessionDescription(
    const SessionDescription& desc) {
    if (desc.type != SdpType::Rollback && desc.sdp.empty()) {
        return Result<std::unique_ptr<::webrtc::SessionDescriptionInterface>>::Err(
            ErrorCode::InvalidArgument, "SessionDescription.sdp must not be empty");
    }

    ::webrtc::SdpParseError err;
    auto native_desc =
        ::webrtc::CreateSessionDescription(ToNativeSdpType(desc.type), desc.sdp, &err);
    if (!native_desc) {
        return Result<std::unique_ptr<::webrtc::SessionDescriptionInterface>>::Err(
            ErrorCode::SdpParseFailed,
            "Failed to parse SDP (" + err.line + "): " + err.description);
    }
    return Result<std::unique_ptr<::webrtc::SessionDescriptionInterface>>::Ok(
        std::move(native_desc));
}

Result<std::unique_ptr<::webrtc::IceCandidate>> CreateNativeIceCandidate(
    const IceCandidate& candidate) {
    if (candidate.candidate.empty()) {
        return Result<std::unique_ptr<::webrtc::IceCandidate>>::Err(
            ErrorCode::InvalidArgument, "IceCandidate.candidate must not be empty");
    }
    if (candidate.sdp_mline_index < 0 && candidate.sdp_mid.empty()) {
        return Result<std::unique_ptr<::webrtc::IceCandidate>>::Err(
            ErrorCode::InvalidArgument,
            "IceCandidate requires either sdp_mid or non-negative sdp_mline_index");
    }

    ::webrtc::SdpParseError err;
    auto native_cand = ::webrtc::IceCandidate::Create(
        candidate.sdp_mid, candidate.sdp_mline_index, candidate.candidate, &err);
    if (!native_cand) {
        return Result<std::unique_ptr<::webrtc::IceCandidate>>::Err(
            ErrorCode::SdpParseFailed,
            "Failed to parse ICE candidate (" + err.line + "): " + err.description);
    }
    return Result<std::unique_ptr<::webrtc::IceCandidate>>::Ok(std::move(native_cand));
}

Result<IceCandidate> FromNativeIceCandidate(const ::webrtc::IceCandidate* candidate) {
    if (!candidate) {
        return Result<IceCandidate>::Err(ErrorCode::InvalidArgument,
                                         "Null native IceCandidate");
    }
    std::string cand_sdp = candidate->ToString();
    if (cand_sdp.empty()) {
        return Result<IceCandidate>::Err(ErrorCode::OperationFailed,
                                         "Failed to serialize native IceCandidate");
    }
    return Result<IceCandidate>::Ok(
        IceCandidate{candidate->sdp_mid(), candidate->sdp_mline_index(), std::move(cand_sdp)});
}

}  // namespace rocc::webrtc::internal
