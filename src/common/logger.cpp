#include "common/logger.h"

#include <iostream>
#include <utility>

namespace rocc::webrtc::internal {

SdkLogger::SdkLogger(LogConfig config)
    : min_level_(config.min_level), sink_(std::move(config.sink)) {}

void SdkLogger::Log(LogLevel level, const std::string& message) const {
    if (min_level_ == LogLevel::None || static_cast<int>(level) < static_cast<int>(min_level_)) {
        return;
    }

    LogSink sink_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink_copy = sink_;
    }

    if (sink_copy) {
        sink_copy(level, message);
        return;
    }

    auto& stream = (level >= LogLevel::Warning) ? std::cerr : std::cout;
    std::lock_guard<std::mutex> lock(mutex_);
    stream << "[rocc-webrtc][" << ToString(level) << "] " << message << '\n';
}

}  // namespace rocc::webrtc::internal
