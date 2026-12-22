#include <gtest/gtest.h>

#include "rocc/webrtc/webrtc.h"

#include <memory>

namespace {

using namespace rocc::webrtc;

TEST(ConfigValidationTest, CreatePeerConnectionBeforeInitFails) {
    auto client = WebRtcClient::Create();
    EXPECT_FALSE(client->IsInitialized());
    EXPECT_EQ(client->ActivePeerConnectionCount(), 0u);

    auto res = client->CreatePeerConnection(PeerConnectionConfig{});
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res.error().code, ErrorCode::NotInitialized);
}

TEST(ConfigValidationTest, DoubleInitializeReturnsAlreadyInitialized) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);

    ASSERT_TRUE(client->Initialize().ok());
    EXPECT_TRUE(client->IsInitialized());

    Error second = client->Initialize();
    EXPECT_FALSE(second.ok());
    EXPECT_EQ(second.code, ErrorCode::AlreadyInitialized);

    client->Shutdown();
    EXPECT_FALSE(client->IsInitialized());
}

TEST(ConfigValidationTest, RejectsInvalidPoolSizeAndEmptyIceUrls) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    PeerConnectionConfig negative_pool;
    negative_pool.network.ice_candidate_pool_size = -1;
    auto r1 = client->CreatePeerConnection(negative_pool);
    EXPECT_FALSE(r1.ok());
    EXPECT_EQ(r1.error().code, ErrorCode::InvalidArgument);

    PeerConnectionConfig empty_urls;
    empty_urls.ice_servers.push_back(IceServer{{}, "", ""});
    auto r2 = client->CreatePeerConnection(empty_urls);
    EXPECT_FALSE(r2.ok());
    EXPECT_EQ(r2.error().code, ErrorCode::InvalidArgument);

    PeerConnectionConfig blank_url;
    blank_url.ice_servers.push_back(IceServer{{""}, "", ""});
    auto r3 = client->CreatePeerConnection(blank_url);
    EXPECT_FALSE(r3.ok());
    EXPECT_EQ(r3.error().code, ErrorCode::InvalidArgument);

    PeerConnectionConfig with_stun;
    with_stun.ice_servers.push_back(IceServer{{"stun:stun.l.google.com:19302"}, "", ""});
    with_stun.network.ice_candidate_pool_size = 1;
    auto r4 = client->CreatePeerConnection(with_stun);
    ASSERT_TRUE(r4.ok()) << r4.error().message;
    r4.value()->Close();

    client->Shutdown();
}

TEST(ConfigValidationTest, AcceptsMultipleStunAndTurnServersWithMultipleUrls) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    // Empty ICE servers succeeds and tears down cleanly.
    {
        PeerConnectionConfig empty_ice;
        auto res = client->CreatePeerConnection(empty_ice);
        ASSERT_TRUE(res.ok()) << res.error().message;
        res.value()->Close();
    }

    // Multiple STUN + multiple TURN servers with multiple URLs per server (F-002).
    for (int iter = 0; iter < 5; ++iter) {
        PeerConnectionConfig multi_ice;
        multi_ice.ice_servers.push_back(IceServer{
            {"stun:stun1.l.google.com:19302", "stun:stun2.l.google.com:19302"},
            "",
            "",
        });
        multi_ice.ice_servers.push_back(IceServer{
            {"turn:turn1.example.com:3478?transport=udp",
             "turns:turn1.example.com:5349?transport=tcp"},
            "user_a",
            "pass_a",
        });
        multi_ice.ice_servers.push_back(IceServer{
            {"turn:turn2.example.com:3478", "stun:stun3.l.google.com:19302"},
            "user_b",
            "pass_b",
        });

        auto observer = std::make_shared<PeerConnectionObserver>();
        auto res = client->CreatePeerConnection(multi_ice, observer);
        ASSERT_TRUE(res.ok()) << res.error().message;
        EXPECT_EQ(client->ActivePeerConnectionCount(), 1u);

        // Also validate SetConfiguration across Chromium std::vector boundary (empty <-> multi-URL).
        PeerConnectionConfig updated_empty;
        ASSERT_TRUE(res.value()->SetConfiguration(updated_empty).ok());
        ASSERT_TRUE(res.value()->SetConfiguration(multi_ice).ok());

        res.value()->Close();
    }

    client->Shutdown();
}

TEST(ConfigValidationTest, RejectsOversizedIceServerListAndCleansFailurePaths) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    // >32 ICE servers exceeds bounded conversion limit (F-012) and tests failure cleanup (F-001).
    for (int i = 0; i < 4; ++i) {
        PeerConnectionConfig too_many_servers;
        for (int s = 0; s < 33; ++s) {
            too_many_servers.ice_servers.push_back(
                IceServer{{"stun:stun.l.google.com:19302"}, "", ""});
        }
        auto observer = std::make_shared<PeerConnectionObserver>();
        auto res = client->CreatePeerConnection(too_many_servers, observer);
        EXPECT_FALSE(res.ok());
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
        EXPECT_EQ(client->ActivePeerConnectionCount(), 0u);
    }

    client->Shutdown();
}

TEST(ConfigValidationTest, ValidatesAndAppliesIceTimingAndContinualGathering) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    PeerConnectionConfig bad_timeout;
    bad_timeout.network.ice_connection_receiving_timeout_ms = 500;
    EXPECT_EQ(client->CreatePeerConnection(bad_timeout).error().code, ErrorCode::InvalidArgument);

    PeerConnectionConfig bad_backup;
    bad_backup.network.ice_backup_candidate_pair_ping_interval_ms = 200;
    EXPECT_EQ(client->CreatePeerConnection(bad_backup).error().code, ErrorCode::InvalidArgument);

    PeerConnectionConfig bad_min_interval;
    bad_min_interval.network.ice_check_min_interval_ms = 10;
    EXPECT_EQ(client->CreatePeerConnection(bad_min_interval).error().code,
              ErrorCode::InvalidArgument);

    PeerConnectionConfig valid;
    valid.network.continual_gathering_policy = ContinualGatheringPolicy::GatherContinually;
    valid.network.ice_connection_receiving_timeout_ms = 10000;
    valid.network.ice_backup_candidate_pair_ping_interval_ms = 5000;
    valid.network.ice_check_min_interval_ms = 200;
    valid.network.disable_ipv6_on_wifi = true;
    auto pc_res = client->CreatePeerConnection(valid);
    ASSERT_TRUE(pc_res.ok()) << pc_res.error().message;
    EXPECT_TRUE(pc_res.value()->SetConfiguration(valid).ok());
    pc_res.value()->Close();

    client->Shutdown();
}

}  // namespace
