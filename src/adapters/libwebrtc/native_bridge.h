#pragma once

#include <cstddef>

#if defined(ROCC_NATIVE_SHARED)
#  if defined(_WIN32) || defined(__CYGWIN__)
#    if defined(ROCC_NATIVE_EXPORTS)
#      define ROCC_NATIVE_API __declspec(dllexport)
#    else
#      define ROCC_NATIVE_API __declspec(dllimport)
#    endif
#  else
#    define ROCC_NATIVE_API __attribute__((visibility("default")))
#  endif
#else
#  define ROCC_NATIVE_API
#endif

namespace webrtc {
class PeerConnectionFactoryInterface;
class PeerConnectionInterface;
}  // namespace webrtc

namespace rocc::webrtc::internal {

struct RoccNativeFactory;
struct RoccNativePc;

struct NativeIceServerSpec {
    const char* const* urls{nullptr};
    size_t url_count{0};
    const char* username{nullptr};
    const char* credential{nullptr};
};

struct NativePcConfig {
    const NativeIceServerSpec* servers{nullptr};
    size_t server_count{0};
    int ice_transport_policy{0};
    int bundle_policy{1};
    int rtcp_mux_policy{1};
    int ice_candidate_pool_size{0};
};

struct NativePcCallbacks {
    void* user_data{nullptr};
    void (*on_signaling_state)(void* user_data, int state){nullptr};
    void (*on_ice_connection_state)(void* user_data, int state){nullptr};
    void (*on_ice_gathering_state)(void* user_data, int state){nullptr};
    void (*on_connection_state)(void* user_data, int state){nullptr};
    void (*on_ice_candidate)(void* user_data, const char* mid, int mline, const char* cand){nullptr};
    void (*on_renegotiation_needed)(void* user_data){nullptr};
    void (*on_track)(void* user_data, const char* track_id, const char* mid, int kind){nullptr};
    void (*on_dc_state)(void* user_data, const char* label, bool is_open){nullptr};
    void (*on_dc_message)(void* user_data, const char* label, const char* data, size_t len){nullptr};
};

using NativeSdpResultFn = void (*)(void* ctx,
                                   bool ok,
                                   int err_code,
                                   const char* err_msg,
                                   int sdp_type,
                                   const char* sdp);
using NativeCompletionFn = void (*)(void* ctx, int err_code, const char* err_msg);
using NativeLogFn = void (*)(void* ctx, int level, const char* msg);

ROCC_NATIVE_API RoccNativeFactory* NativeFactory_Create(bool enable_audio,
                                                        bool enable_video,
                                                        bool prefer_hw_codecs,
                                                        NativeLogFn log_fn,
                                                        void* log_ctx,
                                                        char* err_buf,
                                                        size_t err_cap);
ROCC_NATIVE_API void NativeFactory_Destroy(RoccNativeFactory* factory);
ROCC_NATIVE_API ::webrtc::PeerConnectionFactoryInterface* NativeFactory_Raw(
    RoccNativeFactory* factory);

ROCC_NATIVE_API RoccNativePc* NativePc_Create(RoccNativeFactory* factory,
                                              const NativePcConfig* config,
                                              const NativePcCallbacks* callbacks,
                                              int* out_err_code,
                                              char* err_buf,
                                              size_t err_cap);
ROCC_NATIVE_API void NativePc_Close(RoccNativePc* pc);
ROCC_NATIVE_API void NativePc_Destroy(RoccNativePc* pc);

ROCC_NATIVE_API void NativePc_CreateOffer(
    RoccNativePc* pc, bool ice_restart, NativeSdpResultFn cb, void* ctx);
ROCC_NATIVE_API void NativePc_CreateAnswer(
    RoccNativePc* pc, NativeSdpResultFn cb, void* ctx);
ROCC_NATIVE_API void NativePc_SetLocalDescription(RoccNativePc* pc,
                                                  int sdp_type,
                                                  const char* sdp,
                                                  NativeCompletionFn cb,
                                                  void* ctx);
ROCC_NATIVE_API void NativePc_SetRemoteDescription(RoccNativePc* pc,
                                                   int sdp_type,
                                                   const char* sdp,
                                                   NativeCompletionFn cb,
                                                   void* ctx);

ROCC_NATIVE_API int NativePc_AddIceCandidate(RoccNativePc* pc,
                                             const char* mid,
                                             int mline,
                                             const char* cand,
                                             char* err_buf,
                                             size_t err_cap);
ROCC_NATIVE_API int NativePc_RestartIce(RoccNativePc* pc, char* err_buf, size_t err_cap);
ROCC_NATIVE_API int NativePc_CreateDataChannel(RoccNativePc* pc,
                                               const char* label,
                                               bool ordered,
                                               char* err_buf,
                                               size_t err_cap);
ROCC_NATIVE_API int NativePc_SendData(RoccNativePc* pc,
                                      const char* label,
                                      const char* data,
                                      size_t len,
                                      char* err_buf,
                                      size_t err_cap);
ROCC_NATIVE_API ::webrtc::PeerConnectionInterface* NativePc_Raw(RoccNativePc* pc);

}  // namespace rocc::webrtc::internal
