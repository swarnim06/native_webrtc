#include <gtest/gtest.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>

#include "platform/windows/win_mft_enumeration.h"

namespace {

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

}  // namespace

#endif  // _WIN32
