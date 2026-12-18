#include "rocc/webrtc/webrtc_version.h"

namespace rocc::webrtc {

const char* GetVersionString() noexcept {
    return "0.1.0";
}

const char* GetLibWebRtcVersionString() noexcept {
#if defined(_WIN32) || defined(__APPLE__)
    return "M161.8219.0.0";
#else
    return "M157.8103.4.0";
#endif
}

}  // namespace rocc::webrtc
