#pragma once

#ifdef _WIN32

#include <mfapi.h>

#include <vector>

namespace rocc::webrtc::internal {

struct MftEnumerationPass {
    UINT32 flags{0};
    bool is_hardware{false};
};

// Keep Media Foundation processing categories separate. In particular,
// MFT_ENUM_FLAG_ASYNCMFT identifies asynchronous software transforms; it must
// not be combined with MFT_ENUM_FLAG_HARDWARE when classifying candidates.
inline std::vector<MftEnumerationPass> BuildMftEnumerationPasses(
    bool prefer_hardware,
    bool hardware_only) {
    std::vector<MftEnumerationPass> passes;
    if (prefer_hardware) {
        passes.push_back({
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
            true,
        });
    }
    if (!hardware_only) {
        passes.push_back({
            MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            false,
        });
        passes.push_back({
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            false,
        });
    }
    return passes;
}

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
