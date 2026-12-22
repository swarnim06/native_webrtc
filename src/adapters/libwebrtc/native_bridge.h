#pragma once

#include <cstddef>
#include <cstdint>

namespace webrtc {
class AudioSourceInterface;
class AudioTrackInterface;
class MediaStreamTrackInterface;
class PeerConnectionFactoryInterface;
class PeerConnectionInterface;
class RtpReceiverInterface;
class RtpSenderInterface;
class RtpTransceiverInterface;
class VideoTrackInterface;
class VideoTrackSourceInterface;
}  // namespace webrtc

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

namespace rocc::webrtc::internal {

struct RoccNativeFactory;
struct RoccNativePc;
struct RoccNativeDataChannel;
struct RoccNativeVideoSource;
struct RoccNativeAudioSource;
struct RoccNativeTrack;
struct RoccNativeSender;
struct RoccNativeReceiver;
struct RoccNativeTransceiver;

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
    int continual_gathering_policy{0};
    int ice_connection_receiving_timeout_ms{-1};
    int ice_backup_candidate_pair_ping_interval_ms{-1};
    int ice_check_min_interval_ms{-1};
    bool disable_ipv6_on_wifi{false};
};

struct NativeEncodingSpec {
    int max_bitrate_bps{0};
    int min_bitrate_bps{0};
    double max_framerate{0.0};
    double scale_resolution_down_by{0.0};
    bool active{true};
};

struct NativeTransceiverInitSpec {
    int direction{0};
    const char* const* stream_ids{nullptr};
    size_t stream_id_count{0};
    const NativeEncodingSpec* encodings{nullptr};
    size_t encoding_count{0};
};

struct NativeStatsSummary {
    uint64_t bytes_sent{0};
    uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    const char* quality_limitation_reason{nullptr};
    const char* encoder_implementation{nullptr};
    bool is_hardware_encoder{false};
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    uint64_t packets_lost{0};
    uint64_t audio_bytes_sent{0};
    uint64_t audio_packets_sent{0};
    uint64_t audio_bytes_received{0};
    uint64_t audio_packets_received{0};
};

using NativeStatsSummaryFn = void (*)(void* ctx, const NativeStatsSummary* stats);

struct NativeOutboundVideoStats {
    const char* track_id{nullptr};
    const char* mid{nullptr};
    uint32_t ssrc{0};
    uint64_t bytes_sent{0};
    uint64_t packets_sent{0};
    uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    const char* encoder_implementation{nullptr};
    bool is_hardware_encoder{false};
    const char* codec_name{nullptr};
    const char* quality_limitation_reason{nullptr};
    uint64_t packets_lost{0};
    double target_bitrate_bps{0.0};
    double total_encode_time_sec{0.0};
};

struct NativeInboundVideoStats {
    const char* track_id{nullptr};
    const char* mid{nullptr};
    uint32_t ssrc{0};
    uint64_t bytes_received{0};
    uint64_t packets_received{0};
    uint64_t packets_lost{0};
    uint32_t frames_decoded{0};
    uint32_t frames_dropped{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    double jitter_ms{0.0};
    uint32_t freeze_count{0};
    double total_freezes_duration_sec{0.0};
    const char* decoder_implementation{nullptr};
    const char* codec_name{nullptr};
    double total_decode_time_sec{0.0};
};

struct NativeDataChannelStatsEntry {
    const char* label{nullptr};
    int id{-1};
    int state{0};
    uint64_t messages_sent{0};
    uint64_t bytes_sent{0};
    uint64_t messages_received{0};
    uint64_t bytes_received{0};
};

struct NativeDiagnosticsSnapshot {
    int64_t timestamp_us{0};
    const NativeOutboundVideoStats* outbound_video{nullptr};
    size_t outbound_video_count{0};
    const NativeInboundVideoStats* inbound_video{nullptr};
    size_t inbound_video_count{0};
    uint64_t audio_bytes_sent{0};
    uint64_t audio_packets_sent{0};
    uint64_t audio_bytes_received{0};
    uint64_t audio_packets_received{0};
    uint64_t audio_packets_lost{0};
    double audio_jitter_ms{0.0};
    double input_audio_level{0.0};
    double output_audio_level{0.0};
    int local_candidate_type{0};
    int remote_candidate_type{0};
    const char* local_protocol{nullptr};
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    uint64_t total_bytes_sent{0};
    uint64_t total_bytes_received{0};
    const NativeDataChannelStatsEntry* data_channels{nullptr};
    size_t data_channel_count{0};
};

using NativeDiagnosticsFn = void (*)(void* ctx, const NativeDiagnosticsSnapshot* snapshot);

using NativeCodecCapabilityFn = void (*)(void* ctx,
                                         const char* name,
                                         const char* mime_type,
                                         int clock_rate,
                                         int channels,
                                         const char* sdp_fmtp_line);

struct NativeDcCallbacks {
    void* user_data{nullptr};
    void (*release_user_data)(void* user_data){nullptr};
    void (*on_state_change)(void* user_data, int state){nullptr};
    void (*on_message)(void* user_data, const uint8_t* data, size_t len, bool binary){nullptr};
    void (*on_buffered_amount_change)(void* user_data, uint64_t previous_amount){nullptr};
};

struct NativeAudioDeviceItem {
    int kind{0}; // 0 = Microphone, 1 = Speaker
    int index{-1};
    const char* id{nullptr};
    const char* name{nullptr};
    bool is_default{false};
};

using NativeAudioDeviceFn = void (*)(void* ctx, const NativeAudioDeviceItem* item);

struct NativePcCallbacks {
    void* user_data{nullptr};
    void (*release_user_data)(void* user_data){nullptr};
    void (*on_signaling_state)(void* user_data, int state){nullptr};
    void (*on_ice_connection_state)(void* user_data, int state){nullptr};
    void (*on_ice_gathering_state)(void* user_data, int state){nullptr};
    void (*on_connection_state)(void* user_data, int state){nullptr};
    void (*on_ice_candidate)(void* user_data, const char* mid, int mline, const char* cand){nullptr};
    void (*on_ice_candidate_error)(void* user_data,
                                   const char* address,
                                   int port,
                                   const char* url,
                                   int error_code,
                                   const char* error_text){nullptr};
    void (*on_renegotiation_needed)(void* user_data){nullptr};
    void (*on_track)(void* user_data,
                     const char* track_id,
                     const char* mid,
                     int kind,
                     RoccNativeTrack* track,
                     RoccNativeReceiver* receiver,
                     RoccNativeTransceiver* transceiver){nullptr};
    void (*on_remove_track)(void* user_data, RoccNativeReceiver* receiver){nullptr};
    void (*on_data_channel)(void* user_data, RoccNativeDataChannel* channel){nullptr};
    void (*on_dc_state)(void* user_data, const char* label, bool is_open){nullptr};
    void (*on_dc_message)(void* user_data, const char* label, const char* data, size_t len){nullptr};
    void (*on_dc_data)(void* user_data,
                       int channel_id,
                       const char* label,
                       const uint8_t* data,
                       size_t len,
                       bool binary){nullptr};
    void (*on_dc_buffered_amount)(void* user_data,
                                  int channel_id,
                                  const char* label,
                                  uint64_t previous_amount){nullptr};
};

using NativeSdpResultFn = void (*)(void* ctx,
                                   bool ok,
                                   int err_code,
                                   const char* err_msg,
                                   int sdp_type,
                                   const char* sdp);
using NativeCompletionFn = void (*)(void* ctx, int err_code, const char* err_msg);
using NativeLogFn = void (*)(void* ctx, int level, const char* msg);
using NativeStringItemFn = void (*)(void* ctx, const char* item);
using NativeVideoFrameFn = void (*)(void* ctx,
                                    int pixel_format,
                                    int width,
                                    int height,
                                    int rotation_deg,
                                    int64_t timestamp_us,
                                    const uint8_t* y,
                                    int sy,
                                    const uint8_t* u,
                                    int su,
                                    const uint8_t* v,
                                    int sv);
using NativeAudioDataFn = void (*)(void* ctx,
                                   const int16_t* pcm16,
                                   int sample_rate_hz,
                                   size_t channels,
                                   size_t frames_per_channel);

// Factory & PeerConnection
ROCC_NATIVE_API RoccNativeFactory* NativeFactory_Create(bool enable_audio,
                                                        bool enable_video,
                                                        bool prefer_hw_codecs,
                                                        NativeLogFn log_fn,
                                                        void* log_ctx,
                                                        char* err_buf,
                                                        size_t err_cap);
ROCC_NATIVE_API void NativeFactory_Destroy(RoccNativeFactory* factory);
ROCC_NATIVE_API bool NativeFactory_IsOnLibWebRtcThread(RoccNativeFactory* factory);
ROCC_NATIVE_API ::webrtc::PeerConnectionFactoryInterface* NativeFactory_Raw(
    RoccNativeFactory* factory);
ROCC_NATIVE_API int NativeFactory_ListAudioDevices(RoccNativeFactory* factory,
                                                   int kind,
                                                   NativeAudioDeviceFn cb,
                                                   void* ctx,
                                                   char* err_buf,
                                                   size_t err_cap);
ROCC_NATIVE_API int NativeFactory_SetAudioInputDevice(RoccNativeFactory* factory,
                                                      const char* device_id_or_index,
                                                      char* err_buf,
                                                      size_t err_cap);
ROCC_NATIVE_API int NativeFactory_SetAudioOutputDevice(RoccNativeFactory* factory,
                                                       const char* device_id_or_index,
                                                       char* err_buf,
                                                       size_t err_cap);
ROCC_NATIVE_API int NativeFactory_SetExternalAudioInput(RoccNativeFactory* factory,
                                                        bool external_only,
                                                        char* err_buf,
                                                        size_t err_cap);
ROCC_NATIVE_API int NativeFactory_GetRtpCapabilities(RoccNativeFactory* factory,
                                                     bool sender,
                                                     int kind,
                                                     NativeCodecCapabilityFn cb,
                                                     void* ctx,
                                                     char* err_buf,
                                                     size_t err_cap);
ROCC_NATIVE_API int NativeFactory_GetHardwareCodecSupport(RoccNativeFactory* factory,
                                                          bool* h264_enc,
                                                          bool* h264_dec,
                                                          bool* h265_enc,
                                                          bool* h265_dec,
                                                          bool* av1_enc,
                                                          bool* av1_dec,
                                                          NativeStringItemFn adapter_cb,
                                                          void* adapter_ctx,
                                                          char* err_buf,
                                                          size_t err_cap);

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
ROCC_NATIVE_API int NativePc_SetConfiguration(RoccNativePc* pc,
                                            const NativePcConfig* config,
                                            char* err_buf,
                                            size_t err_cap);
ROCC_NATIVE_API RoccNativeDataChannel* NativePc_OpenDataChannel(RoccNativePc* pc,
                                                                const char* label,
                                                                bool ordered,
                                                                bool negotiated,
                                                                int id,
                                                                int max_retransmits,
                                                                bool has_max_retransmits,
                                                                int max_packet_life_time_ms,
                                                                bool has_max_packet_life_time,
                                                                const char* protocol,
                                                                int* out_err_code,
                                                                char* err_buf,
                                                                size_t err_cap);
ROCC_NATIVE_API int NativePc_CreateDataChannelWithConfig(RoccNativePc* pc,
                                                         const char* label,
                                                         bool ordered,
                                                         bool negotiated,
                                                         int id,
                                                         char* err_buf,
                                                         size_t err_cap);
ROCC_NATIVE_API void NativePc_ForEachDataChannel(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeDataChannel*), void* ctx);
ROCC_NATIVE_API int NativePc_CloseDataChannel(
    RoccNativePc* pc, const char* label, char* err_buf, size_t err_cap);
ROCC_NATIVE_API int NativePc_SendData(RoccNativePc* pc,
                                      const char* label,
                                      const char* data,
                                      size_t len,
                                      bool binary,
                                      char* err_buf,
                                      size_t err_cap);
ROCC_NATIVE_API int64_t NativePc_DataChannelBufferedAmount(RoccNativePc* pc, const char* label);
ROCC_NATIVE_API void NativePc_GetStatsSummary(RoccNativePc* pc,
                                              NativeStatsSummaryFn cb,
                                              void* ctx);
ROCC_NATIVE_API void NativePc_GetDiagnostics(RoccNativePc* pc,
                                             NativeDiagnosticsFn cb,
                                             void* ctx);
ROCC_NATIVE_API ::webrtc::PeerConnectionInterface* NativePc_Raw(RoccNativePc* pc);

// DataChannel
ROCC_NATIVE_API void NativeDataChannel_Destroy(RoccNativeDataChannel* dc);
ROCC_NATIVE_API void NativeDataChannel_SetCallbacks(RoccNativeDataChannel* dc,
                                                  const NativeDcCallbacks* callbacks);
ROCC_NATIVE_API void NativeDataChannel_Label(
    RoccNativeDataChannel* dc, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeDataChannel_Id(RoccNativeDataChannel* dc);
ROCC_NATIVE_API bool NativeDataChannel_Ordered(RoccNativeDataChannel* dc);
ROCC_NATIVE_API bool NativeDataChannel_Negotiated(RoccNativeDataChannel* dc);
ROCC_NATIVE_API void NativeDataChannel_Protocol(
    RoccNativeDataChannel* dc, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeDataChannel_State(RoccNativeDataChannel* dc);
ROCC_NATIVE_API uint64_t NativeDataChannel_BufferedAmount(RoccNativeDataChannel* dc);
ROCC_NATIVE_API int NativeDataChannel_Send(RoccNativeDataChannel* dc,
                                           const uint8_t* data,
                                           size_t len,
                                           bool binary,
                                           char* err_buf,
                                           size_t err_cap);
ROCC_NATIVE_API void NativeDataChannel_Close(RoccNativeDataChannel* dc);

// Media Sources & Tracks
ROCC_NATIVE_API RoccNativeVideoSource* NativeVideoSource_Create(
    RoccNativeFactory* factory, bool is_screencast, bool needs_denoising, char* err_buf, size_t err_cap);
ROCC_NATIVE_API void NativeVideoSource_Destroy(RoccNativeVideoSource* src);
ROCC_NATIVE_API int NativeVideoSource_PushFrame(RoccNativeVideoSource* src,
                                                int width,
                                                int height,
                                                int pixel_format,
                                                int rotation_deg,
                                                int64_t timestamp_us,
                                                const uint8_t* data,
                                                size_t data_size,
                                                int stride_y,
                                                int stride_u,
                                                int stride_v,
                                                char* err_buf,
                                                size_t err_cap);
ROCC_NATIVE_API int NativeVideoSource_PushView(RoccNativeVideoSource* src,
                                               int width,
                                               int height,
                                               int pixel_format,
                                               int rotation_deg,
                                               int64_t timestamp_us,
                                               const uint8_t* plane_y,
                                               const uint8_t* plane_u,
                                               const uint8_t* plane_v,
                                               int stride_y,
                                               int stride_u,
                                               int stride_v,
                                               size_t total_bytes_hint,
                                               void* retain_token,
                                               void* (*retain_fn)(void*),
                                               void (*release_fn)(void*),
                                               char* err_buf,
                                               size_t err_cap);
ROCC_NATIVE_API int NativeVideoSource_PushNative(RoccNativeVideoSource* src,
                                                 int width,
                                                 int height,
                                                 int pixel_format,
                                                 int rotation_deg,
                                                 int64_t timestamp_us,
                                                 int native_type,
                                                 void* native_handle,
                                                 void* native_aux_handle,
                                                 void* retain_token,
                                                 void* (*retain_fn)(void*),
                                                 void (*release_fn)(void*),
                                                 char* err_buf,
                                                 size_t err_cap);
ROCC_NATIVE_API uint64_t NativeVideoSource_DeliveredFrames(RoccNativeVideoSource* src);
ROCC_NATIVE_API uint64_t NativeVideoSource_DroppedFrames(RoccNativeVideoSource* src);
ROCC_NATIVE_API ::webrtc::VideoTrackSourceInterface* NativeVideoSource_Raw(
    RoccNativeVideoSource* src);

ROCC_NATIVE_API RoccNativeAudioSource* NativeAudioSource_Create(
    RoccNativeFactory* factory,
    bool echo_cancellation,
    bool auto_gain_control,
    bool noise_suppression,
    bool highpass_filter,
    int input_mode,
    char* err_buf,
    size_t err_cap);
ROCC_NATIVE_API void NativeAudioSource_Destroy(RoccNativeAudioSource* src);
ROCC_NATIVE_API int NativeAudioSource_PushPcm16(RoccNativeAudioSource* src,
                                                const int16_t* samples,
                                                int sample_rate_hz,
                                                size_t channels,
                                                size_t frames_per_channel,
                                                char* err_buf,
                                                size_t err_cap);
ROCC_NATIVE_API int NativeAudioSource_SetVolume(RoccNativeAudioSource* src,
                                                double volume,
                                                char* err_buf,
                                                size_t err_cap);
ROCC_NATIVE_API double NativeAudioSource_Volume(RoccNativeAudioSource* src);
ROCC_NATIVE_API uint64_t NativeAudioSource_DeliveredSamples(RoccNativeAudioSource* src);
ROCC_NATIVE_API ::webrtc::AudioSourceInterface* NativeAudioSource_Raw(
    RoccNativeAudioSource* src);

ROCC_NATIVE_API RoccNativeTrack* NativeTrack_CreateVideo(RoccNativeFactory* factory,
                                                         const char* track_id,
                                                         RoccNativeVideoSource* source,
                                                         char* err_buf,
                                                         size_t err_cap);
ROCC_NATIVE_API RoccNativeTrack* NativeTrack_CreateAudio(RoccNativeFactory* factory,
                                                         const char* track_id,
                                                         RoccNativeAudioSource* source,
                                                         char* err_buf,
                                                         size_t err_cap);
ROCC_NATIVE_API void NativeTrack_Destroy(RoccNativeTrack* track);
ROCC_NATIVE_API int NativeTrack_Kind(RoccNativeTrack* track);
ROCC_NATIVE_API void NativeTrack_Id(RoccNativeTrack* track, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API bool NativeTrack_IsEnabled(RoccNativeTrack* track);
ROCC_NATIVE_API int NativeTrack_SetEnabled(
    RoccNativeTrack* track, bool enabled, char* err_buf, size_t err_cap);
ROCC_NATIVE_API int NativeTrack_State(RoccNativeTrack* track);
ROCC_NATIVE_API int NativeTrack_GetContentHint(RoccNativeTrack* track);
ROCC_NATIVE_API int NativeTrack_SetContentHint(
    RoccNativeTrack* track, int hint, char* err_buf, size_t err_cap);
ROCC_NATIVE_API void NativeTrack_SetVideoSink(
    RoccNativeTrack* track, NativeVideoFrameFn cb, void* ctx);
ROCC_NATIVE_API void NativeTrack_SetAudioSink(
    RoccNativeTrack* track, NativeAudioDataFn cb, void* ctx);
ROCC_NATIVE_API ::webrtc::MediaStreamTrackInterface* NativeTrack_Raw(RoccNativeTrack* track);
ROCC_NATIVE_API ::webrtc::VideoTrackInterface* NativeTrack_RawVideo(RoccNativeTrack* track);
ROCC_NATIVE_API ::webrtc::AudioTrackInterface* NativeTrack_RawAudio(RoccNativeTrack* track);

// PeerConnection Media & RTP
ROCC_NATIVE_API RoccNativeSender* NativePc_AddTrack(RoccNativePc* pc,
                                                    RoccNativeTrack* track,
                                                    const char* const* stream_ids,
                                                    size_t stream_id_count,
                                                    int* out_err_code,
                                                    char* err_buf,
                                                    size_t err_cap);
ROCC_NATIVE_API int NativePc_RemoveTrack(
    RoccNativePc* pc, RoccNativeSender* sender, char* err_buf, size_t err_cap);
ROCC_NATIVE_API RoccNativeTransceiver* NativePc_AddTransceiverByKind(
    RoccNativePc* pc,
    int kind,
    const NativeTransceiverInitSpec* init,
    int* out_err_code,
    char* err_buf,
    size_t err_cap);
ROCC_NATIVE_API RoccNativeTransceiver* NativePc_AddTransceiverByTrack(
    RoccNativePc* pc,
    RoccNativeTrack* track,
    const NativeTransceiverInitSpec* init,
    int* out_err_code,
    char* err_buf,
    size_t err_cap);
ROCC_NATIVE_API void NativePc_ForEachSender(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeSender*), void* ctx);
ROCC_NATIVE_API void NativePc_ForEachReceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeReceiver*), void* ctx);
ROCC_NATIVE_API void NativePc_ForEachTransceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeTransceiver*), void* ctx);

// RtpSender
ROCC_NATIVE_API void NativeSender_Destroy(RoccNativeSender* sender);
ROCC_NATIVE_API void NativeSender_Id(RoccNativeSender* sender, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeSender_Kind(RoccNativeSender* sender);
ROCC_NATIVE_API uint32_t NativeSender_Ssrc(RoccNativeSender* sender);
ROCC_NATIVE_API RoccNativeTrack* NativeSender_Track(RoccNativeSender* sender);
ROCC_NATIVE_API int NativeSender_SetTrack(
    RoccNativeSender* sender, RoccNativeTrack* track, char* err_buf, size_t err_cap);
ROCC_NATIVE_API void NativeSender_ForEachStreamId(
    RoccNativeSender* sender, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeSender_SetEncodingConfig(RoccNativeSender* sender,
                                                   const NativeEncodingSpec* encoding,
                                                   int degradation_pref,
                                                   char* err_buf,
                                                   size_t err_cap);
ROCC_NATIVE_API ::webrtc::RtpSenderInterface* NativeSender_Raw(RoccNativeSender* sender);

// RtpReceiver
ROCC_NATIVE_API void NativeReceiver_Destroy(RoccNativeReceiver* receiver);
ROCC_NATIVE_API void NativeReceiver_Id(
    RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeReceiver_Kind(RoccNativeReceiver* receiver);
ROCC_NATIVE_API RoccNativeTrack* NativeReceiver_Track(RoccNativeReceiver* receiver);
ROCC_NATIVE_API void NativeReceiver_ForEachStreamId(
    RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API ::webrtc::RtpReceiverInterface* NativeReceiver_Raw(RoccNativeReceiver* receiver);

// RtpTransceiver
ROCC_NATIVE_API void NativeTransceiver_Destroy(RoccNativeTransceiver* tx);
ROCC_NATIVE_API bool NativeTransceiver_Mid(
    RoccNativeTransceiver* tx, NativeStringItemFn cb, void* ctx);
ROCC_NATIVE_API int NativeTransceiver_Kind(RoccNativeTransceiver* tx);
ROCC_NATIVE_API int NativeTransceiver_Direction(RoccNativeTransceiver* tx);
ROCC_NATIVE_API int NativeTransceiver_SetDirection(
    RoccNativeTransceiver* tx, int direction, char* err_buf, size_t err_cap);
ROCC_NATIVE_API bool NativeTransceiver_CurrentDirection(
    RoccNativeTransceiver* tx, int* out_direction);
ROCC_NATIVE_API bool NativeTransceiver_IsStopped(RoccNativeTransceiver* tx);
ROCC_NATIVE_API int NativeTransceiver_Stop(
    RoccNativeTransceiver* tx, char* err_buf, size_t err_cap);
ROCC_NATIVE_API RoccNativeSender* NativeTransceiver_Sender(RoccNativeTransceiver* tx);
ROCC_NATIVE_API RoccNativeReceiver* NativeTransceiver_Receiver(RoccNativeTransceiver* tx);
ROCC_NATIVE_API int NativeTransceiver_SetCodecPreferences(RoccNativeTransceiver* tx,
                                                          const char* const* codec_names,
                                                          size_t count,
                                                          char* err_buf,
                                                          size_t err_cap);
ROCC_NATIVE_API ::webrtc::RtpTransceiverInterface* NativeTransceiver_Raw(
    RoccNativeTransceiver* tx);

// VideoFrame conversion (SIMD via libyuv) & native GPU surface inspection
ROCC_NATIVE_API bool NativeVideoBuffer_InspectCvPixelBuffer(void* cv_pixel_buffer,
                                                            int* out_width,
                                                            int* out_height,
                                                            int* out_pixel_format,
                                                            void** out_retained_handle);
ROCC_NATIVE_API void NativeVideoBuffer_ReleaseCvPixelBuffer(void* handle);
ROCC_NATIVE_API bool NativeVideoBuffer_InspectD3D11Texture(void* d3d11_texture2d,
                                                           void* d3d11_device,
                                                           int* out_width,
                                                           int* out_height,
                                                           int* out_pixel_format,
                                                           void** out_retained_tex,
                                                           void** out_retained_dev);
ROCC_NATIVE_API void NativeVideoBuffer_ReleaseD3D11Texture(void* retained_tex,
                                                           void* retained_dev);
ROCC_NATIVE_API bool NativeVideoFrame_ConvertToBgra(int pixel_format,
                                                    int width,
                                                    int height,
                                                    const uint8_t* plane_y,
                                                    int stride_y,
                                                    const uint8_t* plane_u,
                                                    int stride_u,
                                                    const uint8_t* plane_v,
                                                    int stride_v,
                                                    uint8_t* dst_bgra,
                                                    int dst_stride_bytes);
ROCC_NATIVE_API bool NativeVideoFrame_ConvertToI420(int pixel_format,
                                                    int width,
                                                    int height,
                                                    const uint8_t* plane_y,
                                                    int stride_y,
                                                    const uint8_t* plane_u,
                                                    int stride_u,
                                                    const uint8_t* plane_v,
                                                    int stride_v,
                                                    uint8_t* dst_y,
                                                    int dst_stride_y,
                                                    uint8_t* dst_u,
                                                    int dst_stride_u,
                                                    uint8_t* dst_v,
                                                    int dst_stride_v);

}  // namespace rocc::webrtc::internal
