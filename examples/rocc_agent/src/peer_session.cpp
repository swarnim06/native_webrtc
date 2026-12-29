#include "peer_session.h"
#include "rocc_protocol.h"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <utility>

namespace webrtc_demo {
namespace {

std::string ToUpperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

std::optional<rocc::webrtc::SdpType> ParseSdpType(const std::string& type) {
    if (type == "offer") return rocc::webrtc::SdpType::Offer;
    if (type == "answer") return rocc::webrtc::SdpType::Answer;
    if (type == "pranswer") return rocc::webrtc::SdpType::PrAnswer;
    if (type == "rollback") return rocc::webrtc::SdpType::Rollback;
    return std::nullopt;
}

} // namespace

// -----------------------------------------------------------------------------
// PerfectNegotiationState
// -----------------------------------------------------------------------------

PerfectNegotiationState::PerfectNegotiationState(bool polite) : polite_(polite) {}

IncomingSdpDecision PerfectNegotiationState::EvaluateIncomingSdp(
    const std::string& type,
    rocc::webrtc::SignalingState signaling_state) {
    if (type == "answer") {
        ignore_offer_ = false;
        is_setting_remote_answer_pending_ = true;
        return IncomingSdpDecision::ApplyRemoteAnswer;
    }

    const bool ready_for_offer =
        !making_offer_ &&
        (signaling_state == rocc::webrtc::SignalingState::Stable ||
         is_setting_remote_answer_pending_);
    const bool offer_collision = !ready_for_offer;

    ignore_offer_ = !polite_ && offer_collision;
    if (ignore_offer_) {
        return IncomingSdpDecision::IgnoreGlare;
    }

    if (offer_collision) {
        return IncomingSdpDecision::RollbackThenApplyOffer;
    }
    return IncomingSdpDecision::ApplyRemoteOffer;
}

std::vector<rocc::IceCandidateInfo> PerfectNegotiationState::OnRemoteDescriptionApplied() {
    is_setting_remote_answer_pending_ = false;
    has_remote_description_ = true;
    std::vector<rocc::IceCandidateInfo> drained;
    drained.swap(pending_ice_candidates_);
    return drained;
}

bool PerfectNegotiationState::OnIceCandidateReceived(const rocc::IceCandidateInfo& candidate) {
    if (ignore_offer_) {
        return false;
    }
    if (!has_remote_description_) {
        pending_ice_candidates_.push_back(candidate);
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// IceRecoveryPolicy
// -----------------------------------------------------------------------------

IceRecoveryPolicy::IceRecoveryPolicy() : config_(Config{}) {}

IceRecoveryPolicy::IceRecoveryPolicy(Config config) : config_(config) {}

std::chrono::milliseconds IceRecoveryPolicy::BackoffForAttempt(int attempt) const noexcept {
    if (attempt <= 1) return config_.base_backoff;
    std::chrono::milliseconds delay = config_.base_backoff;
    for (int i = 1; i < attempt; ++i) {
        if (delay >= config_.max_backoff / 2) {
            return config_.max_backoff;
        }
        delay *= 2;
    }
    return (std::min)(delay, config_.max_backoff);
}

IceRecoveryAction IceRecoveryPolicy::TryScheduleRestart(std::chrono::steady_clock::time_point now) {
    if (exhausted_) return IceRecoveryAction::None;
    if (next_retry_at_.has_value() && now < *next_retry_at_) {
        return IceRecoveryAction::None;
    }
    if (attempts_ >= config_.max_restarts) {
        exhausted_ = true;
        next_retry_at_.reset();
        return IceRecoveryAction::GiveUp;
    }
    ++attempts_;
    next_retry_at_ = now + BackoffForAttempt(attempts_);
    return IceRecoveryAction::RestartIce;
}

IceRecoveryAction IceRecoveryPolicy::OnIceStateChanged(
    rocc::webrtc::IceConnectionState state,
    std::chrono::steady_clock::time_point now) {
    last_state_ = state;
    switch (state) {
        case rocc::webrtc::IceConnectionState::Connected:
        case rocc::webrtc::IceConnectionState::Completed:
            Reset();
            return IceRecoveryAction::None;
        case rocc::webrtc::IceConnectionState::Disconnected:
            if (!disconnected_since_.has_value()) {
                disconnected_since_ = now;
            }
            return IceRecoveryAction::None;
        case rocc::webrtc::IceConnectionState::Failed:
            disconnected_since_.reset();
            return TryScheduleRestart(now);
        case rocc::webrtc::IceConnectionState::Closed:
            disconnected_since_.reset();
            next_retry_at_.reset();
            return IceRecoveryAction::None;
        default:
            return IceRecoveryAction::None;
    }
}

IceRecoveryAction IceRecoveryPolicy::Poll(std::chrono::steady_clock::time_point now) {
    if (exhausted_) return IceRecoveryAction::None;
    if (last_state_ == rocc::webrtc::IceConnectionState::Failed) {
        return TryScheduleRestart(now);
    }
    if (last_state_ == rocc::webrtc::IceConnectionState::Disconnected &&
        disconnected_since_.has_value() &&
        (now - *disconnected_since_) >= config_.disconnected_grace) {
        return TryScheduleRestart(now);
    }
    return IceRecoveryAction::None;
}

void IceRecoveryPolicy::Reset() noexcept {
    attempts_ = 0;
    exhausted_ = false;
    disconnected_since_.reset();
    next_retry_at_.reset();
}

// -----------------------------------------------------------------------------
// PeerSession::ObserverAdapter
// -----------------------------------------------------------------------------

class PeerSession::ObserverAdapter final : public rocc::webrtc::PeerConnectionObserver {
public:
    explicit ObserverAdapter(std::weak_ptr<PeerSession> session)
        : session_(std::move(session)) {}

    void OnSignalingStateChanged(rocc::webrtc::SignalingState new_state) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;
        if (new_state == rocc::webrtc::SignalingState::Stable) {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            self->negotiation_.ResetIgnoreOffer();
        }
    }

    void OnIceConnectionStateChanged(rocc::webrtc::IceConnectionState new_state) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;
        IceRecoveryAction action = IceRecoveryAction::None;
        int attempt = 0;
        std::shared_ptr<rocc::webrtc::PeerConnection> pc;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            action = self->ice_recovery_.OnIceStateChanged(
                new_state, std::chrono::steady_clock::now());
            attempt = self->ice_recovery_.AttemptCount();
            pc = self->pc_;
        }
        if (action == IceRecoveryAction::RestartIce && pc) {
            std::cerr << "[Peer:" << self->SessionTag()
                      << "] ICE connection failed; triggering ICE restart (attempt "
                      << attempt << ")" << std::endl;
            (void)pc->RestartIce();
        } else if (action == IceRecoveryAction::GiveUp) {
            std::cerr << "[Peer:" << self->SessionTag()
                      << "] ICE recovery exhausted after " << attempt
                      << " restart attempt(s)" << std::endl;
        }
    }

    void OnConnectionStateChanged(rocc::webrtc::PeerConnectionState new_state) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;
        std::cout << "[Peer:" << self->SessionTag() << "] PeerConnection state -> "
                  << rocc::webrtc::ToString(new_state) << std::endl;
    }

    void OnRenegotiationNeeded() override {
        auto self = session_.lock();
        if (!self || self->closed_ || !self->auto_negotiate_.load()) return;
        self->CreateAndSendOffer();
    }

    void OnIceCandidate(const rocc::webrtc::IceCandidate& candidate) override {
        auto self = session_.lock();
        if (!self || self->closed_ || !self->callbacks_.on_send_ice) return;

        rocc::IceMessagePayload payload;
        payload.receiver_id = self->remote_participant_.id;
        payload.sender = {self->my_user_id_, self->my_unique_name_};
        payload.ice_candidate.candidate = candidate.candidate;
        payload.ice_candidate.sdp_mid = candidate.sdp_mid;
        payload.ice_candidate.sdp_mline_index = candidate.sdp_mline_index;
        payload.session_role = self->role_;
        self->callbacks_.on_send_ice(payload);
    }

    void OnTrack(const rocc::webrtc::RemoteTrackInfo& info) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;

        std::cout << "[Peer:" << self->SessionTag() << "] Remote track arrived: kind="
                  << (info.kind == rocc::webrtc::MediaKind::Audio ? "audio" : "video")
                  << " id=" << info.track_id << std::endl;

        if (info.video_track) {
            {
                std::lock_guard<std::mutex> lock(self->state_mutex_);
                self->remote_video_tracks_.push_back(info.video_track);
            }
            if (self->callbacks_.on_remote_video_track) {
                self->callbacks_.on_remote_video_track(self->remote_participant_.id, info.video_track);
            }
        }
        if (info.audio_track) {
            {
                std::lock_guard<std::mutex> lock(self->state_mutex_);
                self->remote_audio_tracks_.push_back(info.audio_track);
            }
            if (self->callbacks_.on_remote_audio_track) {
                self->callbacks_.on_remote_audio_track(self->remote_participant_.id, info.audio_track);
            }
        }
    }

    void OnDataChannelStateChanged(const std::string& label, bool is_open) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;
        if (label == "heartbeat") {
            self->heartbeat_open_.store(is_open, std::memory_order_release);
        }
        std::cout << "[Peer:" << self->remote_participant_.id << "] DataChannel '" << label
                  << "' " << (is_open ? "open" : "closed") << std::endl;
    }

    void OnDataChannelMessage(const std::string& label, const std::string& message) override {
        auto self = session_.lock();
        if (!self || self->closed_) return;
        if (label == "heartbeat") {
            return;
        }
        if (self->callbacks_.on_km_event) {
            self->callbacks_.on_km_event(self->remote_participant_.id, label, message);
        }
    }

private:
    std::weak_ptr<PeerSession> session_;
};

// -----------------------------------------------------------------------------
// PeerSession
// -----------------------------------------------------------------------------

PeerSession::PeerSession(std::string my_user_id,
                         std::string my_unique_name,
                         rocc::ParticipantInfo remote_participant,
                         rocc::VideoStreamConfig stream_config,
                         Callbacks callbacks,
                         rocc::RoccSessionRole role)
    : my_user_id_(std::move(my_user_id)),
      my_unique_name_(std::move(my_unique_name)),
      remote_participant_(std::move(remote_participant)),
      stream_config_(std::move(stream_config)),
      role_(role),
      callbacks_(std::move(callbacks)),
      negotiation_(rocc::IsPoliteParticipant(my_user_id_, remote_participant_.id)) {}

std::string PeerSession::session_key() const {
    return rocc::MakeSessionKey(remote_participant_.id, role_);
}

std::string PeerSession::SessionTag() const {
    if (role_ == rocc::RoccSessionRole::Unified) {
        return remote_participant_.id;
    }
    return remote_participant_.id + ":" + rocc::SessionRoleToString(role_);
}

PeerSession::~PeerSession() {
    Close();
}

bool PeerSession::Initialize(
    rocc::webrtc::WebRtcClient& sdk_client,
    const std::shared_ptr<rocc::webrtc::VideoTrack>& local_video_track,
    const std::shared_ptr<rocc::webrtc::AudioTrack>& local_audio_track,
    const std::vector<rocc::IceServerConfig>& ice_servers,
    bool force_relay,
    bool initiate_offer,
    const std::shared_ptr<rocc::webrtc::VideoTrack>& secondary_video_track,
    const rocc::VideoStreamConfig& secondary_stream_config) {
    if (role_ != rocc::RoccSessionRole::Call && !local_video_track) {
        return false;
    }

    rocc::webrtc::PeerConnectionConfig pc_cfg;
    pc_cfg.network.ice_transport_policy =
        force_relay ? rocc::webrtc::IceTransportPolicy::Relay
                    : rocc::webrtc::IceTransportPolicy::All;
    pc_cfg.ice_servers.reserve(ice_servers.size());
    for (const auto& s : ice_servers) {
        rocc::webrtc::IceServer srv;
        srv.urls = s.urls;
        srv.username = s.username;
        srv.credential = s.credential;
        pc_cfg.ice_servers.push_back(std::move(srv));
    }

    std::shared_ptr<rocc::webrtc::PeerConnectionObserver> obs;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (closed_) return false;
        observer_ = std::make_shared<ObserverAdapter>(weak_from_this());
        obs = observer_;
    }
    auto pc_res = sdk_client.CreatePeerConnection(pc_cfg, obs);
    if (!pc_res.ok()) {
        std::cerr << "[Peer:" << SessionTag() << "] CreatePeerConnection failed: "
                  << pc_res.error().message << std::endl;
        return false;
    }
    auto pc = pc_res.value();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (closed_) {
            pc->Close();
            return false;
        }
        pc_ = pc;
    }

    std::cout << "[Peer:" << SessionTag() << "] Initialized PeerConnection (polite="
              << (negotiation_.polite() ? "true" : "false")
              << ", name='" << remote_participant_.unique_name << "')" << std::endl;

    const std::string stream_id =
        (role_ == rocc::RoccSessionRole::Call) ? "rocc_call_stream" : "rocc_console_stream";

    // Console & legacy unified PCs own the pre-negotiated ROCC heartbeat DataChannel (id=0).
    if (role_ != rocc::RoccSessionRole::Call) {
        auto dc_err = pc->CreateDataChannel(
            "heartbeat",
            rocc::webrtc::DataChannelConfig{.ordered = true, .negotiated = true, .id = 0});
        if (!dc_err.ok()) {
            std::cerr << "[Peer:" << SessionTag() << "] Failed to create heartbeat DataChannel: "
                      << dc_err.message << std::endl;
        }
    }

    std::shared_ptr<rocc::webrtc::RtpSender> vsender;
    if (local_video_track) {
        auto sender_res = pc->AddTrack(local_video_track, {stream_id});
        if (!sender_res.ok()) {
            std::cerr << "[Peer:" << SessionTag() << "] AddTrack(video) failed: "
                      << sender_res.error().message << std::endl;
            if (role_ != rocc::RoccSessionRole::Call) {
                return false;
            }
        } else {
            vsender = sender_res.value();
            ConfigureVideoTransceiver(vsender, stream_config_);
        }
    }

    std::shared_ptr<rocc::webrtc::RtpSender> vsender2;
    if (secondary_video_track && role_ != rocc::RoccSessionRole::Call) {
        secondary_stream_config_ = secondary_stream_config;
        auto sender2_res = pc->AddTrack(secondary_video_track, {stream_id});
        if (!sender2_res.ok()) {
            std::cerr << "[Peer:" << SessionTag() << "] Secondary display AddTrack warning: "
                      << sender2_res.error().message << std::endl;
        } else {
            vsender2 = sender2_res.value();
            ConfigureVideoTransceiver(vsender2, secondary_stream_config_);
        }
    }

    std::shared_ptr<rocc::webrtc::RtpSender> asender;
    if (role_ != rocc::RoccSessionRole::Console && local_audio_track) {
        auto audio_res = pc->AddTrack(local_audio_track, {stream_id});
        if (!audio_res.ok()) {
            std::cerr << "[Peer:" << SessionTag() << "] Audio AddTrack warning: "
                      << audio_res.error().message << std::endl;
        } else {
            asender = audio_res.value();
        }
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        video_sender_ = std::move(vsender);
        secondary_video_sender_ = std::move(vsender2);
        audio_sender_ = std::move(asender);
    }

    if (initiate_offer) {
        auto_negotiate_.store(true, std::memory_order_release);
        CreateAndSendOffer();
    }
    return true;
}

bool PeerSession::ReplaceVideoTrack(const std::shared_ptr<rocc::webrtc::VideoTrack>& new_track) {
    if (closed_ || !new_track) return false;
    std::shared_ptr<rocc::webrtc::RtpSender> sender;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        sender = video_sender_;
    }
    if (!sender) return false;
    const auto err = sender->SetTrack(new_track);
    if (!err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] SetTrack failed: "
                  << err.message << std::endl;
        return false;
    }
    return true;
}

bool PeerSession::UpdateMaxBitrate(int max_bitrate_bps) {
    if (closed_) return false;
    std::shared_ptr<rocc::webrtc::RtpSender> sender;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        sender = video_sender_;
    }
    if (!sender) return false;
    const int target_max_bps = rocc::ComputeTargetBitrateBps(
        stream_config_.width, stream_config_.height, max_bitrate_bps);
    rocc::webrtc::RtpEncodingConfig enc;
    enc.max_bitrate_bps = target_max_bps;
    if (stream_config_.min_bitrate_bps > 0) {
        enc.min_bitrate_bps = std::min(stream_config_.min_bitrate_bps, target_max_bps);
    }
    if (stream_config_.fps > 0) {
        enc.max_framerate = static_cast<double>(stream_config_.fps);
    }
    enc.active = true;
    const auto err = sender->SetEncodingConfig(
        enc, rocc::webrtc::DegradationPreference::MaintainResolution);
    if (!err.ok()) {
        std::cerr << "[Peer:" << SessionTag() << "] SetEncodingConfig failed: "
                  << err.message << std::endl;
        return false;
    }
    return true;
}

bool PeerSession::SetRemoteAudioMuted(bool muted) {
    if (closed_) return false;
    std::vector<std::shared_ptr<rocc::webrtc::AudioTrack>> tracks;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        tracks = remote_audio_tracks_;
    }
    bool any = false;
    for (const auto& t : tracks) {
        if (t) {
            (void)t->SetEnabled(!muted);
            any = true;
        }
    }
    return any;
}

bool PeerSession::RestartIce() {
    if (closed_) return false;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
    }
    if (!pc) return false;
    const auto err = pc->RestartIce();
    if (!err.ok()) {
        std::cerr << "[Peer:" << SessionTag() << "] RestartIce failed: "
                  << err.message << std::endl;
        return false;
    }
    return true;
}

void PeerSession::ConfigureVideoTransceiver(
    const std::shared_ptr<rocc::webrtc::RtpSender>& sender,
    const rocc::VideoStreamConfig& stream_cfg) {
    if (!pc_ || !sender) return;

    const int target_max_bps = rocc::ComputeTargetBitrateBpsForFps(
        stream_cfg.width, stream_cfg.height, stream_cfg.fps, stream_cfg.max_bitrate_bps);

    rocc::webrtc::RtpEncodingConfig enc;
    enc.max_bitrate_bps = target_max_bps;
    if (stream_cfg.min_bitrate_bps > 0) {
        enc.min_bitrate_bps = std::min(stream_cfg.min_bitrate_bps, target_max_bps);
    }
    if (stream_cfg.fps > 0) {
        enc.max_framerate = static_cast<double>(stream_cfg.fps);
    }
    enc.active = true;

    const auto param_err = sender->SetEncodingConfig(
        enc, rocc::webrtc::DegradationPreference::MaintainResolution);
    if (!param_err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] SetEncodingConfig warning: "
                  << param_err.message << std::endl;
    }

    const std::string preferred = ToUpperAscii(stream_cfg.codec);
    if (preferred.empty()) return;

    const std::string sender_id = sender->Id();
    for (const auto& transceiver : pc_->GetTransceivers()) {
        if (!transceiver) continue;
        auto tx_sender = transceiver->Sender();
        if (tx_sender && tx_sender->Id() == sender_id) {
            const auto codec_err = transceiver->SetCodecPreferences({preferred});
            if (!codec_err.ok()) {
                std::cerr << "[Peer:" << remote_participant_.id << "] SetCodecPreferences("
                          << preferred << ") warning: " << codec_err.message << std::endl;
            }
            break;
        }
    }
}

void PeerSession::Close() {
    bool expected = false;
    if (!closed_.compare_exchange_strong(expected, true)) {
        return;
    }
    heartbeat_open_.store(false, std::memory_order_release);

    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = std::move(pc_);
        video_sender_.reset();
        secondary_video_sender_.reset();
        audio_sender_.reset();
        remote_video_tracks_.clear();
        remote_audio_tracks_.clear();
        observer_.reset();
    }
    if (pc) {
        pc->Close();
    }
}

void PeerSession::HandleRemoteSdp(const rocc::SdpMessagePayload& sdp) {
    if (closed_) return;
    ApplyRemoteDescription(sdp);
}

void PeerSession::HandleRemoteIceCandidate(const rocc::IceCandidateInfo& candidate) {
    if (closed_) return;
    bool apply_now = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (closed_ || !pc_) return;
        apply_now = negotiation_.OnIceCandidateReceived(candidate);
    }
    if (apply_now) {
        ApplyIceCandidateNow(candidate);
    }
}

void PeerSession::ApplyRemoteDescription(rocc::SdpMessagePayload sdp) {
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
    }
    if (closed_ || !pc) return;

    auto sdp_type_opt = ParseSdpType(sdp.type);
    if (!sdp_type_opt.has_value()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] Invalid SDP type: "
                  << sdp.type << std::endl;
        return;
    }

    IncomingSdpDecision decision;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        decision = negotiation_.EvaluateIncomingSdp(sdp.type, pc->GetSignalingState());
    }

    if (decision == IncomingSdpDecision::IgnoreGlare) {
        std::cout << "[Peer:" << remote_participant_.id
                  << "] Impolite peer ignoring colliding remote offer (glare)" << std::endl;
        return;
    }

    const rocc::webrtc::SessionDescription remote_desc{*sdp_type_opt, sdp.sdp};
    const bool is_offer = (sdp.type == "offer");

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    auto finish_set_remote = [weak_self, is_offer](const rocc::webrtc::Error& error) {
        auto self = weak_self.lock();
        if (!self || self->closed_) return;
        if (!error.ok()) {
            std::cerr << "[Peer:" << self->remote_participant_.id
                      << "] SetRemoteDescription failed: " << error.message << std::endl;
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            self->negotiation_.ResetIgnoreOffer();
            self->negotiation_.ClearRemoteAnswerPending();
            return;
        }
        self->DrainPendingIceCandidates();
        if (is_offer) {
            self->CreateAndSendAnswer();
        }
    };

    if (decision == IncomingSdpDecision::RollbackThenApplyOffer &&
        pc->GetSignalingState() != rocc::webrtc::SignalingState::Stable) {
        std::cout << "[Peer:" << remote_participant_.id
                  << "] Polite peer rolling back local offer before applying remote offer"
                  << std::endl;
        pc->SetLocalDescription(
            {rocc::webrtc::SdpType::Rollback, ""},
            [weak_self, pc, remote_desc, finish_set_remote](const rocc::webrtc::Error& rb_err) {
                auto self = weak_self.lock();
                if (!self || self->closed_) return;
                if (!rb_err.ok()) {
                    std::cerr << "[Peer:" << self->remote_participant_.id
                              << "] Rollback failed: " << rb_err.message << std::endl;
                    return;
                }
                pc->SetRemoteDescription(remote_desc, std::move(finish_set_remote));
            });
        return;
    }

    pc->SetRemoteDescription(remote_desc, std::move(finish_set_remote));
}

void PeerSession::DrainPendingIceCandidates() {
    std::vector<rocc::IceCandidateInfo> pending;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pending = negotiation_.OnRemoteDescriptionApplied();
    }
    for (const auto& cand : pending) {
        ApplyIceCandidateNow(cand);
    }
}

void PeerSession::ApplyIceCandidateNow(const rocc::IceCandidateInfo& cand) {
    if (closed_ || cand.candidate.empty()) return;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
    }
    if (!pc) return;

    const auto err = pc->AddIceCandidate(
        rocc::webrtc::IceCandidate{cand.sdp_mid, cand.sdp_mline_index, cand.candidate});
    if (!err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] AddIceCandidate failed: "
                  << err.message << std::endl;
    }
}

void PeerSession::CreateAndSendOffer() {
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
        if (closed_ || !pc || negotiation_.making_offer()) return;
        if (pc->GetSignalingState() != rocc::webrtc::SignalingState::Stable) return;
        negotiation_.BeginCreateOffer();
    }

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    pc->CreateOffer([weak_self, pc](rocc::webrtc::Result<rocc::webrtc::SessionDescription> res) {
        auto self = weak_self.lock();
        if (!self) return;
        if (self->closed_) {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            self->negotiation_.EndCreateOffer();
            return;
        }
        if (!res.ok()) {
            {
                std::lock_guard<std::mutex> lock(self->state_mutex_);
                self->negotiation_.EndCreateOffer();
            }
            std::cerr << "[Peer:" << self->remote_participant_.id << "] CreateOffer failed: "
                      << res.error().message << std::endl;
            return;
        }
        const auto desc = res.value();
        pc->SetLocalDescription(
            desc,
            [weak_self, sdp_str = desc.sdp](const rocc::webrtc::Error& set_err) {
                auto s = weak_self.lock();
                if (!s) return;
                {
                    std::lock_guard<std::mutex> lock(s->state_mutex_);
                    s->negotiation_.EndCreateOffer();
                }
                if (s->closed_) return;
                if (!set_err.ok()) {
                    std::cerr << "[Peer:" << s->remote_participant_.id
                              << "] SetLocalDescription(offer) failed: "
                              << set_err.message << std::endl;
                    return;
                }
                s->SendLocalDescription("offer", sdp_str);
            });
    });
}

void PeerSession::CreateAndSendAnswer() {
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
    }
    if (closed_ || !pc) return;

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    pc->CreateAnswer([weak_self, pc](rocc::webrtc::Result<rocc::webrtc::SessionDescription> res) {
        auto self = weak_self.lock();
        if (!self || self->closed_) return;
        if (!res.ok()) {
            std::cerr << "[Peer:" << self->remote_participant_.id << "] CreateAnswer failed: "
                      << res.error().message << std::endl;
            return;
        }
        const auto desc = res.value();
        pc->SetLocalDescription(
            desc,
            [weak_self, sdp_str = desc.sdp](const rocc::webrtc::Error& set_err) {
                auto s = weak_self.lock();
                if (!s || s->closed_) return;
                if (!set_err.ok()) {
                    std::cerr << "[Peer:" << s->remote_participant_.id
                              << "] SetLocalDescription(answer) failed: "
                              << set_err.message << std::endl;
                    return;
                }
                s->auto_negotiate_.store(true, std::memory_order_release);
                s->SendLocalDescription("answer", sdp_str);
            });
    });
}

std::vector<rocc::TrackMetadata> PeerSession::BuildLocalTracksMetadata() const {
    std::vector<rocc::TrackMetadata> tracks;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    std::string secondary_sender_id;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
        if (secondary_video_sender_) {
            secondary_sender_id = secondary_video_sender_->Id();
        }
    }
    if (!pc) return tracks;

    for (const auto& transceiver : pc->GetTransceivers()) {
        if (!transceiver) continue;
        auto sender = transceiver->Sender();
        if (!sender) continue;
        auto track = sender->Track();
        if (!track) continue;

        const bool is_secondary =
            !secondary_sender_id.empty() && sender->Id() == secondary_sender_id;
        rocc::TrackMetadata meta;
        meta.kind = (track->Kind() == rocc::webrtc::MediaKind::Audio) ? "audio" : "video";
        meta.track_id = track->Id();
        if (track->Kind() == rocc::webrtc::MediaKind::Video) {
            meta.name = is_secondary ? secondary_stream_config_.track_name
                                     : stream_config_.track_name;
            if (!secondary_sender_id.empty()) {
                meta.attributes["displayIndex"] = is_secondary ? "1" : "0";
            }
        } else {
            meta.name = meta.track_id;
        }
        if (auto mid = transceiver->Mid()) {
            meta.mid = *mid;
        }
        if (role_ != rocc::RoccSessionRole::Unified) {
            meta.attributes["sessionRole"] = rocc::SessionRoleToString(role_);
        }
        tracks.push_back(std::move(meta));
    }
    return tracks;
}

void PeerSession::SendLocalDescription(const std::string& type, const std::string& sdp_str) {
    if (closed_ || !callbacks_.on_send_sdp) return;

    rocc::SdpMessagePayload payload;
    payload.type = type;
    payload.sdp = sdp_str;
    payload.receiver_id = remote_participant_.id;
    payload.sender = {my_user_id_, my_unique_name_};
    payload.tracks = BuildLocalTracksMetadata();
    payload.session_role = role_;
    callbacks_.on_send_sdp(payload);
}

void PeerSession::SendHeartbeatDataChannelMessage(const std::string& payload) {
    if (closed_ || !heartbeat_open_.load(std::memory_order_acquire)) return;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = pc_;
    }
    if (pc) {
        (void)pc->SendData("heartbeat", payload);
    }
}

void PeerSession::CollectStats() {
    if (closed_) return;
    IceRecoveryAction action = IceRecoveryAction::None;
    int attempt = 0;
    std::shared_ptr<rocc::webrtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        action = ice_recovery_.Poll(std::chrono::steady_clock::now());
        attempt = ice_recovery_.AttemptCount();
        pc = pc_;
    }
    if (!pc) return;
    if (action == IceRecoveryAction::RestartIce) {
        std::cerr << "[Peer:" << SessionTag()
                  << "] ICE recovery timer elapsed; triggering ICE restart (attempt "
                  << attempt << ")" << std::endl;
        (void)pc->RestartIce();
    } else if (action == IceRecoveryAction::GiveUp) {
        std::cerr << "[Peer:" << SessionTag()
                  << "] ICE recovery exhausted after " << attempt
                  << " restart attempt(s)" << std::endl;
    }

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    pc->GetStatsSummary([weak_self](const rocc::webrtc::PeerStatsSummary& stats) {
        auto self = weak_self.lock();
        if (!self || self->closed_ || !self->callbacks_.on_stats) return;

        PeerSessionStats out;
        out.participant_id = self->participant_id();
        out.role = self->role();
        out.bytes_sent = stats.bytes_sent;
        out.frames_encoded = stats.frames_encoded;
        out.frames_per_second = stats.frames_per_second;
        out.frame_width = stats.frame_width;
        out.frame_height = stats.frame_height;
        out.quality_limitation_reason = stats.quality_limitation_reason;
        out.encoder_implementation = stats.encoder_implementation;
        out.is_hardware_encoder = stats.is_hardware_encoder;
        out.current_rtt_ms = stats.current_rtt_ms;
        out.available_outgoing_bitrate_bps = stats.available_outgoing_bitrate_bps;
        out.packets_lost = stats.packets_lost;
        out.audio_bytes_sent = stats.audio_bytes_sent;
        out.audio_packets_sent = stats.audio_packets_sent;
        out.audio_bytes_received = stats.audio_bytes_received;
        out.audio_packets_received = stats.audio_packets_received;
        self->callbacks_.on_stats(out);
    });
}

} // namespace webrtc_demo
