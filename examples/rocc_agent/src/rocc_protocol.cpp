#include "rocc_protocol.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>

namespace rocc {
namespace {

int DecodeBase64Char(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

std::string SafeGetString(const nlohmann::json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key)) {
        return "";
    }
    const auto& val = obj.at(key);
    if (val.is_string()) {
        return val.get<std::string>();
    }
    return "";
}

ParticipantInfo ParseParticipant(const nlohmann::json& obj) {
    ParticipantInfo p;
    p.id = SafeGetString(obj, "id");
    p.unique_name = SafeGetString(obj, "uniqueName");
    return p;
}

nlohmann::json SerializeParticipant(const ParticipantInfo& p) {
    return nlohmann::json{
        {"id", p.id},
        {"uniqueName", p.unique_name}
    };
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

RoccSessionRole InferRoleFromTracks(const std::vector<TrackMetadata>& tracks) {
    for (const auto& t : tracks) {
        auto it = t.attributes.find("sessionRole");
        if (it == t.attributes.end()) {
            it = t.attributes.find("roccRole");
        }
        if (it != t.attributes.end()) {
            const RoccSessionRole parsed = ParseSessionRole(it->second);
            if (parsed != RoccSessionRole::Unified) {
                return parsed;
            }
        }
    }
    return RoccSessionRole::Unified;
}

} // namespace

std::optional<std::string> DecodeBase64Url(const std::string& input) {
    if (input.empty()) {
        return std::nullopt;
    }

    std::string cleaned;
    cleaned.reserve(input.size());
    for (unsigned char c : input) {
        if (c == '=') {
            continue;
        }
        if (DecodeBase64Char(c) < 0) {
            return std::nullopt;
        }
        cleaned.push_back(static_cast<char>(c));
    }

    if (cleaned.size() % 4 == 1) {
        return std::nullopt;
    }

    std::string out;
    out.reserve((cleaned.size() * 3) / 4);

    std::uint32_t buf = 0;
    int bits = 0;
    for (unsigned char c : cleaned) {
        int val = DecodeBase64Char(c);
        buf = (buf << 6) | static_cast<std::uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

std::optional<RoccJwtClaims> ParseRoccJwtClaims(const std::string& jwt) {
    auto first_dot = jwt.find('.');
    if (first_dot == std::string::npos) {
        return std::nullopt;
    }
    auto second_dot = jwt.find('.', first_dot + 1);
    if (second_dot == std::string::npos) {
        return std::nullopt;
    }
    if (jwt.find('.', second_dot + 1) != std::string::npos) {
        return std::nullopt;
    }

    const std::string payload_b64 = jwt.substr(first_dot + 1, second_dot - first_dot - 1);
    auto decoded = DecodeBase64Url(payload_b64);
    if (!decoded) {
        return std::nullopt;
    }

    nlohmann::json j = nlohmann::json::parse(*decoded, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return std::nullopt;
    }

    RoccJwtClaims claims;
    claims.room_id = SafeGetString(j, "sub");
    if (j.contains("aud")) {
        const auto& aud = j.at("aud");
        if (aud.is_string()) {
            claims.user_id = aud.get<std::string>();
        } else if (aud.is_array() && !aud.empty() && aud.at(0).is_string()) {
            claims.user_id = aud.at(0).get<std::string>();
        }
    }
    claims.org_id = SafeGetString(j, "orgId");
    claims.signaling_url = SafeGetString(j, "signalingUrl");
    claims.room_unique_name = SafeGetString(j, "roomUniqueName");
    claims.user_unique_name = SafeGetString(j, "userUniqueName");
    if (j.contains("exp") && j.at("exp").is_number_integer()) {
        claims.exp = j.at("exp").get<std::int64_t>();
    }
    return claims;
}

std::optional<ParsedSignalingUrl> ParseSignalingUrl(const std::string& url) {
    ParsedSignalingUrl parsed;
    std::string rest;

    if (url.rfind("wss://", 0) == 0) {
        parsed.use_tls = true;
        rest = url.substr(6);
    } else if (url.rfind("ws://", 0) == 0) {
        parsed.use_tls = false;
        rest = url.substr(5);
    } else {
        return std::nullopt;
    }

    if (rest.empty()) {
        return std::nullopt;
    }
    for (unsigned char ch : url) {
        if (ch < 0x20 || ch == 0x7f || ch == ' ') {
            return std::nullopt;
        }
    }

    auto slash_pos = rest.find('/');
    std::string authority = (slash_pos == std::string::npos) ? rest : rest.substr(0, slash_pos);
    parsed.path = (slash_pos == std::string::npos) ? "/" : rest.substr(slash_pos);

    if (authority.empty()) {
        return std::nullopt;
    }

    // Strip query string only if someone placed it directly after authority? No, keep query in path.
    if (authority.front() == '[') {
        auto close_bracket = authority.find(']');
        if (close_bracket == std::string::npos) {
            return std::nullopt;
        }
        parsed.host = authority.substr(1, close_bracket - 1);
        if (close_bracket + 1 < authority.size() && authority[close_bracket + 1] == ':') {
            parsed.port = authority.substr(close_bracket + 2);
        }
    } else {
        auto colon_pos = authority.rfind(':');
        if (colon_pos != std::string::npos) {
            parsed.host = authority.substr(0, colon_pos);
            parsed.port = authority.substr(colon_pos + 1);
        } else {
            parsed.host = authority;
        }
    }

    if (parsed.host.empty()) {
        return std::nullopt;
    }
    if (parsed.port.empty()) {
        parsed.port = parsed.use_tls ? "443" : "80";
    } else {
        int port_num = 0;
        for (unsigned char ch : parsed.port) {
            if (!std::isdigit(ch)) {
                return std::nullopt;
            }
            port_num = port_num * 10 + (ch - '0');
            if (port_num > 65535) {
                return std::nullopt;
            }
        }
        if (port_num < 1 || port_num > 65535) {
            return std::nullopt;
        }
    }
    return parsed;
}

nlohmann::json SerializeTracks(const std::vector<TrackMetadata>& tracks) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& t : tracks) {
        nlohmann::json attrs = nlohmann::json::object();
        for (const auto& [k, v] : t.attributes) {
            attrs[k] = v;
        }
        nlohmann::json item = {
            {"kind", t.kind},
            {"trackId", t.track_id},
            {"name", t.name},
            {"attributes", attrs}
        };
        if (!t.mid.empty()) {
            item["mid"] = t.mid;
        }
        arr.push_back(std::move(item));
    }
    return arr;
}

std::vector<TrackMetadata> ParseTracks(const nlohmann::json& arr) {
    std::vector<TrackMetadata> result;
    if (!arr.is_array()) {
        return result;
    }
    for (const auto& item : arr) {
        if (!item.is_object()) {
            continue;
        }
        TrackMetadata t;
        t.kind = SafeGetString(item, "kind");
        t.track_id = SafeGetString(item, "trackId");
        t.name = SafeGetString(item, "name");
        t.mid = SafeGetString(item, "mid");
        if (item.contains("attributes") && item.at("attributes").is_object()) {
            for (auto it = item.at("attributes").begin(); it != item.at("attributes").end(); ++it) {
                if (it.value().is_string()) {
                    t.attributes[it.key()] = it.value().get<std::string>();
                }
            }
        }
        result.push_back(std::move(t));
    }
    return result;
}

std::string BuildAuthMessage(const std::string& room_id,
                             const std::string& token,
                             const std::string& session_id) {
    nlohmann::json payload = {
        {"roomId", room_id},
        {"token", token}
    };
    if (!session_id.empty()) {
        payload["sessionId"] = session_id;
    }
    nlohmann::json msg = {
        {"type", "AUTH"},
        {"version", kProtocolVersion},
        {"payload", std::move(payload)}
    };
    return msg.dump();
}

std::string BuildSdpMessage(const SdpMessagePayload& payload) {
    nlohmann::json p = {
        {"type", payload.type},
        {"sdp", payload.sdp},
        {"receiverId", payload.receiver_id},
        {"sender", SerializeParticipant(payload.sender)},
        {"tracks", SerializeTracks(payload.tracks)}
    };
    if (payload.session_role != RoccSessionRole::Unified) {
        p["sessionRole"] = SessionRoleToString(payload.session_role);
    }
    nlohmann::json msg = {
        {"type", "SDP"},
        {"version", kProtocolVersion},
        {"payload", std::move(p)}
    };
    return msg.dump();
}

std::string BuildIceMessage(const IceMessagePayload& payload) {
    nlohmann::json cand = {
        {"candidate", payload.ice_candidate.candidate},
        {"sdpMid", payload.ice_candidate.sdp_mid},
        {"sdpMLineIndex", payload.ice_candidate.sdp_mline_index}
    };
    if (!payload.ice_candidate.username_fragment.empty()) {
        cand["usernameFragment"] = payload.ice_candidate.username_fragment;
    }
    nlohmann::json p = {
        {"receiverId", payload.receiver_id},
        {"sender", SerializeParticipant(payload.sender)},
        {"iceCandidate", std::move(cand)}
    };
    if (payload.session_role != RoccSessionRole::Unified) {
        p["sessionRole"] = SessionRoleToString(payload.session_role);
    }
    nlohmann::json msg = {
        {"type", "ICE"},
        {"version", kProtocolVersion},
        {"payload", std::move(p)}
    };
    return msg.dump();
}

std::string BuildHeartbeatMessage() {
    nlohmann::json msg = {
        {"type", "HEARTBEAT"},
        {"version", kProtocolVersion}
    };
    return msg.dump();
}

std::string BuildDisconnectMessage(const std::string& participant_id) {
    nlohmann::json msg = {
        {"type", "DISCONNECT"},
        {"version", kProtocolVersion},
        {"payload", {{"participantId", participant_id}}}
    };
    return msg.dump();
}

RoccMessageType ParseMessageType(const nlohmann::json& msg) {
    const std::string type = SafeGetString(msg, "type");
    if (type == "AUTH") return RoccMessageType::Auth;
    if (type == "SDP") return RoccMessageType::Sdp;
    if (type == "ICE") return RoccMessageType::Ice;
    if (type == "HEARTBEAT") return RoccMessageType::Heartbeat;
    if (type == "DISCONNECT") return RoccMessageType::Disconnect;
    return RoccMessageType::Unknown;
}

std::optional<AuthResponsePayload> ParseAuthResponse(const nlohmann::json& msg) {
    if (!msg.contains("payload") || !msg.at("payload").is_object()) {
        return std::nullopt;
    }
    const auto& p = msg.at("payload");
    AuthResponsePayload out;
    out.session_id = SafeGetString(p, "sessionId");
    out.user_id = SafeGetString(p, "userId");

    if (p.contains("iceServers") && p.at("iceServers").is_array()) {
        for (const auto& s : p.at("iceServers")) {
            if (!s.is_object()) continue;
            IceServerConfig cfg;
            if (s.contains("urls")) {
                if (s.at("urls").is_string()) {
                    cfg.urls.push_back(s.at("urls").get<std::string>());
                } else if (s.at("urls").is_array()) {
                    for (const auto& u : s.at("urls")) {
                        if (u.is_string()) {
                            cfg.urls.push_back(u.get<std::string>());
                        }
                    }
                }
            }
            if (s.contains("url") && s.at("url").is_string()) {
                cfg.urls.push_back(s.at("url").get<std::string>());
            }
            cfg.username = SafeGetString(s, "username");
            cfg.credential = SafeGetString(s, "credential");
            if (!cfg.urls.empty()) {
                out.ice_servers.push_back(std::move(cfg));
            }
        }
    }

    if (p.contains("participants") && p.at("participants").is_array()) {
        for (const auto& part : p.at("participants")) {
            if (!part.is_object()) continue;
            ParticipantInfo info = ParseParticipant(part);
            if (!info.id.empty()) {
                out.participants.push_back(std::move(info));
            }
        }
    }

    return out;
}

std::optional<SdpMessagePayload> ParseSdpMessage(const nlohmann::json& msg) {
    if (!msg.contains("payload") || !msg.at("payload").is_object()) {
        return std::nullopt;
    }
    const auto& p = msg.at("payload");
    SdpMessagePayload out;
    out.type = SafeGetString(p, "type");
    out.sdp = SafeGetString(p, "sdp");
    out.receiver_id = SafeGetString(p, "receiverId");
    if (p.contains("sender") && p.at("sender").is_object()) {
        out.sender = ParseParticipant(p.at("sender"));
    }
    if (p.contains("tracks")) {
        out.tracks = ParseTracks(p.at("tracks"));
    }
    std::string role_str = SafeGetString(p, "sessionRole");
    if (role_str.empty()) {
        role_str = SafeGetString(p, "role");
    }
    out.session_role = ParseSessionRole(role_str);
    if (out.session_role == RoccSessionRole::Unified && !out.tracks.empty()) {
        out.session_role = InferRoleFromTracks(out.tracks);
    }
    constexpr size_t kMaxSdpPayloadBytes = 1024 * 1024;
    if ((out.type != "offer" && out.type != "answer" && out.type != "pranswer" &&
         out.type != "rollback") ||
        out.sdp.empty() || out.sdp.size() > kMaxSdpPayloadBytes || out.sender.id.empty()) {
        return std::nullopt;
    }
    return out;
}

std::optional<IceMessagePayload> ParseIceMessage(const nlohmann::json& msg) {
    if (!msg.contains("payload") || !msg.at("payload").is_object()) {
        return std::nullopt;
    }
    const auto& p = msg.at("payload");
    if (!p.contains("iceCandidate") || !p.at("iceCandidate").is_object()) {
        return std::nullopt;
    }
    const auto& c = p.at("iceCandidate");
    IceMessagePayload out;
    out.receiver_id = SafeGetString(p, "receiverId");
    if (p.contains("sender") && p.at("sender").is_object()) {
        out.sender = ParseParticipant(p.at("sender"));
    }
    out.ice_candidate.candidate = SafeGetString(c, "candidate");
    out.ice_candidate.sdp_mid = SafeGetString(c, "sdpMid");
    out.ice_candidate.username_fragment = SafeGetString(c, "usernameFragment");
    if (c.contains("sdpMLineIndex") && c.at("sdpMLineIndex").is_number_integer()) {
        out.ice_candidate.sdp_mline_index = c.at("sdpMLineIndex").get<int>();
    }
    std::string role_str = SafeGetString(p, "sessionRole");
    if (role_str.empty()) {
        role_str = SafeGetString(p, "role");
    }
    out.session_role = ParseSessionRole(role_str);
    if (out.sender.id.empty()) {
        return std::nullopt;
    }
    return out;
}

std::optional<DisconnectPayload> ParseDisconnectMessage(const nlohmann::json& msg) {
    if (!msg.contains("payload") || !msg.at("payload").is_object()) {
        return std::nullopt;
    }
    DisconnectPayload out;
    out.participant_id = SafeGetString(msg.at("payload"), "participantId");
    if (out.participant_id.empty()) {
        return std::nullopt;
    }
    return out;
}

std::string SessionRoleToString(RoccSessionRole role) {
    switch (role) {
        case RoccSessionRole::Console:
            return "console";
        case RoccSessionRole::Call:
            return "call";
        case RoccSessionRole::Unified:
        default:
            return "unified";
    }
}

RoccSessionRole ParseSessionRole(const std::string& role) {
    const std::string lower = ToLowerAscii(role);
    if (lower == "console") {
        return RoccSessionRole::Console;
    }
    if (lower == "call") {
        return RoccSessionRole::Call;
    }
    return RoccSessionRole::Unified;
}

std::string MakeSessionKey(const std::string& participant_id, RoccSessionRole role) {
    if (role == RoccSessionRole::Unified || participant_id.empty()) {
        return participant_id;
    }
    return participant_id + "#" + SessionRoleToString(role);
}

bool IsPoliteParticipant(const std::string& my_user_id, const std::string& remote_user_id) {
    return my_user_id < remote_user_id;
}

int ComputeTargetBitrateBps(int width, int height, int override_max_bps) {
    return ComputeTargetBitrateBpsForFps(width, height, 30, override_max_bps);
}

int ComputeTargetBitrateBpsForFps(int width, int height, int fps, int override_max_bps) {
    if (override_max_bps > 0) {
        return override_max_bps;
    }
    const bool high_fps = (fps > 30);
    const int long_edge = std::max(width, height);
    const int short_edge = std::min(width, height);
    if (long_edge > 2560 || short_edge > 1440) {
        return high_fps ? 28000000 : 20000000; // >1440p / 4K
    }
    if (long_edge > 1920 || short_edge > 1080) {
        return high_fps ? 22000000 : 15000000; // <=1440p
    }
    return high_fps ? 14000000 : 10000000;     // <=1080p
}

std::string RedactToken(const std::string& token) {
    if (token.empty()) {
        return "<empty>";
    }
    if (token.size() <= 12) {
        return "<redacted:" + std::to_string(token.size()) + "B>";
    }
    return token.substr(0, 6) + "..." + token.substr(token.size() - 4) +
           " (" + std::to_string(token.size()) + "B)";
}

std::string RedactSdpForLog(const std::string& sdp) {
    std::istringstream iss(sdp);
    std::ostringstream oss;
    std::string line;
    bool first = true;
    while (std::getline(iss, line)) {
        if (!first) oss << '\n';
        first = false;
        if (line.rfind("a=ice-pwd:", 0) == 0) {
            oss << "a=ice-pwd:<redacted>";
        } else if (line.rfind("a=fingerprint:", 0) == 0) {
            auto space = line.find(' ');
            if (space != std::string::npos) {
                oss << line.substr(0, space + 1) << "<redacted>";
            } else {
                oss << "a=fingerprint:<redacted>";
            }
        } else {
            oss << line;
        }
    }
    return oss.str();
}

std::string SummarizeSignalForLog(const nlohmann::json& msg) {
    const std::string type = SafeGetString(msg, "type");
    std::ostringstream oss;
    oss << "type=" << (type.empty() ? "<unknown>" : type);
    if (!msg.contains("payload") || !msg.at("payload").is_object()) {
        return oss.str();
    }
    const auto& p = msg.at("payload");
    if (type == "AUTH") {
        oss << " userId=" << SafeGetString(p, "userId")
            << " sessionId=" << SafeGetString(p, "sessionId")
            << " iceServers=" << (p.contains("iceServers") && p.at("iceServers").is_array()
                                      ? p.at("iceServers").size()
                                      : 0)
            << " participants=" << (p.contains("participants") && p.at("participants").is_array()
                                        ? p.at("participants").size()
                                        : 0);
    } else if (type == "SDP") {
        std::string sender_id = p.contains("sender") ? SafeGetString(p.at("sender"), "id") : "";
        oss << " sdpType=" << SafeGetString(p, "type")
            << " sender=" << sender_id
            << " receiver=" << SafeGetString(p, "receiverId")
            << " tracks=" << (p.contains("tracks") && p.at("tracks").is_array()
                                  ? p.at("tracks").size()
                                  : 0)
            << " sdpBytes=" << SafeGetString(p, "sdp").size();
    } else if (type == "ICE") {
        std::string sender_id = p.contains("sender") ? SafeGetString(p.at("sender"), "id") : "";
        std::string mid = p.contains("iceCandidate") ? SafeGetString(p.at("iceCandidate"), "sdpMid") : "";
        oss << " sender=" << sender_id
            << " receiver=" << SafeGetString(p, "receiverId")
            << " mid=" << mid;
    } else if (type == "DISCONNECT") {
        oss << " participantId=" << SafeGetString(p, "participantId");
    }
    return oss.str();
}

std::string DescribeCloseCode(int close_code) {
    switch (close_code) {
        case static_cast<int>(RoccCloseCode::InvalidToken):
            return "4000 Invalid/Expired Token";
        case static_cast<int>(RoccCloseCode::AuthTimeout):
            return "4001 Auth Timeout";
        case static_cast<int>(RoccCloseCode::MaxParticipants):
            return "4002 Room Max Participants Reached";
        case static_cast<int>(RoccCloseCode::DuplicateParticipant):
            return "4003 Duplicate Participant Connected";
        case static_cast<int>(RoccCloseCode::ParticipantLeft):
            return "4004 Participant Left";
        case static_cast<int>(RoccCloseCode::SessionLengthExceeded):
            return "4005 Session Length Exceeded";
        default:
            return std::to_string(close_code);
    }
}

} // namespace rocc

