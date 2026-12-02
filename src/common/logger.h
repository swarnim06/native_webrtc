#pragma once

#include "rocc/webrtc/webrtc_config.h"
#include "rocc/webrtc/webrtc_types.h"

#include <mutex>
#include <string>

namespace rocc::webrtc::internal {

class SdkLogger {
public:
    explicit SdkLogger(LogConfig config);

    void Log(LogLevel level, const std::string& message) const;

private:
    LogLevel min_level_;
    mutable std::mutex mutex_;
    LogSink sink_;
};

}  // namespace rocc::webrtc::internal
