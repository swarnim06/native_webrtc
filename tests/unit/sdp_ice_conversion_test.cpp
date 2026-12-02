#include <gtest/gtest.h>

#include "rocc/webrtc/webrtc.h"

#include <chrono>
#include <future>

namespace {

using namespace rocc::webrtc;

class SdpIceTestFixture : public ::testing::Test {
protected:
    void SetUp() override {
        WebRtcClientConfig cfg;
        cfg.log.min_level = LogLevel::None;
        client_ = WebRtcClient::Create(cfg);
        ASSERT_TRUE(client_->Initialize().ok());

        auto pc_res = client_->CreatePeerConnection(PeerConnectionConfig{});
        ASSERT_TRUE(pc_res.ok()) << pc_res.error().message;
        pc_ = pc_res.value();
    }

    void TearDown() override {
        if (pc_) {
            pc_->Close();
            pc_.reset();
        }
        if (client_) {
            client_->Shutdown();
            client_.reset();
        }
    }

    std::unique_ptr<WebRtcClient> client_;
    std::shared_ptr<PeerConnection> pc_;
};

TEST_F(SdpIceTestFixture, RejectsEmptyAndMalformedRemoteSdp) {
    {
        std::promise<Error> p;
        auto f = p.get_future();
        pc_->SetRemoteDescription(SessionDescription{SdpType::Offer, ""},
                                  [&](Error err) { p.set_value(std::move(err)); });
        ASSERT_EQ(f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        Error err = f.get();
        EXPECT_FALSE(err.ok());
        EXPECT_EQ(err.code, ErrorCode::InvalidArgument);
    }

    {
        std::promise<Error> p;
        auto f = p.get_future();
        pc_->SetRemoteDescription(SessionDescription{SdpType::Offer, "not-valid-sdp"},
                                  [&](Error err) { p.set_value(std::move(err)); });
        ASSERT_EQ(f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        Error err = f.get();
        EXPECT_FALSE(err.ok());
        EXPECT_EQ(err.code, ErrorCode::SdpParseFailed);
    }
}

TEST_F(SdpIceTestFixture, RejectsInvalidAndMalformedIceCandidates) {
    Error e1 = pc_->AddIceCandidate(IceCandidate{"0", 0, ""});
    EXPECT_EQ(e1.code, ErrorCode::InvalidArgument);

    Error e2 = pc_->AddIceCandidate(IceCandidate{"", -1, "candidate:1 1 udp 1 127.0.0.1 9 typ host"});
    EXPECT_EQ(e2.code, ErrorCode::InvalidArgument);

    Error e3 = pc_->AddIceCandidate(IceCandidate{"0", 0, "garbage-candidate-string"});
    EXPECT_EQ(e3.code, ErrorCode::SdpParseFailed);
}

TEST_F(SdpIceTestFixture, CreateOfferAndSetLocalDescriptionTransitionsSignalingState) {
    ASSERT_TRUE(pc_->CreateDataChannel("test").ok());

    std::promise<Result<SessionDescription>> offer_p;
    auto offer_f = offer_p.get_future();
    pc_->CreateOffer([&](Result<SessionDescription> res) { offer_p.set_value(std::move(res)); });
    ASSERT_EQ(offer_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    auto offer_res = offer_f.get();
    ASSERT_TRUE(offer_res.ok()) << offer_res.error().message;
    EXPECT_EQ(offer_res.value().type, SdpType::Offer);
    EXPECT_NE(offer_res.value().sdp.find("m=application"), std::string::npos);

    std::promise<Error> set_p;
    auto set_f = set_p.get_future();
    pc_->SetLocalDescription(offer_res.value(), [&](Error err) { set_p.set_value(std::move(err)); });
    ASSERT_EQ(set_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_TRUE(set_f.get().ok());

    EXPECT_EQ(pc_->GetSignalingState(), SignalingState::HaveLocalOffer);
}

}  // namespace
