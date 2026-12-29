#pragma once

#include "rocc_signaling_types.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace rocc {

// Base64URL decoding per RFC 7515 / RFC 4648 Section 5.
std::optional<std::string> DecodeBase64Url(const std::string& input);

// Extracts ROCC claims from the payload section of a JWT without network I/O.
// Note: Signature verification is performed server-side by rocc-media-service.
std::optional<RoccJwtClaims> ParseRoccJwtClaims(const std::string& jwt);

// Parses a ws:// or wss:// signaling URL into host, port, path, and TLS flag.
std::optional<ParsedSignalingUrl> ParseSignalingUrl(const std::string& url);

// Message builders matching rocc-media-client-sdk & rocc-media-service v1 wire format.
std::string BuildAuthMessage(const std::string& room_id,
                             const std::string& token,
                             const std::string& session_id = "");
std::string BuildSdpMessage(const SdpMessagePayload& payload);
std::string BuildIceMessage(const IceMessagePayload& payload);
std::string BuildHeartbeatMessage();
std::string BuildDisconnectMessage(const std::string& participant_id);

nlohmann::json SerializeTracks(const std::vector<TrackMetadata>& tracks);
std::vector<TrackMetadata> ParseTracks(const nlohmann::json& arr);

// Message parsers.
RoccMessageType ParseMessageType(const nlohmann::json& msg);
std::optional<AuthResponsePayload> ParseAuthResponse(const nlohmann::json& msg);
std::optional<SdpMessagePayload> ParseSdpMessage(const nlohmann::json& msg);
std::optional<IceMessagePayload> ParseIceMessage(const nlohmann::json& msg);
std::optional<DisconnectPayload> ParseDisconnectMessage(const nlohmann::json& msg);

// rocc-media-service enforces a 32,000 byte WebSocket text frame limit.
inline bool ExceedsMaxWsFrame(const std::string& serialized) {
    return serialized.size() > kMaxWsTextFrameBytes;
}

// Session role / key helpers for ROCC 6-PC (Console + Call) topology.
std::string SessionRoleToString(RoccSessionRole role);
RoccSessionRole ParseSessionRole(const std::string& role);
std::string MakeSessionKey(const std::string& participant_id, RoccSessionRole role);

// W3C Perfect Negotiation role: polite when local userId < remote userId.
bool IsPoliteParticipant(const std::string& my_user_id, const std::string& remote_user_id);

// ROCC console bitrate ladder: 10M (<=1080p), 15M (<=1440p), 20M (>1440p/4K).
int ComputeTargetBitrateBps(int width, int height, int override_max_bps = 0);
// FPS-aware variant scaling >30fps targets (e.g. 1440p60->22M, 4K60->28M).
int ComputeTargetBitrateBpsForFps(int width, int height, int fps, int override_max_bps = 0);

// Secret-redacting log helpers.
std::string RedactToken(const std::string& token);
std::string RedactSdpForLog(const std::string& sdp);
std::string SummarizeSignalForLog(const nlohmann::json& msg);

// Human-readable label for ROCC WebSocket close codes 4000-4005.
std::string DescribeCloseCode(int close_code);

} // namespace rocc

