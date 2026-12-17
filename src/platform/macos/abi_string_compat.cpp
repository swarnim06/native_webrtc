#if defined(__APPLE__)

#include <string>

// Prebuilt libwebrtc.a on macOS compiles with Chromium's libc++ (__Cr) unstable ABI
// rather than exporting Apple libc++ V1 std::__Cr::basic_string<char> extern-template
// members. Under -O0 (Debug) or sanitizers (ASan/UBSan), AppleClang emits calls to
// these extern-template declarations instead of inlining them. Instantiate the
// full std::__Cr::basic_string<char> ABI surface locally in this adapter TU.
namespace std {
inline namespace __Cr {

#define ROCC_DEFINE_STRING_EXTERN(...) template __VA_ARGS__;
_LIBCPP_STRING_V1_EXTERN_TEMPLATE_LIST(ROCC_DEFINE_STRING_EXTERN, char)
#undef ROCC_DEFINE_STRING_EXTERN

template _LIBCPP_EXPORTED_FROM_ABI string operator+
    <char, char_traits<char>, allocator<char>>(char const*, string const&);

}  // namespace __Cr
}  // namespace std

#endif
