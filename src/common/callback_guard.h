#pragma once

#include <cstdio>
#include <exception>
#include <utility>

namespace rocc::webrtc::internal {

// Swallows exceptions thrown by user-supplied callbacks so they never unwind
// across C ABI or libwebrtc thread boundaries (which would call std::terminate).
// Intentionally avoids logging any callback payload or user data.
template <typename Fn>
inline void InvokeUserCallback(const char* site, Fn&& fn) noexcept {
    try {
        std::forward<Fn>(fn)();
    } catch (const std::exception& ex) {
        std::fprintf(stderr,
                     "[rocc-webrtc][ERROR] Unhandled exception in callback '%s': %s\n",
                     site ? site : "unknown",
                     ex.what() ? ex.what() : "");
    } catch (...) {
        std::fprintf(stderr,
                     "[rocc-webrtc][ERROR] Unhandled non-standard exception in callback '%s'\n",
                     site ? site : "unknown");
    }
}

}  // namespace rocc::webrtc::internal
