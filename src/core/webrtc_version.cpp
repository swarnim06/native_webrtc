#include "rocc/webrtc/webrtc_version.h"

namespace rocc::webrtc {

const char* GetVersionString() noexcept {
    return "0.1.0";
}

const char* GetLibWebRtcVersionString() noexcept {
#ifdef _WIN32
    return "M155.8059.1.0";
#else
    return "M157.8103.4.0";
#endif
}

}  // namespace rocc::webrtc
