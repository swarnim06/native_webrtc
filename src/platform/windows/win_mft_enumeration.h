#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#ifdef _WIN32
#include <mfapi.h>
#endif

namespace rocc::webrtc::internal {

struct SamplePtsState {
    int64_t next_pts_100ns{0};
    int64_t last_pts_100ns{-1};
    int64_t base_frame_timestamp_us{-1};
};

inline uint32_t ClampEncoderFps(double fps) noexcept {
    if (!(fps > 0.0) || !std::isfinite(fps)) return 1u;
    const double rounded = std::round(fps);
    if (rounded < 1.0) return 1u;
    if (rounded > static_cast<double>((std::numeric_limits<uint32_t>::max)())) {
        return (std::numeric_limits<uint32_t>::max)();
    }
    return static_cast<uint32_t>(rounded);
}

// Converts frame.timestamp_us() into monotonic Media Foundation 100ns sample PTS.
// Falls back to synthetic pacing when timestamps are non-positive, and clamps
// duplicate or backwards timestamps so MF encoders never receive non-monotonic PTS.
inline int64_t ComputeSamplePts100ns(SamplePtsState& state,
                                     int64_t frame_timestamp_us,
                                     uint32_t fps) noexcept {
    const int64_t safe_fps = static_cast<int64_t>((std::max)(uint32_t{1}, fps));
    const int64_t dur_100ns = 10'000'000LL / safe_fps;
    int64_t candidate_100ns = state.next_pts_100ns;
    if (frame_timestamp_us > 0) {
        if (state.base_frame_timestamp_us < 0) {
            state.base_frame_timestamp_us = frame_timestamp_us;
        }
        const int64_t delta_us = frame_timestamp_us - state.base_frame_timestamp_us;
        if (delta_us >= 0 && delta_us <= (std::numeric_limits<int64_t>::max)() / 10LL) {
            candidate_100ns = delta_us * 10LL;
        }
    }
    if (state.last_pts_100ns >= 0 && candidate_100ns <= state.last_pts_100ns) {
        candidate_100ns = state.last_pts_100ns + dur_100ns;
    }
    state.last_pts_100ns = candidate_100ns;
    state.next_pts_100ns = candidate_100ns + dur_100ns;
    return candidate_100ns;
}

#ifdef _WIN32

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

#endif  // _WIN32

}  // namespace rocc::webrtc::internal
