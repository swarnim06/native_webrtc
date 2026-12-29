#pragma once

#include "capture_source.h"
#include "peer_session.h"
#include "rocc/webrtc/webrtc.h"
#include "rocc_signaling_types.h"

#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace webrtc_demo {

class SignalingClient;
class VideoRenderer;

struct WebRtcClientConfig {
    rocc::VideoStreamConfig stream;
    rocc::VideoStreamConfig call_stream{
        .codec = "H264",
        .width = 640,
        .height = 480,
        .fps = 30,
        .max_bitrate_bps = 1500000,
        .min_bitrate_bps = 150000,
        .track_name = "Call Camera",
        .is_screencast = false,
        .stats_interval_sec = 5,
    };
    bool split_sessions{false}; // Enable dual Console + Call PCs per participant (up to 6 PCs)
    bool enable_call_video{false};
    size_t call_camera_index{0};
    bool use_synthetic_capture{false};
    bool use_screen_capture{false};
    bool enable_audio_track{false};
    bool use_hardware_mic{false};
    int audio_tone_hz{440};
    std::string mic_device;
    std::string speaker_device;
    size_t capture_device_index{0};
    size_t screen_display_index{0};
    bool enable_secondary_display{false};
    size_t secondary_display_index{1};
    rocc::VideoStreamConfig secondary_stream{
        .codec = "H264",
        .width = 2560,
        .height = 1440,
        .fps = 60,
        .max_bitrate_bps = 0,
        .min_bitrate_bps = 0,
        .track_name = "Display 2",
        .is_screencast = true,
        .stats_interval_sec = 5,
    };
    std::string stun_url;
    std::string turn_url;
    std::string turn_user;
    std::string turn_pass;
    bool force_relay{false};
    std::string my_user_id{"native-local"};
    std::string my_unique_name{"WindowsNativeClient"};
};

// Sink interface for incoming remote DataTrack KM events (e.g., from EU browser).
class IKmEventSink {
public:
    virtual ~IKmEventSink() = default;
    virtual void OnKmEvent(const std::string& participant_id,
                           const std::string& channel_label,
                           const std::string& payload) = 0;
};

class LoggingKmEventSink : public IKmEventSink {
public:
    void OnKmEvent(const std::string& participant_id,
                   const std::string& channel_label,
                   const std::string& payload) override;
};

// Multi-participant WebRTC room manager owning a shared rocc::webrtc::WebRtcClient,
// local VideoSource/VideoTrack, per-participant PeerSessions, and periodic RTCStats telemetry.
class WebRtcClient {
public:
    explicit WebRtcClient(WebRtcClientConfig config = WebRtcClientConfig{});
    ~WebRtcClient();

    bool Initialize(SignalingClient* signaling,
                    std::shared_ptr<VideoRenderer> remote_renderer = nullptr,
                    std::shared_ptr<VideoRenderer> local_renderer = nullptr);
    void Shutdown();

    void SetKmEventSink(std::shared_ptr<IKmEventSink> sink);

    // ROCC signaling integration
    void OnRoccAuthenticated(const rocc::AuthResponsePayload& auth);
    void OnRoccSdp(const rocc::SdpMessagePayload& sdp);
    void OnRoccIce(const rocc::IceMessagePayload& ice);
    void OnParticipantDisconnected(const std::string& participant_id);

    // Legacy non-ROCC demo integration
    void StartCall();
    void OnRemoteSdp(const std::string& type, const std::string& sdp);
    void OnRemoteIceCandidate(const std::string& mid, int mline_index, const std::string& candidate);

    size_t ActivePeerCount() const;
    const WebRtcClientConfig& config() const { return config_; }

    // Runtime Milestone 2 SDK media controls
    bool SetVideoEnabled(bool enabled);
    bool SetAudioEnabled(bool enabled);
    bool SetParticipantAudioMuted(const std::string& participant_id, bool muted);
    bool SetAudioInputDevice(const std::string& device_id_or_index);
    bool SetAudioOutputDevice(const std::string& device_id_or_index);
    bool UseAudioToneInput();
    bool SwitchVideoSource(const std::string& mode, size_t index = 0);
    bool SetLiveMaxBitrate(int max_bitrate_bps,
                           rocc::RoccSessionRole role_filter = rocc::RoccSessionRole::Unified);
    bool RestartIce(const std::string& participant_id,
                    rocc::RoccSessionRole role = rocc::RoccSessionRole::Unified);

private:
    std::shared_ptr<ScreencastTrackSource> CreateVideoCapturePipeline(const std::string& mode,
                                                                      size_t index,
                                                                      const rocc::VideoStreamConfig& stream_cfg);
    std::shared_ptr<PeerSession> GetOrCreateSession(const rocc::ParticipantInfo& remote,
                                                    rocc::RoccSessionRole role,
                                                    bool initiate_offer);
    std::vector<rocc::IceServerConfig> BuildIceServers() const;
    void AudioToneLoop();
    void StatsLoop();
    void CloseAllSessions();

    WebRtcClientConfig config_;
    SignalingClient* signaling_{nullptr};
    std::shared_ptr<VideoRenderer> remote_renderer_;
    std::shared_ptr<VideoRenderer> local_renderer_;
    std::shared_ptr<IKmEventSink> km_sink_;

    std::unique_ptr<rocc::webrtc::WebRtcClient> sdk_client_;
    mutable std::mutex media_mutex_;
    std::shared_ptr<ScreencastTrackSource> video_source_;
    std::shared_ptr<rocc::webrtc::VideoTrack> local_video_track_;
    std::shared_ptr<ScreencastTrackSource> secondary_video_source_;
    std::shared_ptr<rocc::webrtc::VideoTrack> local_secondary_video_track_;
    std::shared_ptr<ScreencastTrackSource> call_video_source_;
    std::shared_ptr<rocc::webrtc::VideoTrack> local_call_video_track_;
    std::shared_ptr<rocc::webrtc::AudioSource> audio_source_;
    std::shared_ptr<rocc::webrtc::AudioTrack> local_audio_track_;

    mutable std::mutex audio_control_mutex_;
    std::atomic<bool> stop_audio_{false};
    std::thread audio_thread_;

    mutable std::mutex sessions_mutex_;
    std::vector<rocc::IceServerConfig> rocc_ice_servers_;
    std::map<std::string, std::shared_ptr<PeerSession>> sessions_;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> stop_stats_{false};
    std::thread stats_thread_;
};

} // namespace webrtc_demo
