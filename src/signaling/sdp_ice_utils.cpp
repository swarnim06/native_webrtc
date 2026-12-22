#include "signaling/sdp_ice_utils.h"
#include "adapters/libwebrtc/native_enums.h"
#include "platform/common/abi_compat.h"

namespace rocc::webrtc::internal {

NativeStatus ValidateNativePcConfig(const NativePcConfig& config) {
    if (config.ice_candidate_pool_size < 0 || config.ice_candidate_pool_size > 255) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "ice_candidate_pool_size must be in range [0, 255]");
    }
    if (config.continual_gathering_policy != 0 && config.continual_gathering_policy != 1) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "continual_gathering_policy must be GatherOnce (0) or GatherContinually (1)");
    }
    if (config.ice_connection_receiving_timeout_ms != -1 &&
        (config.ice_connection_receiving_timeout_ms < 1000 ||
         config.ice_connection_receiving_timeout_ms > 120000)) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "ice_connection_receiving_timeout_ms must be -1 or in range [1000, 120000]");
    }
    if (config.ice_backup_candidate_pair_ping_interval_ms != -1 &&
        (config.ice_backup_candidate_pair_ping_interval_ms < 1000 ||
         config.ice_backup_candidate_pair_ping_interval_ms > 120000)) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "ice_backup_candidate_pair_ping_interval_ms must be -1 or in range [1000, 120000]");
    }
    if (config.ice_check_min_interval_ms != -1 &&
        (config.ice_check_min_interval_ms < 50 ||
         config.ice_check_min_interval_ms > 60000)) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "ice_check_min_interval_ms must be -1 or in range [50, 60000]");
    }
    if (config.server_count > 32) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "ice_servers count exceeds maximum of 32");
    }
    if (config.server_count > 0 && !config.servers) {
        return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                  "servers must not be null when server_count > 0");
    }
    for (size_t i = 0; i < config.server_count; ++i) {
        const auto& srv = config.servers[i];
        if (srv.url_count == 0 || !srv.urls) {
            return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                      "ice_servers[" + std::to_string(i) + "] has empty urls");
        }
        for (size_t u = 0; u < srv.url_count; ++u) {
            if (!srv.urls[u] || srv.urls[u][0] == '\0') {
                return NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "ice_servers[" + std::to_string(i) + "] contains empty URL");
            }
        }
    }
    return NativeStatus::Ok();
}

::webrtc::PeerConnectionInterface::RTCConfiguration BuildNativeRtcConfig(
    const NativePcConfig& config) {
    ::webrtc::PeerConnectionInterface::RTCConfiguration rtc_cfg;
    rtc_cfg.sdp_semantics = ::webrtc::SdpSemantics::kUnifiedPlan;
    rtc_cfg.ice_candidate_pool_size = config.ice_candidate_pool_size;
    rtc_cfg.continual_gathering_policy =
        config.continual_gathering_policy == 1
            ? ::webrtc::PeerConnectionInterface::GATHER_CONTINUALLY
            : ::webrtc::PeerConnectionInterface::GATHER_ONCE;
    if (config.ice_connection_receiving_timeout_ms >= 0) {
        rtc_cfg.ice_connection_receiving_timeout = config.ice_connection_receiving_timeout_ms;
    }
    if (config.ice_backup_candidate_pair_ping_interval_ms >= 0) {
        rtc_cfg.ice_backup_candidate_pair_ping_interval =
            config.ice_backup_candidate_pair_ping_interval_ms;
    }
    if (config.ice_check_min_interval_ms >= 0) {
        rtc_cfg.ice_check_min_interval = config.ice_check_min_interval_ms;
    }
    rtc_cfg.disable_ipv6_on_wifi = config.disable_ipv6_on_wifi;

    switch (static_cast<NativeIceTransportPolicy>(config.ice_transport_policy)) {
        case NativeIceTransportPolicy::Relay:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kRelay;
            break;
        case NativeIceTransportPolicy::NoHost:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kNoHost;
            break;
        case NativeIceTransportPolicy::All:
            rtc_cfg.type = ::webrtc::PeerConnectionInterface::kAll;
            break;
    }

    switch (static_cast<NativeBundlePolicy>(config.bundle_policy)) {
        case NativeBundlePolicy::Balanced:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyBalanced;
            break;
        case NativeBundlePolicy::MaxBundle:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
            break;
        case NativeBundlePolicy::MaxCompat:
            rtc_cfg.bundle_policy = ::webrtc::PeerConnectionInterface::kBundlePolicyMaxCompat;
            break;
    }

    switch (static_cast<NativeRtcpMuxPolicy>(config.rtcp_mux_policy)) {
        case NativeRtcpMuxPolicy::Negotiate:
            rtc_cfg.rtcp_mux_policy = ::webrtc::PeerConnectionInterface::kRtcpMuxPolicyNegotiate;
            break;
        case NativeRtcpMuxPolicy::Require:
            rtc_cfg.rtcp_mux_policy = ::webrtc::PeerConnectionInterface::kRtcpMuxPolicyRequire;
            break;
    }

    rtc_cfg.servers.resize(config.server_count);
    for (size_t i = 0; i < config.server_count; ++i) {
        const auto& srv = config.servers[i];
        rtc_cfg.servers[i].urls.reserve(srv.url_count);
        for (size_t u = 0; u < srv.url_count; ++u) {
            rtc_cfg.servers[i].urls.emplace_back(srv.urls[u] ? srv.urls[u] : "");
        }
        rtc_cfg.servers[i].username = srv.username ? srv.username : "";
        rtc_cfg.servers[i].password = srv.credential ? srv.credential : "";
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

bool TryToNativeSdpType(int type, ::webrtc::SdpType& out) {
    switch (static_cast<NativeSdpType>(type)) {
        case NativeSdpType::Offer:
            out = ::webrtc::SdpType::kOffer;
            return true;
        case NativeSdpType::PrAnswer:
            out = ::webrtc::SdpType::kPrAnswer;
            return true;
        case NativeSdpType::Answer:
            out = ::webrtc::SdpType::kAnswer;
            return true;
        case NativeSdpType::Rollback:
            out = ::webrtc::SdpType::kRollback;
            return true;
    }
    return false;
}

int FromNativeSdpType(::webrtc::SdpType type) {
    switch (type) {
        case ::webrtc::SdpType::kOffer: return static_cast<int>(NativeSdpType::Offer);
        case ::webrtc::SdpType::kPrAnswer: return static_cast<int>(NativeSdpType::PrAnswer);
        case ::webrtc::SdpType::kAnswer: return static_cast<int>(NativeSdpType::Answer);
        case ::webrtc::SdpType::kRollback: return static_cast<int>(NativeSdpType::Rollback);
    }
    return static_cast<int>(NativeSdpType::Offer);
}

std::unique_ptr<::webrtc::SessionDescriptionInterface> CreateNativeSessionDescription(
    int sdp_type,
    const char* sdp,
    NativeStatus* out_err) {
    ::webrtc::SdpType native_type = ::webrtc::SdpType::kOffer;
    if (!TryToNativeSdpType(sdp_type, native_type)) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "Invalid SdpType value");
        }
        return nullptr;
    }
    const std::string sdp_str = sdp ? sdp : "";
    constexpr size_t kMaxSdpBytes = 1024 * 1024;
    if (sdp_str.size() > kMaxSdpBytes) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "SessionDescription.sdp exceeds 1 MiB limit");
        }
        return nullptr;
    }
    if (native_type != ::webrtc::SdpType::kRollback && sdp_str.empty()) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "SessionDescription.sdp must not be empty");
        }
        return nullptr;
    }

    ::webrtc::SdpParseError err;
    auto native_desc = ::webrtc::CreateSessionDescription(native_type, sdp_str, &err);
    if (!native_desc) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::SdpParseFailed),
                                          "Failed to parse SDP (" + err.line + "): " + err.description);
        }
        return nullptr;
    }
    if (out_err) *out_err = NativeStatus::Ok();
    return native_desc;
}

std::unique_ptr<::webrtc::IceCandidate> CreateNativeIceCandidate(
    const char* sdp_mid,
    int sdp_mline_index,
    const char* candidate,
    NativeStatus* out_err) {
    const std::string mid_str = sdp_mid ? sdp_mid : "";
    const std::string cand_str = candidate ? candidate : "";
    constexpr size_t kMaxCandidateBytes = 16384;
    if (cand_str.size() > kMaxCandidateBytes) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "IceCandidate.candidate exceeds 16 KiB limit");
        }
        return nullptr;
    }
    if (cand_str.empty()) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "IceCandidate.candidate must not be empty");
        }
        return nullptr;
    }
    if (sdp_mline_index < 0 && mid_str.empty()) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "IceCandidate requires either sdp_mid or non-negative sdp_mline_index");
        }
        return nullptr;
    }

    ::webrtc::SdpParseError err;
    auto native_cand = ::webrtc::IceCandidate::Create(mid_str, sdp_mline_index, cand_str, &err);
    if (!native_cand) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::SdpParseFailed),
                                          "Failed to parse ICE candidate (" + err.line + "): " + err.description);
        }
        return nullptr;
    }
    if (out_err) *out_err = NativeStatus::Ok();
    return native_cand;
}

bool FromNativeIceCandidate(const ::webrtc::IceCandidate* candidate,
                            std::string& out_mid,
                            int& out_mline,
                            std::string& out_cand,
                            NativeStatus* out_err) {
    if (!candidate) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::InvalidArgument),
                                          "Null native IceCandidate");
        }
        return false;
    }
    out_cand = candidate->ToString();
    if (out_cand.empty()) {
        if (out_err) {
            *out_err = NativeStatus::Make(static_cast<int>(NativeErrorCode::OperationFailed),
                                          "Failed to serialize native IceCandidate");
        }
        return false;
    }
    out_mid = candidate->sdp_mid();
    out_mline = candidate->sdp_mline_index();
    if (out_err) *out_err = NativeStatus::Ok();
    return true;
}

}  // namespace rocc::webrtc::internal
