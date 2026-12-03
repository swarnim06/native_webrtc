#pragma once

// Align macOS Clang libc++ ABI with Chromium/WebRTC's custom libc++ (__Cr + trivial_abi)
#if defined(__APPLE__) && defined(__has_include)
#  if __has_include(<__config_site>)
#    include <__config_site>
#    undef _LIBCPP_ABI_NAMESPACE
#    define _LIBCPP_ABI_NAMESPACE __Cr
#    define _LIBCPP_ABI_ENABLE_UNIQUE_PTR_TRIVIAL_ABI 1
#  endif
#endif

#include <cstddef>
#include <vector>

#if defined(__APPLE__) && defined(__has_include)
namespace webrtc_compat {

// Chromium's libc++ uses size-based vector layout (_LIBCPP_ABI_VECTOR_LAYOUT_SIZE_BASED):
//   Offset 0:  T* begin
//   Offset 8:  size_t size
//   Offset 16: size_t capacity
// Apple's system libc++ uses pointer-based vector layout:
//   Offset 0:  T* begin
//   Offset 8:  T* end
//   Offset 16: T* cap
//
// These bridge helpers adapt vector memory in-place when passing across the ABI boundary.

template <typename T>
inline void ConvertToChromiumVector(std::vector<T>& vec) {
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
    size_t n = static_cast<size_t>(a->end - a->begin);
    size_t c = static_cast<size_t>(a->cap - a->begin);
    
    auto* cr = reinterpret_cast<ChromiumLayout*>(&vec);
    cr->size = n;
    cr->cap = c;
}

template <typename T>
inline void RevertToAppleVector(std::vector<T>& vec) {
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
    size_t n = cr->size;
    size_t c = cr->cap;

    auto* a = reinterpret_cast<AppleLayout*>(&vec);
    a->end = b + n;
    a->cap = b + c;
}

} // namespace webrtc_compat

#endif

namespace webrtc_compat {

template <typename T>
inline void ToChromiumVector(std::vector<T>& vec) {
#ifdef __APPLE__
    ConvertToChromiumVector(vec);
#else
    (void)vec;
#endif
}

template <typename T>
inline void ToAppleVector(std::vector<T>& vec) {
#ifdef __APPLE__
    RevertToAppleVector(vec);
#else
    (void)vec;
#endif
}

} // namespace webrtc_compat

