#include <gtest/gtest.h>

#include "rocc/webrtc/webrtc.h"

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

}  // namespace
