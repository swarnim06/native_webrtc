#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace rocc {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxWsTextFrameBytes = 32000;
inline constexpr int kAuthTimeoutMs = 5000;
inline constexpr int kHeartbeatIntervalMs = 10000;
inline constexpr int kHeartbeatAckTimeoutMs = 1500;

enum class RoccCloseCode : int {
    InvalidToken = 4000,
    AuthTimeout = 4001,
    MaxParticipants = 4002,
    DuplicateParticipant = 4003,
    ParticipantLeft = 4004,
    SessionLengthExceeded = 4005
};

enum class RoccMessageType {
    Auth,
    Sdp,
    Ice,
    Heartbeat,
    Disconnect,
    Unknown
};

struct RoccJwtClaims {
    std::string room_id;           // JWT "sub"
    std::string user_id;           // JWT "aud" (string or first element of array)
    std::string org_id;            // JWT "orgId"
    std::string signaling_url;     // JWT "signalingUrl"
    std::string room_unique_name;  // JWT "roomUniqueName"
    std::string user_unique_name;  // JWT "userUniqueName"
    std::int64_t exp{0};           // JWT "exp" (epoch seconds)
};

struct ParsedSignalingUrl {
    bool use_tls{true};
    std::string host;
    std::string port;
    std::string path;
};

struct ParticipantInfo {
    std::string id;
    std::string unique_name;
};

struct IceServerConfig {
    std::vector<std::string> urls;
    std::string username;
    std::string credential;
};

struct TrackMetadata {
    std::string kind;        // "video", "audio", "data"
    std::string track_id;    // UUID or stable track identifier
    std::string name;        // Human-readable name (e.g. "Display 1")
    std::string mid;         // Transceiver MID
    std::map<std::string, std::string> attributes;
};

struct AuthResponsePayload {
    std::string session_id;
    std::string user_id;
    std::vector<IceServerConfig> ice_servers;
    std::vector<ParticipantInfo> participants;
};

enum class RoccSessionRole {
    Unified = 0, // Legacy / browser single-PC mode (no explicit role header)
    Console = 1, // Dedicated ROCC console screen stream + KM/heartbeat DataChannels
    Call = 2,    // Dedicated ROCC bidirectional A/V call PeerConnection
};

struct SdpMessagePayload {
    std::string type;         // "offer" or "answer"
    std::string sdp;
    std::string receiver_id;
    ParticipantInfo sender;
    std::vector<TrackMetadata> tracks;
    RoccSessionRole session_role{RoccSessionRole::Unified};
};

struct IceCandidateInfo {
    std::string candidate;
    std::string sdp_mid;
    int sdp_mline_index{0};
    std::string username_fragment;
};

struct IceMessagePayload {
    std::string receiver_id;
    ParticipantInfo sender;
    IceCandidateInfo ice_candidate;
    RoccSessionRole session_role{RoccSessionRole::Unified};
};

struct DisconnectPayload {
    std::string participant_id;
};

struct VideoStreamConfig {
    std::string codec{"H264"};     // Preferred codec: "H264", "H265", "AV1", "VP9", "VP8"
    int width{1920};
    int height{1080};
    int fps{30};
    int max_bitrate_bps{10000000}; // ROCC default: 10M<=1080p, 15M<=1440p, 20M>1440p
    int min_bitrate_bps{500000};
    std::string track_name{"Display 1"};
    bool is_screencast{true};
    int stats_interval_sec{5};
};

} // namespace rocc

