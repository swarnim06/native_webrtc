#pragma once

#include "rocc_signaling_types.h"
#include "webrtc_compat.h"

#include "api/data_channel_interface.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"
#include "rtc_base/thread.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace webrtc_demo {

enum class IncomingSdpDecision {
    IgnoreGlare,
    RollbackThenApplyOffer,
    ApplyRemoteOffer,
    ApplyRemoteAnswer
};

// Pure-C++ W3C Perfect Negotiation state machine + ICE candidate buffer.
// Isolated from libwebrtc objects so transitions are deterministically unit-testable.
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
        webrtc::PeerConnectionInterface::SignalingState signaling_state);

    // Marks remote description applied (answer pending cleared) and returns
    // queued ICE candidates to add immediately.
    std::vector<rocc::IceCandidateInfo> OnRemoteDescriptionApplied();

    // Clears ignore_offer when finishing processing a remote offer cleanly.
    void ResetIgnoreOffer() { ignore_offer_ = false; }

    // Returns true if caller should add immediately; false if ignored or buffered.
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
    std::uint64_t bytes_sent{0};
    std::uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    std::uint32_t frame_width{0};
    std::uint32_t frame_height{0};
    std::string quality_limitation_reason;
    std::string encoder_implementation;
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    std::uint64_t packets_lost{0};
};

// Manages one PeerConnection per remote ROCC participant (EU browser).
class PeerSession : public webrtc::PeerConnectionObserver,
                    public std::enable_shared_from_this<PeerSession> {
public:
    using SendSdpFn = std::function<void(const rocc::SdpMessagePayload& sdp)>;
    using SendIceFn = std::function<void(const rocc::IceMessagePayload& ice)>;
    using KmEventFn = std::function<void(const std::string& participant_id,
                                         const std::string& channel_label,
                                         const std::string& payload)>;
    using StatsReportFn = std::function<void(const PeerSessionStats& stats)>;
    using RemoteVideoTrackFn = std::function<void(const std::string& participant_id,
                                                  webrtc::scoped_refptr<webrtc::VideoTrackInterface> track)>;

    struct Callbacks {
        SendSdpFn on_send_sdp;
        SendIceFn on_send_ice;
        KmEventFn on_km_event;
        StatsReportFn on_stats;
        RemoteVideoTrackFn on_remote_video_track;
    };

    PeerSession(std::string my_user_id,
                std::string my_unique_name,
                rocc::ParticipantInfo remote_participant,
                rocc::VideoStreamConfig stream_config,
                webrtc::Thread* signaling_thread,
                Callbacks callbacks);
    ~PeerSession() override;

    bool Initialize(const webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>& factory,
                    const webrtc::scoped_refptr<webrtc::VideoTrackInterface>& local_video_track,
                    const std::vector<rocc::IceServerConfig>& ice_servers,
                    bool force_relay,
                    bool initiate_offer);

    void HandleRemoteSdp(const rocc::SdpMessagePayload& sdp);
    void HandleRemoteIceCandidate(const rocc::IceCandidateInfo& candidate);
    void CollectStats();
    void SendHeartbeatDataChannelMessage(const std::string& payload);
    void Close();

    const std::string& participant_id() const { return remote_participant_.id; }
    const std::string& participant_name() const { return remote_participant_.unique_name; }
    bool is_polite() const { return negotiation_.polite(); }

    // PeerConnectionObserver overrides
    void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState new_state) override;
    void OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) override;
    void OnRenegotiationNeeded() override;
    void OnNegotiationNeededEvent(uint32_t event_id) override;
    void OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState new_state) override;
    void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState new_state) override;
    void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState new_state) override;
    void OnIceCandidate(const webrtc::IceCandidate* candidate) override;
    void OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) override;

private:
    class DcObserver;
    friend class DcObserver;

    void CreateAndSendOffer();
    void CreateAndSendAnswer();
    void ApplyRemoteDescriptionOnSignalingThread(rocc::SdpMessagePayload sdp);
    void DrainPendingIceCandidates();
    void ApplyIceCandidateNow(const rocc::IceCandidateInfo& cand);
    void ConfigureVideoTransceiver(
        const webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>& factory,
        const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& sender);
    std::vector<rocc::TrackMetadata> BuildLocalTracksMetadata() const;
    void SendLocalDescription(const std::string& type, const std::string& sdp_str);

    const std::string my_user_id_;
    const std::string my_unique_name_;
    const rocc::ParticipantInfo remote_participant_;
    const rocc::VideoStreamConfig stream_config_;
    webrtc::Thread* signaling_thread_{nullptr};
    Callbacks callbacks_;

    PerfectNegotiationState negotiation_;
    bool auto_negotiate_{false};
    std::atomic<bool> closed_{false};

    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;
    webrtc::scoped_refptr<webrtc::RtpSenderInterface> video_sender_;
    webrtc::scoped_refptr<webrtc::DataChannelInterface> heartbeat_dc_;
    std::unique_ptr<DcObserver> heartbeat_dc_observer_;
    std::vector<webrtc::scoped_refptr<webrtc::DataChannelInterface>> remote_dcs_;
    std::vector<std::unique_ptr<DcObserver>> remote_dc_observers_;
};

} // namespace webrtc_demo
