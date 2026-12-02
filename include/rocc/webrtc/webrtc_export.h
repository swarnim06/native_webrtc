#pragma once

/**
 * @file webrtc_export.h
 * @brief Symbol visibility and DLL import/export macros for rocc-webrtc-sdk.
 */

#if defined(ROCC_WEBRTC_STATIC)
#  define ROCC_WEBRTC_API
#elif defined(_WIN32) || defined(__CYGWIN__)
#  if defined(ROCC_WEBRTC_EXPORTS)
#    define ROCC_WEBRTC_API __declspec(dllexport)
#  else
#    define ROCC_WEBRTC_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define ROCC_WEBRTC_API __attribute__((visibility("default")))
#else
#  define ROCC_WEBRTC_API
#endif
