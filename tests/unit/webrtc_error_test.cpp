#include <gtest/gtest.h>

#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_types.h"
#include "rocc/webrtc/webrtc_version.h"

#include <string>

namespace {

using namespace rocc::webrtc;

TEST(WebRtcErrorTest, ErrorOkAndMakeWorkCorrectly) {
    Error ok = Error::Ok();
    EXPECT_TRUE(ok.ok());
    EXPECT_TRUE(static_cast<bool>(ok));
    EXPECT_EQ(ok.code, ErrorCode::Ok);
    EXPECT_STREQ(ToString(ok.code), "Ok");

    Error err = Error::Make(ErrorCode::SdpParseFailed, "bad sdp line");
    EXPECT_FALSE(err.ok());
    EXPECT_FALSE(static_cast<bool>(err));
    EXPECT_EQ(err.code, ErrorCode::SdpParseFailed);
    EXPECT_EQ(err.message, "bad sdp line");
    EXPECT_STREQ(ToString(err.code), "SdpParseFailed");
}

TEST(WebRtcErrorTest, ResultValueAndErrNormalizesOkCode) {
    auto good = Result<int>::Ok(42);
    EXPECT_TRUE(good.ok());
    EXPECT_EQ(good.value(), 42);
    EXPECT_TRUE(good.error().ok());

    auto normalized = Result<int>::Err(Error::Ok());
    EXPECT_FALSE(normalized.ok());
    EXPECT_EQ(normalized.error().code, ErrorCode::InternalError);

    auto failed = Result<std::string>::Err(ErrorCode::InvalidState, "closed");
    EXPECT_FALSE(failed.ok());
    EXPECT_EQ(failed.error().code, ErrorCode::InvalidState);
    EXPECT_EQ(failed.error().message, "closed");
}

TEST(WebRtcTypesTest, EnumStringsAndVersionAreNonEmpty) {
    EXPECT_STREQ(ToString(SdpType::Offer), "offer");
    EXPECT_STREQ(ToString(SdpType::Answer), "answer");
    EXPECT_STREQ(ToString(SdpType::PrAnswer), "pranswer");
    EXPECT_STREQ(ToString(SdpType::Rollback), "rollback");
    EXPECT_STREQ(ToString(SignalingState::Stable), "Stable");
    EXPECT_STREQ(ToString(IceConnectionState::Connected), "Connected");
    EXPECT_STREQ(ToString(IceGatheringState::Complete), "Complete");
    EXPECT_STREQ(ToString(PeerConnectionState::Connected), "Connected");
    EXPECT_STREQ(ToString(LogLevel::Warning), "WARN");

    EXPECT_NE(GetVersionString(), nullptr);
    EXPECT_NE(std::string(GetVersionString()).size(), 0u);
    EXPECT_NE(GetLibWebRtcVersionString(), nullptr);
    EXPECT_NE(std::string(GetLibWebRtcVersionString()).size(), 0u);
}

}  // namespace
