#include "capture_source.h"
#include "dxgi_dirty_rects.h"
#include "peer_session.h"
#include "rocc_protocol.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void ExpectTrue(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": expected true: " << expr << std::endl;
        ++g_failures;
    }
}

template <typename A, typename B>
void ExpectEq(const A& actual, const B& expected, const char* expr, int line) {
    if (!(actual == expected)) {
        std::cerr << "[FAIL] line " << line << ": " << expr << " mismatch" << std::endl;
        ++g_failures;
    }
}

#define EXPECT_TRUE(x) ExpectTrue(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_FALSE(x) ExpectTrue(!static_cast<bool>(x), "!" #x, __LINE__)
#define EXPECT_EQ(a, b) ExpectEq((a), (b), #a " == " #b, __LINE__)

std::string EncodeBase64Url(const std::string& input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    int val = 0;
    int valb = -6;
    for (unsigned char c : input) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kAlphabet[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) {
        out.push_back(kAlphabet[((val << 8) >> (valb + 8)) & 0x3F]);
    }
    return out;
}

void TestJwtParsing() {
    nlohmann::json header = {{"alg", "HS256"}, {"typ", "JWT"}};
    nlohmann::json payload = {
        {"sub", "room-1234"},
        {"aud", {"user-abcd"}},
        {"orgId", "org-42"},
        {"signalingUrl", "wss://rocc.hospital.local:8443/philips/rocc/mediaService/signaling"},
        {"roomUniqueName", "console-room-1"},
        {"userUniqueName", "Console-Spoke-A"},
        {"exp", 1900000000}
    };
    std::string jwt = EncodeBase64Url(header.dump()) + "." +
                      EncodeBase64Url(payload.dump()) + ".sigpart";

    auto claims = rocc::ParseRoccJwtClaims(jwt);
    EXPECT_TRUE(claims.has_value());
    EXPECT_EQ(claims->room_id, std::string("room-1234"));
    EXPECT_EQ(claims->user_id, std::string("user-abcd"));
    EXPECT_EQ(claims->org_id, std::string("org-42"));
    EXPECT_EQ(claims->room_unique_name, std::string("console-room-1"));
    EXPECT_EQ(claims->user_unique_name, std::string("Console-Spoke-A"));
    EXPECT_EQ(claims->exp, 1900000000);

    auto url = rocc::ParseSignalingUrl(claims->signaling_url);
    EXPECT_TRUE(url.has_value());
    EXPECT_TRUE(url->use_tls);
    EXPECT_EQ(url->host, std::string("rocc.hospital.local"));
    EXPECT_EQ(url->port, std::string("8443"));
    EXPECT_EQ(url->path, std::string("/philips/rocc/mediaService/signaling"));

    auto ws_url = rocc::ParseSignalingUrl("ws://127.0.0.1/signaling");
    EXPECT_TRUE(ws_url.has_value());
    EXPECT_FALSE(ws_url->use_tls);
    EXPECT_EQ(ws_url->host, std::string("127.0.0.1"));
    EXPECT_EQ(ws_url->port, std::string("80"));
    EXPECT_EQ(ws_url->path, std::string("/signaling"));

    EXPECT_FALSE(rocc::ParseRoccJwtClaims("not-a-jwt").has_value());
}

void TestSignalingMessagesAndTracks() {
    std::string fresh_auth = rocc::BuildAuthMessage("room-1", "tok-abc");
    auto j_fresh = nlohmann::json::parse(fresh_auth);
    EXPECT_EQ(j_fresh["type"], "AUTH");
    EXPECT_EQ(j_fresh["version"], 1);
    EXPECT_EQ(j_fresh["payload"]["roomId"], "room-1");
    EXPECT_EQ(j_fresh["payload"]["token"], "tok-abc");
    EXPECT_FALSE(j_fresh["payload"].contains("sessionId"));

    std::string resume_auth = rocc::BuildAuthMessage("room-1", "tok-abc", "sess-999");
    auto j_resume = nlohmann::json::parse(resume_auth);
    EXPECT_EQ(j_resume["payload"]["sessionId"], "sess-999");

    rocc::SdpMessagePayload sdp;
    sdp.type = "offer";
    sdp.sdp = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\na=ice-pwd:secretpwd\r\n";
    sdp.receiver_id = "eu-user-2";
    sdp.sender = {"local-user-1", "DisplayHost"};
    sdp.tracks = {
        {"video", "track-uuid-1", "Display 1", "0", {{"source", "hdmi"}}}
    };

    std::string serialized_sdp = rocc::BuildSdpMessage(sdp);
    auto j_sdp = nlohmann::json::parse(serialized_sdp);
    EXPECT_EQ(rocc::ParseMessageType(j_sdp), rocc::RoccMessageType::Sdp);

    auto parsed_sdp = rocc::ParseSdpMessage(j_sdp);
    EXPECT_TRUE(parsed_sdp.has_value());
    EXPECT_EQ(parsed_sdp->type, std::string("offer"));
    EXPECT_EQ(parsed_sdp->receiver_id, std::string("eu-user-2"));
    EXPECT_EQ(parsed_sdp->sender.id, std::string("local-user-1"));
    EXPECT_EQ(parsed_sdp->tracks.size(), static_cast<size_t>(1));
    EXPECT_EQ(parsed_sdp->tracks[0].mid, std::string("0"));
    EXPECT_EQ(parsed_sdp->tracks[0].name, std::string("Display 1"));
    EXPECT_EQ(parsed_sdp->tracks[0].track_id, std::string("track-uuid-1"));
    EXPECT_EQ(parsed_sdp->tracks[0].attributes.at("source"), std::string("hdmi"));

    rocc::IceMessagePayload ice;
    ice.receiver_id = "eu-user-2";
    ice.sender = {"local-user-1", "DisplayHost"};
    ice.ice_candidate = {"candidate:1 1 udp 2122260223 192.168.1.10 50000 typ host", "0", 0, ""};
    auto j_ice = nlohmann::json::parse(rocc::BuildIceMessage(ice));
    auto parsed_ice = rocc::ParseIceMessage(j_ice);
    EXPECT_TRUE(parsed_ice.has_value());
    EXPECT_EQ(parsed_ice->ice_candidate.sdp_mid, std::string("0"));
    EXPECT_EQ(parsed_ice->ice_candidate.sdp_mline_index, 0);

    auto j_disc = nlohmann::json::parse(rocc::BuildDisconnectMessage("eu-user-2"));
    auto parsed_disc = rocc::ParseDisconnectMessage(j_disc);
    EXPECT_TRUE(parsed_disc.has_value());
    EXPECT_EQ(parsed_disc->participant_id, std::string("eu-user-2"));

    EXPECT_FALSE(rocc::ExceedsMaxWsFrame(std::string(32000, 'a')));
    EXPECT_TRUE(rocc::ExceedsMaxWsFrame(std::string(32001, 'a')));
}

void TestSecretRedactionAndBitrateLadder() {
    std::string redacted = rocc::RedactToken("eyJhbGciOiJIUzI1NiJ9.payload.signature123");
    EXPECT_TRUE(redacted.find("payload") == std::string::npos);

    std::string sdp = "v=0\r\na=ice-pwd:supersecreticepassword\r\na=fingerprint:sha-256 AA:BB:CC\r\n";
    std::string safe_sdp = rocc::RedactSdpForLog(sdp);
    EXPECT_TRUE(safe_sdp.find("supersecreticepassword") == std::string::npos);
    EXPECT_TRUE(safe_sdp.find("AA:BB:CC") == std::string::npos);
    EXPECT_TRUE(safe_sdp.find("a=ice-pwd:<redacted>") != std::string::npos);
    EXPECT_TRUE(safe_sdp.find("a=fingerprint:sha-256 <redacted>") != std::string::npos);

    EXPECT_EQ(rocc::ComputeTargetBitrateBps(1920, 1080), 10000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBps(2560, 1440), 15000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBps(3840, 2160), 20000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBps(4096, 2160), 20000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBps(3840, 2160, 12000000), 12000000);
}

void TestPerfectNegotiationState() {
    EXPECT_TRUE(rocc::IsPoliteParticipant("user-a", "user-b"));
    EXPECT_FALSE(rocc::IsPoliteParticipant("user-b", "user-a"));

    // Polite peer glare -> RollbackThenApplyOffer, buffer ICE until remote description applied.
    webrtc_demo::PerfectNegotiationState polite(true);
    polite.BeginCreateOffer();
    auto d_polite = polite.EvaluateIncomingSdp(
        "offer", rocc::webrtc::SignalingState::HaveLocalOffer);
    EXPECT_EQ(d_polite, webrtc_demo::IncomingSdpDecision::RollbackThenApplyOffer);

    rocc::IceCandidateInfo c1{"cand1", "0", 0, ""};
    EXPECT_FALSE(polite.OnIceCandidateReceived(c1));
    EXPECT_EQ(polite.PendingIceCount(), static_cast<size_t>(1));

    auto drained = polite.OnRemoteDescriptionApplied();
    EXPECT_EQ(drained.size(), static_cast<size_t>(1));
    EXPECT_EQ(polite.PendingIceCount(), static_cast<size_t>(0));
    EXPECT_TRUE(polite.OnIceCandidateReceived(c1));

    // Impolite peer glare -> IgnoreGlare and drop incoming ICE for ignored offer.
    webrtc_demo::PerfectNegotiationState impolite(false);
    impolite.BeginCreateOffer();
    auto d_impolite = impolite.EvaluateIncomingSdp(
        "offer", rocc::webrtc::SignalingState::HaveLocalOffer);
    EXPECT_EQ(d_impolite, webrtc_demo::IncomingSdpDecision::IgnoreGlare);
    EXPECT_FALSE(impolite.OnIceCandidateReceived(c1));
    EXPECT_EQ(impolite.PendingIceCount(), static_cast<size_t>(0));

    // When valid answer arrives, IgnoreGlare is cleared and answer is applied.
    impolite.EndCreateOffer();
    auto d_ans = impolite.EvaluateIncomingSdp(
        "answer", rocc::webrtc::SignalingState::HaveLocalOffer);
    EXPECT_EQ(d_ans, webrtc_demo::IncomingSdpDecision::ApplyRemoteAnswer);
    EXPECT_TRUE(impolite.is_setting_remote_answer_pending());
    impolite.ClearRemoteAnswerPending();
    EXPECT_FALSE(impolite.is_setting_remote_answer_pending());
    d_ans = impolite.EvaluateIncomingSdp(
        "answer", rocc::webrtc::SignalingState::HaveLocalOffer);
    EXPECT_EQ(d_ans, webrtc_demo::IncomingSdpDecision::ApplyRemoteAnswer);
    impolite.OnRemoteDescriptionApplied();
    EXPECT_FALSE(impolite.is_setting_remote_answer_pending());
    EXPECT_TRUE(impolite.has_remote_description());
}

void TestUrlAndSdpValidation() {
    using rocc::ParseSdpMessage;
    using rocc::ParseSignalingUrl;

    EXPECT_TRUE(ParseSignalingUrl("wss://example.com:8443/ws?room=1").has_value());
    EXPECT_TRUE(ParseSignalingUrl("ws://127.0.0.1/signaling").has_value());

    // Reject whitespace, control characters, CRLF injection, and out-of-range ports (F-012).
    EXPECT_FALSE(ParseSignalingUrl("wss://example.com\r\nX-Inject: 1").has_value());
    EXPECT_FALSE(ParseSignalingUrl("wss://example.com/ws bad").has_value());
    EXPECT_FALSE(ParseSignalingUrl("wss://example.com:65536/ws").has_value());
    EXPECT_FALSE(ParseSignalingUrl("wss://example.com:0/ws").has_value());
    EXPECT_FALSE(ParseSignalingUrl("wss://example.com:abc/ws").has_value());

    // Reject invalid SDP enum strings or non-string SDP types.
    nlohmann::json bad_type = {
        {"type", "SDP"},
        {"payload", {{"type", "invalid_enum"}, {"sdp", "v=0\r\n"}, {"sender", {{"id", "p1"}}}}}};
    EXPECT_FALSE(ParseSdpMessage(bad_type).has_value());
    nlohmann::json non_string_type = {
        {"type", "SDP"},
        {"payload", {{"type", 42}, {"sdp", "v=0\r\n"}, {"sender", {{"id", "p1"}}}}}};
    EXPECT_FALSE(ParseSdpMessage(non_string_type).has_value());
    nlohmann::json valid_offer = {
        {"type", "SDP"},
        {"payload", {{"type", "offer"}, {"sdp", "v=0\r\n"}, {"sender", {{"id", "p1"}}}}}};
    auto parsed = ParseSdpMessage(valid_offer);
    EXPECT_TRUE(parsed.has_value());
    if (parsed.has_value()) {
        EXPECT_EQ(parsed->type, std::string("offer"));
        EXPECT_EQ(parsed->session_role, rocc::RoccSessionRole::Unified);
    }
}

void TestSplitSessionRoleWireCompatibility() {
    using namespace rocc;
    EXPECT_EQ(SessionRoleToString(RoccSessionRole::Unified), std::string("unified"));
    EXPECT_EQ(SessionRoleToString(RoccSessionRole::Console), std::string("console"));
    EXPECT_EQ(SessionRoleToString(RoccSessionRole::Call), std::string("call"));
    EXPECT_EQ(ParseSessionRole("CONSOLE"), RoccSessionRole::Console);
    EXPECT_EQ(ParseSessionRole("Call"), RoccSessionRole::Call);
    EXPECT_EQ(ParseSessionRole(""), RoccSessionRole::Unified);
    EXPECT_EQ(MakeSessionKey("tech-1", RoccSessionRole::Unified), std::string("tech-1"));
    EXPECT_EQ(MakeSessionKey("tech-1", RoccSessionRole::Console), std::string("tech-1#console"));
    EXPECT_EQ(MakeSessionKey("tech-1", RoccSessionRole::Call), std::string("tech-1#call"));

    // Legacy unified messages omit sessionRole for full backward compatibility.
    SdpMessagePayload unified;
    unified.type = "offer";
    unified.sdp = "v=0\r\n";
    unified.receiver_id = "tech-1";
    unified.sender = {"eu-1", "EU"};
    const auto unified_json = nlohmann::json::parse(BuildSdpMessage(unified));
    EXPECT_TRUE(!unified_json.at("payload").contains("sessionRole"));

    // Split Console & Call messages preserve explicit role across SDP + ICE round-trips.
    SdpMessagePayload console_sdp = unified;
    console_sdp.session_role = RoccSessionRole::Console;
    const auto parsed_console = ParseSdpMessage(nlohmann::json::parse(BuildSdpMessage(console_sdp)));
    EXPECT_TRUE(parsed_console.has_value());
    if (parsed_console.has_value()) {
        EXPECT_EQ(parsed_console->session_role, RoccSessionRole::Console);
    }

    IceMessagePayload call_ice;
    call_ice.receiver_id = "tech-1";
    call_ice.sender = {"eu-1", "EU"};
    call_ice.ice_candidate = {"candidate:1 1 udp 1 127.0.0.1 9 typ host", "audio", 0, ""};
    call_ice.session_role = RoccSessionRole::Call;
    const auto parsed_call_ice = ParseIceMessage(nlohmann::json::parse(BuildIceMessage(call_ice)));
    EXPECT_TRUE(parsed_call_ice.has_value());
    if (parsed_call_ice.has_value()) {
        EXPECT_EQ(parsed_call_ice->session_role, RoccSessionRole::Call);
    }

    // Fallback: infer role from track attributes when top-level sessionRole is absent.
    nlohmann::json attr_sdp = {
        {"type", "SDP"},
        {"payload",
         {{"type", "offer"},
          {"sdp", "v=0\r\n"},
          {"sender", {{"id", "eu-1"}}},
          {"tracks", {{{"kind", "audio"}, {"trackId", "a0"}, {"attributes", {{"roccRole", "call"}}}}}}}}};
    const auto inferred = ParseSdpMessage(attr_sdp);
    EXPECT_TRUE(inferred.has_value());
    if (inferred.has_value()) {
        EXPECT_EQ(inferred->session_role, RoccSessionRole::Call);
    }
}

void TestIceRecoveryPolicy() {
    using webrtc_demo::IceRecoveryAction;
    using webrtc_demo::IceRecoveryPolicy;
    using rocc::webrtc::IceConnectionState;
    using Clock = std::chrono::steady_clock;

    IceRecoveryPolicy::Config cfg;
    cfg.max_restarts = 3;
    cfg.base_backoff = std::chrono::milliseconds(1000);
    cfg.max_backoff = std::chrono::milliseconds(4000);
    cfg.disconnected_grace = std::chrono::milliseconds(5000);
    IceRecoveryPolicy policy(cfg);

    auto t = Clock::now();

    // First failure restarts immediately.
    EXPECT_EQ(policy.OnIceStateChanged(IceConnectionState::Failed, t),
              IceRecoveryAction::RestartIce);
    EXPECT_EQ(policy.AttemptCount(), 1);

    // Repeated failure before backoff expires is suppressed.
    EXPECT_EQ(policy.OnIceStateChanged(IceConnectionState::Failed, t + std::chrono::milliseconds(500)),
              IceRecoveryAction::None);

    // After 1s backoff, second attempt fires (next backoff = 2s).
    t += std::chrono::milliseconds(1000);
    EXPECT_EQ(policy.Poll(t), IceRecoveryAction::RestartIce);
    EXPECT_EQ(policy.AttemptCount(), 2);
    EXPECT_EQ(policy.Poll(t + std::chrono::milliseconds(1500)), IceRecoveryAction::None);

    // After 2s backoff, third attempt fires (next backoff = 4s).
    t += std::chrono::milliseconds(2000);
    EXPECT_EQ(policy.Poll(t), IceRecoveryAction::RestartIce);
    EXPECT_EQ(policy.AttemptCount(), 3);

    // After 4s backoff, budget is exhausted -> GiveUp once, then None.
    t += std::chrono::milliseconds(4000);
    EXPECT_EQ(policy.Poll(t), IceRecoveryAction::GiveUp);
    EXPECT_TRUE(policy.Exhausted());
    EXPECT_EQ(policy.OnIceStateChanged(IceConnectionState::Failed, t + std::chrono::seconds(10)),
              IceRecoveryAction::None);

    // Recovery resets budget and timers.
    EXPECT_EQ(policy.OnIceStateChanged(IceConnectionState::Connected, t + std::chrono::seconds(11)),
              IceRecoveryAction::None);
    EXPECT_EQ(policy.AttemptCount(), 0);
    EXPECT_FALSE(policy.Exhausted());

    // Disconnected waits for grace period before escalating to RestartIce.
    t += std::chrono::seconds(20);
    EXPECT_EQ(policy.OnIceStateChanged(IceConnectionState::Disconnected, t),
              IceRecoveryAction::None);
    EXPECT_EQ(policy.Poll(t + std::chrono::milliseconds(4999)), IceRecoveryAction::None);
    EXPECT_EQ(policy.Poll(t + std::chrono::milliseconds(5000)), IceRecoveryAction::RestartIce);
    EXPECT_EQ(policy.AttemptCount(), 1);
}

void TestLatestFrameMailboxAndFpsBitrateLadder() {
    webrtc_demo::LatestFrameMailbox<int> mb;
    EXPECT_EQ(mb.Published(), 0u);
    EXPECT_EQ(mb.Overwrites(), 0u);

    // First publish does not overwrite; subsequent publishes overwrite unconsumed item.
    EXPECT_FALSE(mb.Publish(1, 100));
    EXPECT_TRUE(mb.Publish(2, 200));
    EXPECT_TRUE(mb.Publish(3, 300));
    EXPECT_EQ(mb.Published(), 3u);
    EXPECT_EQ(mb.Overwrites(), 2u);

    std::atomic<bool> running{true};
    int val = 0;
    int64_t ts = 0;
    EXPECT_TRUE(mb.WaitTake(val, ts, running));
    EXPECT_EQ(val, 3);
    EXPECT_EQ(ts, 300);
    EXPECT_EQ(mb.Consumed(), 1u);

    // FPS-aware bitrate ladder preserves 30fps defaults and scales >30fps.
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(1920, 1080, 30), 10000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(1920, 1080, 60), 14000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(2560, 1440, 30), 15000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(2560, 1440, 60), 22000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(3840, 2160, 30), 20000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(3840, 2160, 60), 28000000);
    EXPECT_EQ(rocc::ComputeTargetBitrateBpsForFps(3840, 2160, 60, 9000000), 9000000);
}

void TestDxgiDirtyRectsHelpers() {
    using namespace webrtc_demo;

    // Clamp + even 2x2 outward alignment for 4:2:0 chroma bounds.
    EXPECT_EQ(ClampAndAlignRectEven2x2({1, 3, 101, 105}, 1920, 1080),
              (RectI{0, 2, 102, 106}));
    EXPECT_EQ(ClampAndAlignRectEven2x2({-10, -5, 1367, 769}, 1365, 767),
              (RectI{0, 0, 1365, 767}));
    EXPECT_TRUE(ClampAndAlignRectEven2x2({50, 50, 50, 80}, 1920, 1080).IsEmpty());
    EXPECT_TRUE(ClampAndAlignRectEven2x2({2000, 0, 2100, 100}, 1920, 1080).IsEmpty());

    // Move rect clamping keeps source and destination dimensions identical.
    MoveRectI clamped{};
    EXPECT_TRUE(ClampMoveRect({10, 20, {30, 50, 130, 150}}, 1920, 1080, clamped));
    EXPECT_EQ(clamped.src_x, 10);
    EXPECT_EQ(clamped.src_y, 20);
    EXPECT_EQ(clamped.dst, (RectI{30, 50, 130, 150}));
    EXPECT_EQ(MoveSourceRect(clamped), (RectI{10, 20, 110, 120}));
    EXPECT_TRUE(RectsOverlap(MoveSourceRect(clamped), clamped.dst));

    EXPECT_TRUE(ClampMoveRect({-10, 0, {10, 0, 110, 100}}, 1920, 1080, clamped));
    EXPECT_EQ(clamped.src_x, 0);
    EXPECT_EQ(clamped.dst, (RectI{20, 0, 110, 100}));
    EXPECT_EQ(MoveSourceRect(clamped).Width(), clamped.dst.Width());
    EXPECT_FALSE(ClampMoveRect({2000, 0, {2010, 0, 2100, 100}}, 1920, 1080, clamped));

    // Exact union area prevents double-counting overlapping dirty rects.
    std::vector<RectI> overlapping = {
        {0, 0, 600, 1000},
        {200, 0, 800, 1000}, // overlaps by 400x1000 -> union is 800x1000 = 80% of 1000x1000
    };
    EXPECT_EQ(ComputeUnionArea(overlapping), int64_t{800000});

    std::vector<RectI> nearly_identical = {
        {0, 0, 500, 1000},
        {0, 0, 500, 1000}, // naive sum = 100%, true union = 50% (below 55% threshold)
    };
    const int64_t union_50 = ComputeUnionArea(nearly_identical);
    EXPECT_EQ(union_50, int64_t{500000});
    EXPECT_FALSE(ShouldFallbackToFullFrame(union_50, 1000, 1000, 0.55));
    EXPECT_TRUE(ShouldFallbackToFullFrame(550001, 1000, 1000, 0.55));

    // Accumulator starts full, clears cleanly, merges overlaps without L-shape bloat,
    // and promotes to full on >55% area or >max_rects.
    DirtyRectAccumulator acc(4, 0.55);
    EXPECT_TRUE(acc.NeedsFull());
    acc.Clear();
    EXPECT_FALSE(acc.NeedsFull());

    acc.AddRect({1, 1, 101, 101}, 1000, 1000);
    acc.AddRect({50, 50, 150, 150}, 1000, 1000);
    EXPECT_FALSE(acc.NeedsFull());
    EXPECT_EQ(acc.Rects().size(), size_t{1});

    // Crossing thin bars should not merge into one huge box.
    acc.Clear();
    acc.AddRect({0, 490, 1000, 510}, 1000, 1000);
    acc.AddRect({490, 0, 510, 1000}, 1000, 1000);
    EXPECT_FALSE(acc.NeedsFull());
    EXPECT_EQ(acc.Rects().size(), size_t{2});

    // Exceeding >55% promotes to full.
    acc.AddRect({0, 0, 800, 800}, 1000, 1000);
    EXPECT_TRUE(acc.NeedsFull());

    // Exceeding max_rects (4) promotes to full.
    acc.Clear();
    acc.AddRect({0, 0, 10, 10}, 1000, 1000);
    acc.AddRect({100, 0, 110, 10}, 1000, 1000);
    acc.AddRect({200, 0, 210, 10}, 1000, 1000);
    acc.AddRect({300, 0, 310, 10}, 1000, 1000);
    EXPECT_FALSE(acc.NeedsFull());
    acc.AddRect({400, 0, 410, 10}, 1000, 1000);
    EXPECT_TRUE(acc.NeedsFull());
}

} // namespace

int main() {
    TestJwtParsing();
    TestSignalingMessagesAndTracks();
    TestSecretRedactionAndBitrateLadder();
    TestPerfectNegotiationState();
    TestUrlAndSdpValidation();
    TestSplitSessionRoleWireCompatibility();
    TestIceRecoveryPolicy();
    TestLatestFrameMailboxAndFpsBitrateLadder();
    TestDxgiDirtyRectsHelpers();

    if (g_failures == 0) {
        std::cout << "[PASS] All ROCC protocol & Perfect Negotiation unit tests passed." << std::endl;
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " unit test assertion(s) failed." << std::endl;
    return 1;
}

