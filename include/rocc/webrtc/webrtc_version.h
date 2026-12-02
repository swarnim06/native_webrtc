#pragma once

/**
 * @file webrtc_version.h
 * @brief Version constants and version query for rocc-webrtc-sdk.
 */

#include "rocc/webrtc/webrtc_export.h"

namespace rocc::webrtc {

inline constexpr int kVersionMajor = 0;
inline constexpr int kVersionMinor = 1;
inline constexpr int kVersionPatch = 0;

/**
 * @brief Returns the semantic SDK version string (e.g. "0.1.0").
 */
ROCC_WEBRTC_API const char* GetVersionString() noexcept;

/**
 * @brief Returns the pinned upstream libwebrtc milestone string (e.g. "M155.8059.1.0").
 */
ROCC_WEBRTC_API const char* GetLibWebRtcVersionString() noexcept;

}  // namespace rocc::webrtc
