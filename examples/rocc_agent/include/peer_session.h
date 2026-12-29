#pragma once

#include "rocc/webrtc/webrtc.h"
#include "rocc_signaling_types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace webrtc_demo {

enum class IceRecoveryAction {
    None,
    RestartIce,
    GiveUp
};

// Pure-C++ bounded ICE recovery policy with exponential backoff and Disconnected grace period.
class IceRecoveryPolicy {
public:
    struct Config {
        int max_restarts{3};
        std::chrono::milliseconds base_backoff{1000};
        std::chrono::milliseconds max_backoff{15000};
        std::chrono::milliseconds disconnected_grace{5000};
    };

    IceRecoveryPolicy();
    explicit IceRecoveryPolicy(Config config);

    IceRecoveryAction OnIceStateChanged(rocc::webrtc::IceConnectionState state,
                                        std::chrono::steady_clock::time_point now);
    IceRecoveryAction Poll(std::chrono::steady_clock::time_point now);
    void Reset() noexcept;

    int AttemptCount() const noexcept { return attempts_; }
    bool Exhausted() const noexcept { return exhausted_; }
    std::optional<std::chrono::steady_clock::time_point> NextRetryAt() const noexcept {
        return next_retry_at_;
    }

private:
    IceRecoveryAction TryScheduleRestart(std::chrono::steady_clock::time_point now);
    std::chrono::milliseconds BackoffForAttempt(int attempt) const noexcept;

    Config config_;
    rocc::webrtc::IceConnectionState last_state_{rocc::webrtc::IceConnectionState::New};
    int attempts_{0};
    bool exhausted_{false};
    std::optional<std::chrono::steady_clock::time_point> disconnected_since_;
    std::optional<std::chrono::steady_clock::time_point> next_retry_at_;
};

enum class IncomingSdpDecision {
    IgnoreGlare,
    RollbackThenApplyOffer,
    ApplyRemoteOffer,
    ApplyRemoteAnswer
};

// Pure-C++ W3C Perfect Negotiation state machine + ICE candidate buffer.
class PerfectNegotiationState {
public:
    explicit PerfectNegotiationState(bool polite);

    bool polite() const { return polite_; }
    bool making_offer() const { return making_offer_; }
    bool ignore_offer() const { return ignore_offer_; }
    bool is_setting_remote_answer_pending() const { return is_setting_remote_answer_pending_; }
    bool has_remote_description() const { return has_remote_description_; }

    void BeginCreateOffer() { making_offer_ = true; }
    void EndCreateOffer() { making_offer_ = false; }

    IncomingSdpDecision EvaluateIncomingSdp(
        const std::string& type,
        rocc::webrtc::SignalingState signaling_state);

    std::vector<rocc::IceCandidateInfo> OnRemoteDescriptionApplied();
    void ResetIgnoreOffer() { ignore_offer_ = false; }
    void ClearRemoteAnswerPending() { is_setting_remote_answer_pending_ = false; }
    bool OnIceCandidateReceived(const rocc::IceCandidateInfo& candidate);

    size_t PendingIceCount() const { return pending_ice_candidates_.size(); }

private:
    bool polite_{false};
    bool making_offer_{false};
    bool ignore_offer_{false};
    bool is_setting_remote_answer_pending_{false};
    bool has_remote_description_{false};
    std::vector<rocc::IceCandidateInfo> pending_ice_candidates_;
};

struct PeerSessionStats {
    std::string participant_id;
    rocc::RoccSessionRole role{rocc::RoccSessionRole::Unified};
    std::uint64_t bytes_sent{0};
    std::uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    std::uint32_t frame_width{0};
    std::uint32_t frame_height{0};
    std::string quality_limitation_reason;
    std::string encoder_implementation;
    bool is_hardware_encoder{false};
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    std::uint64_t packets_lost{0};
    std::uint64_t audio_bytes_sent{0};
    std::uint64_t audio_packets_sent{0};
    std::uint64_t audio_bytes_received{0};
    std::uint64_t audio_packets_received{0};
};

// Manages one rocc::webrtc::PeerConnection per remote ROCC participant.
class PeerSession : public std::enable_shared_from_this<PeerSession> {
public:
    using SendSdpFn = std::function<void(const rocc::SdpMessagePayload& sdp)>;
    using SendIceFn = std::function<void(const rocc::IceMessagePayload& ice)>;
    using KmEventFn = std::function<void(const std::string& participant_id,
                                         const std::string& channel_label,
                                         const std::string& payload)>;
    using StatsReportFn = std::function<void(const PeerSessionStats& stats)>;
    using RemoteVideoTrackFn = std::function<void(const std::string& participant_id,
                                                  std::shared_ptr<rocc::webrtc::VideoTrack> track)>;
    using RemoteAudioTrackFn = std::function<void(const std::string& participant_id,
                                                  std::shared_ptr<rocc::webrtc::AudioTrack> track)>;

    struct Callbacks {
        SendSdpFn on_send_sdp;
        SendIceFn on_send_ice;
        KmEventFn on_km_event;
        StatsReportFn on_stats;
        RemoteVideoTrackFn on_remote_video_track;
        RemoteAudioTrackFn on_remote_audio_track;
    };

    PeerSession(std::string my_user_id,
                std::string my_unique_name,
                rocc::ParticipantInfo remote_participant,
                rocc::VideoStreamConfig stream_config,
                Callbacks callbacks,
                rocc::RoccSessionRole role = rocc::RoccSessionRole::Unified);
    ~PeerSession();

    bool Initialize(rocc::webrtc::WebRtcClient& sdk_client,
                    const std::shared_ptr<rocc::webrtc::VideoTrack>& local_video_track,
                    const std::shared_ptr<rocc::webrtc::AudioTrack>& local_audio_track,
                    const std::vector<rocc::IceServerConfig>& ice_servers,
                    bool force_relay,
                    bool initiate_offer,
                    const std::shared_ptr<rocc::webrtc::VideoTrack>& secondary_video_track = nullptr,
                    const rocc::VideoStreamConfig& secondary_stream_config = {});

    bool ReplaceVideoTrack(const std::shared_ptr<rocc::webrtc::VideoTrack>& new_track);
    bool UpdateMaxBitrate(int max_bitrate_bps);
    bool SetRemoteAudioMuted(bool muted);
    bool RestartIce();

    void HandleRemoteSdp(const rocc::SdpMessagePayload& sdp);
    void HandleRemoteIceCandidate(const rocc::IceCandidateInfo& candidate);
    void CollectStats();
    void SendHeartbeatDataChannelMessage(const std::string& payload);
    void Close();

    const std::string& participant_id() const { return remote_participant_.id; }
    const std::string& participant_name() const { return remote_participant_.unique_name; }
    rocc::RoccSessionRole role() const noexcept { return role_; }
    std::string session_key() const;
    bool is_polite() const {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return negotiation_.polite();
    }

private:
    class ObserverAdapter;
    friend class ObserverAdapter;

    void CreateAndSendOffer();
    void CreateAndSendAnswer();
    void ApplyRemoteDescription(rocc::SdpMessagePayload sdp);
    void DrainPendingIceCandidates();
    void ApplyIceCandidateNow(const rocc::IceCandidateInfo& cand);
    void ConfigureVideoTransceiver(const std::shared_ptr<rocc::webrtc::RtpSender>& sender,
                                   const rocc::VideoStreamConfig& stream_cfg);
    std::vector<rocc::TrackMetadata> BuildLocalTracksMetadata() const;
    void SendLocalDescription(const std::string& type, const std::string& sdp_str);

    std::string SessionTag() const;

    const std::string my_user_id_;
    const std::string my_unique_name_;
    const rocc::ParticipantInfo remote_participant_;
    const rocc::VideoStreamConfig stream_config_;
    rocc::VideoStreamConfig secondary_stream_config_;
    const rocc::RoccSessionRole role_{rocc::RoccSessionRole::Unified};
    Callbacks callbacks_;

    mutable std::mutex state_mutex_;
    PerfectNegotiationState negotiation_;
    IceRecoveryPolicy ice_recovery_;
    std::atomic<bool> auto_negotiate_{false};
    std::atomic<bool> closed_{false};
    std::atomic<bool> heartbeat_open_{false};

    std::shared_ptr<ObserverAdapter> observer_;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc_;
    std::shared_ptr<rocc::webrtc::RtpSender> video_sender_;
    std::shared_ptr<rocc::webrtc::RtpSender> secondary_video_sender_;
    std::shared_ptr<rocc::webrtc::RtpSender> audio_sender_;
    std::vector<std::shared_ptr<rocc::webrtc::VideoTrack>> remote_video_tracks_;
    std::vector<std::shared_ptr<rocc::webrtc::AudioTrack>> remote_audio_tracks_;
};

} // namespace webrtc_demo
