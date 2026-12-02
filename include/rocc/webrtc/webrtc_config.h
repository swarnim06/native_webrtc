#pragma once

/**
 * @file webrtc_config.h
 * @brief Top-level SDK initialization configuration.
 */

#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

namespace rocc::webrtc {

struct ROCC_WEBRTC_API LogConfig {
    LogLevel min_level{LogLevel::Info};
    LogSink sink;
};

struct ROCC_WEBRTC_API WebRtcClientConfig {
    LogConfig log;
    bool enable_audio{true};
    bool enable_video{true};
    bool prefer_hardware_codecs{true};
};

}  // namespace rocc::webrtc
