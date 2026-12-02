#pragma once

// Internal Chromium/libwebrtc libc++ ABI bridge for macOS builds.
// Never include this header from public SDK headers under include/rocc/webrtc/.
#if defined(__APPLE__) && defined(__has_include)
#  if __has_include(<__config_site>)
#    include <__config_site>
#    undef _LIBCPP_ABI_NAMESPACE
#    define _LIBCPP_ABI_NAMESPACE __Cr
#    define _LIBCPP_ABI_ENABLE_UNIQUE_PTR_TRIVIAL_ABI 1
#  endif

#include <cstddef>
#include <vector>

namespace rocc::webrtc::internal {

template <typename T>
inline void ToChromiumVector(std::vector<T>& vec) {
    struct AppleLayout {
        T* begin;
        T* end;
        T* cap;
    };
    struct ChromiumLayout {
        T* begin;
        size_t size;
        size_t cap;
    };
    auto* a = reinterpret_cast<AppleLayout*>(&vec);
    const size_t n = static_cast<size_t>(a->end - a->begin);
    const size_t c = static_cast<size_t>(a->cap - a->begin);
    auto* cr = reinterpret_cast<ChromiumLayout*>(&vec);
    cr->size = n;
    cr->cap = c;
}

template <typename T>
inline void ToAppleVector(std::vector<T>& vec) {
    struct AppleLayout {
        T* begin;
        T* end;
        T* cap;
    };
    struct ChromiumLayout {
        T* begin;
        size_t size;
        size_t cap;
    };
    auto* cr = reinterpret_cast<ChromiumLayout*>(&vec);
    T* b = cr->begin;
    const size_t n = cr->size;
    const size_t c = cr->cap;
    auto* a = reinterpret_cast<AppleLayout*>(&vec);
    a->end = b + n;
    a->cap = b + c;
}

}  // namespace rocc::webrtc::internal

#else

#include <vector>

namespace rocc::webrtc::internal {

template <typename T>
inline void ToChromiumVector(std::vector<T>&) {}

template <typename T>
inline void ToAppleVector(std::vector<T>&) {}

}  // namespace rocc::webrtc::internal

#endif
