#include <gtest/gtest.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#endif

#include "platform/windows/win_mft_enumeration.h"

#include <limits>

namespace {

TEST(WindowsMftTimingTest, ComputeSamplePtsUsesRealTimestampsAndClampsMonotonically) {
    using rocc::webrtc::internal::ComputeSamplePts100ns;
    using rocc::webrtc::internal::SamplePtsState;

    SamplePtsState state;
    // First real frame anchors at 0.
    EXPECT_EQ(ComputeSamplePts100ns(state, 100'000, 30), 0);
    // Exact delta * 10 (no synthetic drift).
    EXPECT_EQ(ComputeSamplePts100ns(state, 133'333, 30), 333'330);
    // Duplicate timestamp clamps forward by 1 frame duration (10'000'000 / 30 = 333'333).
    EXPECT_EQ(ComputeSamplePts100ns(state, 133'333, 30), 666'663);
    // Backwards timestamp also clamps forward monotonically.
    EXPECT_EQ(ComputeSamplePts100ns(state, 50'000, 30), 999'996);
    // fps == 0 clamps to 1 fps (10'000'000 100ns) without divide-by-zero.
    EXPECT_EQ(ComputeSamplePts100ns(state, 0, 0), 1'333'329);
    EXPECT_EQ(ComputeSamplePts100ns(state, 0, 0), 11'333'329);
}

TEST(WindowsMftTimingTest, ClampEncoderFpsHandlesEdgeValues) {
    using rocc::webrtc::internal::ClampEncoderFps;

    EXPECT_EQ(ClampEncoderFps(0.0), 1u);
    EXPECT_EQ(ClampEncoderFps(-5.0), 1u);
    EXPECT_EQ(ClampEncoderFps(0.2), 1u);
    EXPECT_EQ(ClampEncoderFps(29.6), 30u);
    EXPECT_EQ(ClampEncoderFps(std::numeric_limits<double>::quiet_NaN()), 1u);
}

#ifdef _WIN32

TEST(WindowsMftEnumerationTest, KeepsHardwareAndSoftwareCategoriesSeparate) {
    using rocc::webrtc::internal::BuildMftEnumerationPasses;

    const auto passes = BuildMftEnumerationPasses(/*prefer_hardware=*/true, /*hardware_only=*/false);
    ASSERT_EQ(passes.size(), 3u);

    EXPECT_TRUE((passes[0].flags & MFT_ENUM_FLAG_HARDWARE) != 0);
    EXPECT_FALSE((passes[0].flags & MFT_ENUM_FLAG_ASYNCMFT) != 0);
    EXPECT_TRUE(passes[0].is_hardware);

    EXPECT_TRUE((passes[1].flags & MFT_ENUM_FLAG_ASYNCMFT) != 0);
    EXPECT_TRUE((passes[1].flags & MFT_ENUM_FLAG_LOCALMFT) != 0);
    EXPECT_FALSE((passes[1].flags & MFT_ENUM_FLAG_HARDWARE) != 0);
    EXPECT_FALSE(passes[1].is_hardware);

    EXPECT_TRUE((passes[2].flags & MFT_ENUM_FLAG_SYNCMFT) != 0);
    EXPECT_TRUE((passes[2].flags & MFT_ENUM_FLAG_LOCALMFT) != 0);
    EXPECT_FALSE((passes[2].flags & MFT_ENUM_FLAG_HARDWARE) != 0);
    EXPECT_FALSE(passes[2].is_hardware);
}

TEST(WindowsMftEnumerationTest, RespectsHardwarePreferenceAndHardwareOnlyPolicy) {
    using rocc::webrtc::internal::BuildMftEnumerationPasses;

    const auto software_only = BuildMftEnumerationPasses(
        /*prefer_hardware=*/false, /*hardware_only=*/false);
    ASSERT_EQ(software_only.size(), 2u);
    for (const auto& pass : software_only) {
        EXPECT_FALSE(pass.is_hardware);
        EXPECT_FALSE((pass.flags & MFT_ENUM_FLAG_HARDWARE) != 0);
    }

    const auto hardware_only = BuildMftEnumerationPasses(
        /*prefer_hardware=*/true, /*hardware_only=*/true);
    ASSERT_EQ(hardware_only.size(), 1u);
    EXPECT_TRUE(hardware_only[0].is_hardware);
    EXPECT_TRUE((hardware_only[0].flags & MFT_ENUM_FLAG_HARDWARE) != 0);

    EXPECT_TRUE(BuildMftEnumerationPasses(
        /*prefer_hardware=*/false, /*hardware_only=*/true).empty());
}

#endif  // _WIN32

}  // namespace
