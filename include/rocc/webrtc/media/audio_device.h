#pragma once

/**
 * @file audio_device.h
 * @brief Audio input (microphone) and output (speaker) device descriptors.
 */

#include <string>

namespace rocc::webrtc {

enum class AudioDeviceKind {
    Microphone,
    Speaker
};

struct AudioDeviceInfo {
    AudioDeviceKind kind{AudioDeviceKind::Microphone};
    int index{-1};
    std::string id;
    std::string name;
    bool is_default{false};
};

}  // namespace rocc::webrtc
