#ifndef __APPLE__
#include "mac_libcxx_abi.h"
#endif

#include "peer_session.h"
#include "rocc_protocol.h"

#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/rtp_parameters.h"
#include "api/rtp_transceiver_interface.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <span>
#include <utility>

namespace webrtc_demo {
namespace {

std::string ToUpperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

class CreateSdpObserverImpl : public webrtc::CreateSessionDescriptionObserver {
public:
    using OnOk = std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface>)>;
    using OnErr = std::function<void(webrtc::RTCError)>;

    CreateSdpObserverImpl(OnOk ok, OnErr err)
        : ok_(std::move(ok)), err_(std::move(err)) {}

    void OnSuccess(webrtc::SessionDescriptionInterface* desc) override {
        if (ok_) ok_(std::unique_ptr<webrtc::SessionDescriptionInterface>(desc));
    }

    void OnFailure(webrtc::RTCError error) override {
        if (err_) err_(std::move(error));
    }

private:
    OnOk ok_;
    OnErr err_;
};

class SetLocalSdpObserverImpl : public webrtc::SetLocalDescriptionObserverInterface {
public:
    using Callback = std::function<void(webrtc::RTCError)>;
    explicit SetLocalSdpObserverImpl(Callback cb) : cb_(std::move(cb)) {}
    void OnSetLocalDescriptionComplete(webrtc::RTCError error) override {
        if (cb_) cb_(std::move(error));
    }
private:
    Callback cb_;
};

class SetRemoteSdpObserverImpl : public webrtc::SetRemoteDescriptionObserverInterface {
public:
    using Callback = std::function<void(webrtc::RTCError)>;
    explicit SetRemoteSdpObserverImpl(Callback cb) : cb_(std::move(cb)) {}
    void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override {
        if (cb_) cb_(std::move(error));
    }
private:
    Callback cb_;
};

class StatsCallbackImpl : public webrtc::RTCStatsCollectorCallback {
public:
    using Callback = std::function<void(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>&)>;
    explicit StatsCallbackImpl(Callback cb) : cb_(std::move(cb)) {}
    void OnStatsDelivered(const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report) override {
        if (cb_) cb_(report);
    }
private:
    Callback cb_;
};

} // namespace

// -----------------------------------------------------------------------------
// PerfectNegotiationState
// -----------------------------------------------------------------------------

PerfectNegotiationState::PerfectNegotiationState(bool polite) : polite_(polite) {}

IncomingSdpDecision PerfectNegotiationState::EvaluateIncomingSdp(
    const std::string& type,
    webrtc::PeerConnectionInterface::SignalingState signaling_state) {
    if (type == "answer") {
        ignore_offer_ = false;
        is_setting_remote_answer_pending_ = true;
        return IncomingSdpDecision::ApplyRemoteAnswer;
    }

    // Incoming "offer"
    const bool ready_for_offer =
        !making_offer_ &&
        (signaling_state == webrtc::PeerConnectionInterface::kStable ||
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
// PeerSession::DcObserver
// -----------------------------------------------------------------------------

class PeerSession::DcObserver : public webrtc::DataChannelObserver {
public:
    DcObserver(std::weak_ptr<PeerSession> session, std::string label)
        : session_(std::move(session)), label_(std::move(label)) {}

    void OnStateChange() override {
        if (auto s = session_.lock()) {
            if (s->closed_) return;
            std::cout << "[Peer:" << s->participant_id() << "] DataChannel '" << label_
                      << "' state changed" << std::endl;
        }
    }

    void OnMessage(const webrtc::DataBuffer& buffer) override {
        auto s = session_.lock();
        if (!s || s->closed_) return;
        std::string payload(reinterpret_cast<const char*>(buffer.data.data()), buffer.data.size());
        if (label_ == "heartbeat") {
            return;
        }
        if (s->callbacks_.on_km_event) {
            s->callbacks_.on_km_event(s->participant_id(), label_, payload);
        }
    }

private:
    std::weak_ptr<PeerSession> session_;
    std::string label_;
};

// -----------------------------------------------------------------------------
// PeerSession
// -----------------------------------------------------------------------------

PeerSession::PeerSession(std::string my_user_id,
                         std::string my_unique_name,
                         rocc::ParticipantInfo remote_participant,
                         rocc::VideoStreamConfig stream_config,
                         webrtc::Thread* signaling_thread,
                         Callbacks callbacks)
    : my_user_id_(std::move(my_user_id)),
      my_unique_name_(std::move(my_unique_name)),
      remote_participant_(std::move(remote_participant)),
      stream_config_(std::move(stream_config)),
      signaling_thread_(signaling_thread),
      callbacks_(std::move(callbacks)),
      negotiation_(rocc::IsPoliteParticipant(my_user_id_, remote_participant_.id)) {}

PeerSession::~PeerSession() {
    Close();
}

bool PeerSession::Initialize(
    const webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>& factory,
    const webrtc::scoped_refptr<webrtc::VideoTrackInterface>& local_video_track,
    const std::vector<rocc::IceServerConfig>& ice_servers,
    bool force_relay,
    bool initiate_offer) {
    if (!factory || !local_video_track || !signaling_thread_) {
        return false;
    }

    webrtc::PeerConnectionInterface::RTCConfiguration rtc_config;
    rtc_config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
    rtc_config.type = force_relay
                          ? webrtc::PeerConnectionInterface::kRelay
                          : webrtc::PeerConnectionInterface::kAll;
    rtc_config.servers.resize(ice_servers.size());
    for (size_t i = 0; i < ice_servers.size(); ++i) {
        rtc_config.servers[i].urls = ice_servers[i].urls;
        rtc_config.servers[i].username = ice_servers[i].username;
        rtc_config.servers[i].password = ice_servers[i].credential;
    }

    for (auto& srv : rtc_config.servers) {
        webrtc_compat::ToChromiumVector(srv.urls);
    }
    webrtc_compat::ToChromiumVector(rtc_config.servers);

    webrtc::PeerConnectionDependencies deps(this);
    auto pc_or_err = factory->CreatePeerConnectionOrError(rtc_config, std::move(deps));
    if (!pc_or_err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] CreatePeerConnection failed: "
                  << pc_or_err.error().message() << std::endl;
        return false;
    }
    pc_ = pc_or_err.MoveValue();

    std::cout << "[Peer:" << remote_participant_.id << "] Initialized PeerConnection (polite="
              << (negotiation_.polite() ? "true" : "false")
              << ", name='" << remote_participant_.unique_name << "')" << std::endl;

    // Pre-negotiated ROCC heartbeat DataChannel (id=0, negotiated=true, ordered=true).
    webrtc::DataChannelInit hb_init;
    hb_init.ordered = true;
    hb_init.negotiated = true;
    hb_init.id = 0;
    auto dc_or_err = pc_->CreateDataChannelOrError("heartbeat", &hb_init);
    if (dc_or_err.ok()) {
        heartbeat_dc_ = dc_or_err.MoveValue();
        heartbeat_dc_observer_ = std::make_unique<DcObserver>(weak_from_this(), "heartbeat");
        heartbeat_dc_->RegisterObserver(heartbeat_dc_observer_.get());
    } else {
        std::cerr << "[Peer:" << remote_participant_.id << "] Failed to create heartbeat DataChannel: "
                  << dc_or_err.error().message() << std::endl;
    }

    // Add local console video track (convert std::vector ABI on Apple before & after libwebrtc call).
    std::vector<std::string> stream_ids = {"rocc_console_stream"};
    webrtc_compat::ToChromiumVector(stream_ids);
    auto sender_or_err = pc_->AddTrack(local_video_track, stream_ids);
    webrtc_compat::ToAppleVector(stream_ids);
    if (!sender_or_err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] AddTrack failed: "
                  << sender_or_err.error().message() << std::endl;
        return false;
    }
    video_sender_ = sender_or_err.MoveValue();
    ConfigureVideoTransceiver(factory, video_sender_);

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    signaling_thread_->PostTask([weak_self, initiate_offer]() {
        auto self = weak_self.lock();
        if (!self || self->closed_) return;
        self->auto_negotiate_ = true;
        if (initiate_offer) {
            self->CreateAndSendOffer();
        }
    });
    return true;
}

void PeerSession::ConfigureVideoTransceiver(
    const webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>& factory,
    const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& sender) {
    if (!pc_ || !sender) return;

    // 1. Configure RtpParameters: MAINTAIN_RESOLUTION + high network priority + target bitrate ladder.
    webrtc::RtpParameters params = sender->GetParameters();
    webrtc_compat::ToAppleVector(params.encodings);
    params.degradation_preference = webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
    if (params.encodings.empty()) {
        params.encodings.emplace_back();
    }
    const int target_max_bps = rocc::ComputeTargetBitrateBps(
        stream_config_.width, stream_config_.height, stream_config_.max_bitrate_bps);
    params.encodings[0].max_bitrate_bps = target_max_bps;
    if (stream_config_.min_bitrate_bps > 0) {
        params.encodings[0].min_bitrate_bps = std::min(stream_config_.min_bitrate_bps, target_max_bps);
    }
    if (stream_config_.fps > 0) {
        params.encodings[0].max_framerate = static_cast<double>(stream_config_.fps);
    }
    params.encodings[0].bitrate_priority = 4.0;
    params.encodings[0].network_priority = webrtc::Priority::kHigh;
    webrtc_compat::ToChromiumVector(params.encodings);

    webrtc::RTCError param_err = sender->SetParameters(params);
    if (!param_err.ok()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] SetParameters warning: "
                  << param_err.message() << std::endl;
    }

    // 2. Prioritize preferred video codec on the matching transceiver while preserving RTX/FEC.
    // On Apple, CreateMacVideoEncoderFactory(codec) sets RTCDefaultVideoEncoderFactory.preferredCodec
    // directly, avoiding Chromium std::map/RtpCodecCapability ABI partitioning across libc++.
#ifndef __APPLE__
    const std::string preferred = ToUpperAscii(stream_config_.codec);
    if (preferred.empty()) return;

    auto caps = factory->GetRtpSenderCapabilities(webrtc::MediaType::VIDEO);
    bool has_preferred = false;
    for (const auto& codec : caps.codecs) {
        if (ToUpperAscii(codec.name) == preferred) {
            has_preferred = true;
            break;
        }
    }

    if (has_preferred) {
        std::stable_partition(caps.codecs.begin(), caps.codecs.end(),
                              [&preferred](const webrtc::RtpCodecCapability& c) {
                                  return ToUpperAscii(c.name) == preferred;
                              });

        auto transceivers = pc_->GetTransceivers();
        for (const auto& transceiver : transceivers) {
            if (transceiver && transceiver->sender() == sender) {
                webrtc::RTCError codec_err = transceiver->SetCodecPreferences(
                    std::span<webrtc::RtpCodecCapability>(caps.codecs.data(), caps.codecs.size()));
                if (!codec_err.ok()) {
                    std::cerr << "[Peer:" << remote_participant_.id << "] SetCodecPreferences("
                              << preferred << ") warning: " << codec_err.message() << std::endl;
                }
                break;
            }
        }
    }
#else
    (void)factory;
#endif
}

void PeerSession::Close() {
    bool expected = false;
    if (!closed_.compare_exchange_strong(expected, true)) {
        return;
    }
    if (heartbeat_dc_) {
        heartbeat_dc_->UnregisterObserver();
        heartbeat_dc_->Close();
        heartbeat_dc_ = nullptr;
    }
    heartbeat_dc_observer_.reset();

    for (auto& dc : remote_dcs_) {
        if (dc) {
            dc->UnregisterObserver();
            dc->Close();
        }
    }
    remote_dcs_.clear();
    remote_dc_observers_.clear();

    if (pc_) {
        pc_->Close();
        pc_ = nullptr;
    }
    video_sender_ = nullptr;
}

void PeerSession::HandleRemoteSdp(const rocc::SdpMessagePayload& sdp) {
    if (closed_ || !signaling_thread_) return;
    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    signaling_thread_->PostTask([weak_self, sdp]() mutable {
        if (auto self = weak_self.lock()) {
            self->ApplyRemoteDescriptionOnSignalingThread(std::move(sdp));
        }
    });
}

void PeerSession::HandleRemoteIceCandidate(const rocc::IceCandidateInfo& candidate) {
    if (closed_ || !signaling_thread_) return;
    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    signaling_thread_->PostTask([weak_self, candidate]() {
        auto self = weak_self.lock();
        if (!self || self->closed_ || !self->pc_) return;
        if (self->negotiation_.OnIceCandidateReceived(candidate)) {
            self->ApplyIceCandidateNow(candidate);
        }
    });
}

void PeerSession::ApplyRemoteDescriptionOnSignalingThread(rocc::SdpMessagePayload sdp) {
    if (closed_ || !pc_) return;

    auto sdp_type_opt = webrtc::SdpTypeFromString(sdp.type);
    if (!sdp_type_opt.has_value()) {
        std::cerr << "[Peer:" << remote_participant_.id << "] Invalid SDP type: " << sdp.type << std::endl;
        return;
    }

    const IncomingSdpDecision decision =
        negotiation_.EvaluateIncomingSdp(sdp.type, pc_->signaling_state());

    if (decision == IncomingSdpDecision::IgnoreGlare) {
        std::cout << "[Peer:" << remote_participant_.id
                  << "] Impolite peer ignoring colliding remote offer (glare)" << std::endl;
        return;
    }

    webrtc::SdpParseError parse_err;
    auto desc = webrtc::CreateSessionDescription(*sdp_type_opt, sdp.sdp, &parse_err);
    if (!desc) {
        std::cerr << "[Peer:" << remote_participant_.id << "] Parse remote SDP failed: "
                  << parse_err.description << std::endl;
        negotiation_.ResetIgnoreOffer();
        return;
    }

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    auto finish_set_remote = [weak_self, is_offer = (sdp.type == "offer")](webrtc::RTCError error) {
        auto self = weak_self.lock();
        if (!self || self->closed_ || !self->pc_) return;
        if (!error.ok()) {
            std::cerr << "[Peer:" << self->remote_participant_.id << "] SetRemoteDescription failed: "
                      << error.message() << std::endl;
            return;
        }
        self->DrainPendingIceCandidates();
        if (is_offer) {
            self->CreateAndSendAnswer();
        }
    };

    if (decision == IncomingSdpDecision::RollbackThenApplyOffer &&
        pc_->signaling_state() != webrtc::PeerConnectionInterface::kStable) {
        std::cout << "[Peer:" << remote_participant_.id
                  << "] Polite peer rolling back local offer before applying remote offer" << std::endl;
        auto rollback_desc = webrtc::CreateSessionDescription(webrtc::SdpType::kRollback, "");
        auto desc_shared = std::make_shared<std::unique_ptr<webrtc::SessionDescriptionInterface>>(std::move(desc));
        pc_->SetLocalDescription(
            std::move(rollback_desc),
            webrtc::make_ref_counted<SetLocalSdpObserverImpl>(
                [weak_self, desc_shared, finish_set_remote](webrtc::RTCError rb_err) mutable {
                    auto self = weak_self.lock();
                    if (!self || self->closed_ || !self->pc_) return;
                    if (!rb_err.ok()) {
                        std::cerr << "[Peer:" << self->remote_participant_.id
                                  << "] Rollback failed: " << rb_err.message() << std::endl;
                        return;
                    }
                    self->pc_->SetRemoteDescription(
                        std::move(*desc_shared),
                        webrtc::make_ref_counted<SetRemoteSdpObserverImpl>(std::move(finish_set_remote)));
                }));
        return;
    }

    pc_->SetRemoteDescription(
        std::move(desc),
        webrtc::make_ref_counted<SetRemoteSdpObserverImpl>(std::move(finish_set_remote)));
}

void PeerSession::DrainPendingIceCandidates() {
    auto pending = negotiation_.OnRemoteDescriptionApplied();
    for (const auto& cand : pending) {
        ApplyIceCandidateNow(cand);
    }
}

void PeerSession::ApplyIceCandidateNow(const rocc::IceCandidateInfo& cand) {
    if (closed_ || !pc_ || cand.candidate.empty()) return;
    webrtc::SdpParseError err;
    std::unique_ptr<webrtc::IceCandidate> ice(
        webrtc::CreateIceCandidate(cand.sdp_mid, cand.sdp_mline_index, cand.candidate, &err));
    if (!ice) {
        std::cerr << "[Peer:" << remote_participant_.id << "] Parse ICE candidate failed: "
                  << err.description << std::endl;
        return;
    }
    if (!pc_->AddIceCandidate(ice.get())) {
        std::cerr << "[Peer:" << remote_participant_.id << "] AddIceCandidate failed" << std::endl;
    }
}

void PeerSession::CreateAndSendOffer() {
    if (closed_ || !pc_ || negotiation_.making_offer()) return;
    if (pc_->signaling_state() != webrtc::PeerConnectionInterface::kStable) return;
    negotiation_.BeginCreateOffer();

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    auto obs = webrtc::make_ref_counted<CreateSdpObserverImpl>(
        [weak_self](std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
            auto self = weak_self.lock();
            if (!self || self->closed_ || !self->pc_) return;
            if (self->pc_->signaling_state() != webrtc::PeerConnectionInterface::kStable) {
                self->negotiation_.EndCreateOffer();
                return;
            }

            std::string sdp_str;
            desc->ToString(&sdp_str);
            self->pc_->SetLocalDescription(
                std::move(desc),
                webrtc::make_ref_counted<SetLocalSdpObserverImpl>(
                    [weak_self, sdp_str = std::move(sdp_str)](webrtc::RTCError err) {
                        auto s = weak_self.lock();
                        if (!s) return;
                        s->negotiation_.EndCreateOffer();
                        if (!err.ok()) {
                            std::cerr << "[Peer:" << s->remote_participant_.id
                                      << "] SetLocalDescription(offer) failed: "
                                      << err.message() << std::endl;
                            return;
                        }
                        s->SendLocalDescription("offer", sdp_str);
                    }));
        },
        [weak_self](webrtc::RTCError err) {
            if (auto self = weak_self.lock()) {
                self->negotiation_.EndCreateOffer();
                std::cerr << "[Peer:" << self->remote_participant_.id
                          << "] CreateOffer failed: " << err.message() << std::endl;
            }
        });

    pc_->CreateOffer(obs.get(), webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
}

void PeerSession::CreateAndSendAnswer() {
    if (closed_ || !pc_) return;

    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    auto obs = webrtc::make_ref_counted<CreateSdpObserverImpl>(
        [weak_self](std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
            auto self = weak_self.lock();
            if (!self || self->closed_ || !self->pc_) return;

            std::string sdp_str;
            desc->ToString(&sdp_str);
            self->pc_->SetLocalDescription(
                std::move(desc),
                webrtc::make_ref_counted<SetLocalSdpObserverImpl>(
                    [weak_self, sdp_str = std::move(sdp_str)](webrtc::RTCError err) {
                        auto s = weak_self.lock();
                        if (!s) return;
                        if (!err.ok()) {
                            std::cerr << "[Peer:" << s->remote_participant_.id
                                      << "] SetLocalDescription(answer) failed: "
                                      << err.message() << std::endl;
                            return;
                        }
                        s->SendLocalDescription("answer", sdp_str);
                    }));
        },
        [weak_self](webrtc::RTCError err) {
            if (auto self = weak_self.lock()) {
                std::cerr << "[Peer:" << self->remote_participant_.id
                          << "] CreateAnswer failed: " << err.message() << std::endl;
            }
        });

    pc_->CreateAnswer(obs.get(), webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
}

std::vector<rocc::TrackMetadata> PeerSession::BuildLocalTracksMetadata() const {
    std::vector<rocc::TrackMetadata> tracks;
    if (!pc_) return tracks;

    auto transceivers = pc_->GetTransceivers();
    webrtc_compat::ToAppleVector(transceivers);
    for (const auto& transceiver : transceivers) {
        if (!transceiver) continue;
        auto sender = transceiver->sender();
        if (!sender || !sender->track()) continue;

        auto track = sender->track();
        rocc::TrackMetadata meta;
        meta.kind = track->kind();
        meta.track_id = track->id();
        meta.name = (meta.kind == webrtc::MediaStreamTrackInterface::kVideoKind)
                        ? stream_config_.track_name
                        : track->id();
        if (transceiver->mid().has_value()) {
            meta.mid = *transceiver->mid();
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
    callbacks_.on_send_sdp(payload);
}

void PeerSession::SendHeartbeatDataChannelMessage(const std::string& payload) {
    if (closed_ || !heartbeat_dc_) return;
    if (heartbeat_dc_->state() == webrtc::DataChannelInterface::kOpen) {
        heartbeat_dc_->Send(webrtc::DataBuffer(payload));
    }
}

void PeerSession::CollectStats() {
    if (closed_ || !pc_) return;
    std::weak_ptr<PeerSession> weak_self = weak_from_this();
    auto cb = webrtc::make_ref_counted<StatsCallbackImpl>(
        [weak_self](const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report) {
            auto self = weak_self.lock();
            if (!self || self->closed_ || !report) return;

            PeerSessionStats summary;
            summary.participant_id = self->participant_id();

            for (const webrtc::RTCStats& stats : *report) {
                if (stats.type() == webrtc::RTCOutboundRtpStreamStats::kType) {
                    const auto& stat = stats.cast_to<webrtc::RTCOutboundRtpStreamStats>();
                    if (stat.kind.has_value() && *stat.kind == "video") {
                        if (stat.bytes_sent) summary.bytes_sent = *stat.bytes_sent;
                        if (stat.frames_encoded) summary.frames_encoded = *stat.frames_encoded;
                        if (stat.frames_per_second) summary.frames_per_second = *stat.frames_per_second;
                        if (stat.frame_width) summary.frame_width = *stat.frame_width;
                        if (stat.frame_height) summary.frame_height = *stat.frame_height;
                        if (stat.quality_limitation_reason) {
                            summary.quality_limitation_reason = *stat.quality_limitation_reason;
                        }
                        if (stat.encoder_implementation) {
                            summary.encoder_implementation = *stat.encoder_implementation;
                        }
                    }
                } else if (stats.type() == webrtc::RTCIceCandidatePairStats::kType) {
                    const auto& pair = stats.cast_to<webrtc::RTCIceCandidatePairStats>();
                    if (pair.nominated.value_or(false) ||
                        (pair.state.has_value() && *pair.state == "succeeded")) {
                        if (pair.current_round_trip_time) {
                            summary.current_rtt_ms = (*pair.current_round_trip_time) * 1000.0;
                        }
                        if (pair.available_outgoing_bitrate) {
                            summary.available_outgoing_bitrate_bps = *pair.available_outgoing_bitrate;
                        }
                    }
                } else if (stats.type() == webrtc::RTCRemoteInboundRtpStreamStats::kType) {
                    const auto& remote_in = stats.cast_to<webrtc::RTCRemoteInboundRtpStreamStats>();
                    if (remote_in.packets_lost.has_value() && *remote_in.packets_lost > 0) {
                        summary.packets_lost += static_cast<std::uint64_t>(*remote_in.packets_lost);
                    }
                }
            }

            if (self->callbacks_.on_stats) {
                self->callbacks_.on_stats(summary);
            }
        });
    pc_->GetStats(cb.get());
}

// -----------------------------------------------------------------------------
// PeerConnectionObserver overrides (executed on signaling_thread_)
// -----------------------------------------------------------------------------

void PeerSession::OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState new_state) {
    if (new_state == webrtc::PeerConnectionInterface::kStable) {
        negotiation_.ResetIgnoreOffer();
    }
}

void PeerSession::OnDataChannel(webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) {
    if (closed_ || !data_channel) return;
    const std::string label = data_channel->label();
    std::cout << "[Peer:" << remote_participant_.id << "] Remote DataChannel opened: label='"
              << label << "' id=" << data_channel->id() << std::endl;

    auto obs = std::make_unique<DcObserver>(weak_from_this(), label);
    data_channel->RegisterObserver(obs.get());
    remote_dcs_.push_back(std::move(data_channel));
    remote_dc_observers_.push_back(std::move(obs));
}

void PeerSession::OnRenegotiationNeeded() {
    // Handled via OnNegotiationNeededEvent for spec-compliant coalescing.
}

void PeerSession::OnNegotiationNeededEvent(uint32_t event_id) {
    if (closed_ || !pc_ || !auto_negotiate_) return;
    if (!pc_->ShouldFireNegotiationNeededEvent(event_id)) {
        return;
    }
    CreateAndSendOffer();
}

void PeerSession::OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState new_state) {
    if (new_state == webrtc::PeerConnectionInterface::kIceConnectionFailed) {
        std::cerr << "[Peer:" << remote_participant_.id
                  << "] ICE connection failed; requesting ICE restart" << std::endl;
        if (pc_) {
            pc_->RestartIce();
        }
    }
}

void PeerSession::OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState new_state) {
    std::cout << "[Peer:" << remote_participant_.id << "] PeerConnection state -> "
              << static_cast<int>(new_state) << std::endl;
}

void PeerSession::OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState /* new_state */) {}

void PeerSession::OnIceCandidate(const webrtc::IceCandidate* candidate) {
    if (closed_ || !candidate || !callbacks_.on_send_ice) return;

    std::string cand_str;
    candidate->ToString(&cand_str);

    rocc::IceMessagePayload payload;
    payload.receiver_id = remote_participant_.id;
    payload.sender = {my_user_id_, my_unique_name_};
    payload.ice_candidate.sdp_mid = candidate->sdp_mid();
    payload.ice_candidate.sdp_mline_index = candidate->sdp_mline_index();
    payload.ice_candidate.candidate = std::move(cand_str);
    callbacks_.on_send_ice(payload);
}

void PeerSession::OnTrack(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
    if (closed_ || !transceiver || !transceiver->receiver()) return;
    auto track = transceiver->receiver()->track();
    if (!track) return;

    if (track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind &&
        callbacks_.on_remote_video_track) {
        auto* video_track = static_cast<webrtc::VideoTrackInterface*>(track.get());
        callbacks_.on_remote_video_track(
            remote_participant_.id,
            webrtc::scoped_refptr<webrtc::VideoTrackInterface>(video_track));
    }
}

} // namespace webrtc_demo
