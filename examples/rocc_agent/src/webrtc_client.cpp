#include "webrtc_client.h"
#include "rocc_protocol.h"
#include "signaling_client.h"
#include "video_renderer.h"

#ifdef __APPLE__
#include "capture_macos.h"
#include "codec_factory_macos.h"
#endif

#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_peerconnection_factory.h"
#include "api/make_ref_counted.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "rtc_base/ssl_adapter.h"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <unordered_set>

namespace webrtc_demo {
namespace {

std::string GenerateUuidV4() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis;
    uint64_t a = dis(gen);
    uint64_t b = dis(gen);
    a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

    std::ostringstream oss;
    oss << std::hex << std::setfill('0')
        << std::setw(8) << ((a >> 32) & 0xFFFFFFFF) << '-'
        << std::setw(4) << ((a >> 16) & 0xFFFF) << '-'
        << std::setw(4) << (a & 0xFFFF) << '-'
        << std::setw(4) << ((b >> 48) & 0xFFFF) << '-'
        << std::setw(12) << (b & 0xFFFFFFFFFFFFULL);
    return oss.str();
}

} // namespace

void LoggingKmEventSink::OnKmEvent(const std::string& participant_id,
                                   const std::string& channel_label,
                                   const std::string& payload) {
    std::cout << "[KM-DataTrack] from=" << participant_id
              << " channel='" << channel_label << "' bytes=" << payload.size() << std::endl;
}

WebRtcClient::WebRtcClient(WebRtcClientConfig config)
    : config_(std::move(config)),
      km_sink_(std::make_shared<LoggingKmEventSink>()) {}

WebRtcClient::~WebRtcClient() {
    Shutdown();
}

void WebRtcClient::SetKmEventSink(std::shared_ptr<IKmEventSink> sink) {
    if (sink) {
        km_sink_ = std::move(sink);
    }
}

bool WebRtcClient::Initialize(SignalingClient* signaling, VideoRenderer* remote_renderer) {
    if (initialized_) {
        return true;
    }
    signaling_ = signaling;
    remote_renderer_ = remote_renderer;

    webrtc::InitializeSSL();

    network_thread_ = webrtc::Thread::CreateWithSocketServer();
    network_thread_->SetName("webrtc_network", nullptr);
    network_thread_->Start();

    signaling_thread_ = webrtc::Thread::Create();
    signaling_thread_->SetName("webrtc_signaling", nullptr);
    signaling_thread_->Start();

#ifdef __APPLE__
    auto video_encoder_factory = CreateMacVideoEncoderFactory(config_.stream.codec);
    auto video_decoder_factory = CreateMacVideoDecoderFactory();
#else
    auto video_encoder_factory = webrtc::CreateBuiltinVideoEncoderFactory();
    auto video_decoder_factory = webrtc::CreateBuiltinVideoDecoderFactory();
#endif

    auto create_pc_factory = []<typename ThreadPtr>(
                                 ThreadPtr net_thread,
                                 ThreadPtr sig_thread,
                                 webrtc::scoped_refptr<webrtc::AudioEncoderFactory> a_enc,
                                 webrtc::scoped_refptr<webrtc::AudioDecoderFactory> a_dec,
                                 std::unique_ptr<webrtc::VideoEncoderFactory> v_enc,
                                 std::unique_ptr<webrtc::VideoDecoderFactory> v_dec) {
        if constexpr (requires(ThreadPtr t) {
                          webrtc::CreatePeerConnectionFactory(
                              t,
                              t,
                              nullptr,
                              a_enc,
                              a_dec,
                              std::move(v_enc),
                              std::move(v_dec),
                              nullptr,
                              nullptr);
                      }) {
            return webrtc::CreatePeerConnectionFactory(
                net_thread,
                sig_thread,
                nullptr,
                std::move(a_enc),
                std::move(a_dec),
                std::move(v_enc),
                std::move(v_dec),
                nullptr,
                nullptr);
        } else {
            return webrtc::CreatePeerConnectionFactory(
                net_thread,
                nullptr,
                sig_thread,
                nullptr,
                std::move(a_enc),
                std::move(a_dec),
                std::move(v_enc),
                std::move(v_dec),
                nullptr,
                nullptr);
        }
    };

    peer_connection_factory_ = create_pc_factory(
        network_thread_.get(),
        signaling_thread_.get(),
        webrtc::CreateBuiltinAudioEncoderFactory(),
        webrtc::CreateBuiltinAudioDecoderFactory(),
        std::move(video_encoder_factory),
        std::move(video_decoder_factory));

    if (!peer_connection_factory_) {
        std::cerr << "[WebRTC] Failed to create PeerConnectionFactory!" << std::endl;
        return false;
    }

    // Create shared local console video track source.
    video_source_ = webrtc::make_ref_counted<ScreencastTrackSource>(config_.stream.is_screencast);
    std::unique_ptr<ICaptureBackend> backend;
    if (config_.use_synthetic_capture) {
        backend = std::make_unique<SyntheticPatternCaptureBackend>();
    } else if (config_.use_screen_capture) {
#ifdef __APPLE__
        backend = std::make_unique<MacScreenCaptureBackend>(config_.screen_display_index);
#else
        std::cerr << "[WebRTC] Screen capture (--screen) is currently implemented for macOS only." << std::endl;
#endif
    } else {
#ifdef __APPLE__
        backend = std::make_unique<MacCameraCaptureBackend>(config_.capture_device_index);
#else
        backend = std::make_unique<VcmCaptureBackend>(config_.capture_device_index);
#endif
    }

    if (!video_source_->AttachBackend(std::move(backend),
                                      config_.stream.width,
                                      config_.stream.height,
                                      config_.stream.fps)) {
        if (!config_.use_synthetic_capture) {
            std::cerr << "[WebRTC] Hardware/VCM capture failed; falling back to SyntheticPattern backend."
                      << std::endl;
            if (!video_source_->AttachBackend(std::make_unique<SyntheticPatternCaptureBackend>(),
                                              config_.stream.width,
                                              config_.stream.height,
                                              config_.stream.fps)) {
                std::cerr << "[WebRTC] Fallback synthetic capture also failed!" << std::endl;
                return false;
            }
        } else {
            return false;
        }
    }

    const std::string track_id = GenerateUuidV4();
    local_video_track_ = peer_connection_factory_->CreateVideoTrack(video_source_, track_id);
    if (!local_video_track_) {
        std::cerr << "[WebRTC] Failed to create local VideoTrack!" << std::endl;
        return false;
    }
    local_video_track_->set_content_hint(webrtc::VideoTrackInterface::ContentHint::kDetailed);
    local_video_track_->set_enabled(true);

    std::cout << "[WebRTC] Factory initialized. trackId=" << track_id
              << " (" << config_.stream.width << "x" << config_.stream.height
              << "@" << config_.stream.fps << "fps codec=" << config_.stream.codec
              << " maxBps=" << rocc::ComputeTargetBitrateBps(
                                   config_.stream.width,
                                   config_.stream.height,
                                   config_.stream.max_bitrate_bps)
              << ")" << std::endl;

    stop_stats_ = false;
    if (config_.stream.stats_interval_sec > 0) {
        stats_thread_ = std::thread(&WebRtcClient::StatsLoop, this);
    }

    initialized_ = true;
    return true;
}

void WebRtcClient::Shutdown() {
    stop_stats_ = true;
    if (stats_thread_.joinable()) {
        stats_thread_.join();
    }

    CloseAllSessions();

    if (video_source_) {
        video_source_->StopBackend();
        video_source_ = nullptr;
    }
    local_video_track_ = nullptr;
    peer_connection_factory_ = nullptr;

    if (signaling_thread_) {
        signaling_thread_->Stop();
        signaling_thread_.reset();
    }
    if (network_thread_) {
        network_thread_->Stop();
        network_thread_.reset();
    }
    initialized_ = false;
}

void WebRtcClient::CloseAllSessions() {
    std::map<std::string, std::shared_ptr<PeerSession>> to_close;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        to_close.swap(sessions_);
    }
    for (auto& [id, session] : to_close) {
        if (session) {
            session->Close();
        }
    }
}

size_t WebRtcClient::ActivePeerCount() const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    return sessions_.size();
}

std::vector<rocc::IceServerConfig> WebRtcClient::BuildIceServers() const {
    std::vector<rocc::IceServerConfig> servers;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        servers = rocc_ice_servers_;
    }

    if (!config_.stun_url.empty()) {
        servers.push_back({{config_.stun_url}, "", ""});
    }
    if (!config_.turn_url.empty()) {
        servers.push_back({{config_.turn_url}, config_.turn_user, config_.turn_pass});
    }
    if (servers.empty()) {
        servers.push_back({{"stun:stun.l.google.com:19302"}, "", ""});
    }
    return servers;
}

std::shared_ptr<PeerSession> WebRtcClient::GetOrCreateSession(const rocc::ParticipantInfo& remote,
                                                              bool initiate_offer) {
    if (!initialized_ || remote.id.empty()) {
        return nullptr;
    }
    if (remote.id == config_.my_user_id) {
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(remote.id);
        if (it != sessions_.end()) {
            return it->second;
        }
    }

    PeerSession::Callbacks cb;
    cb.on_send_sdp = [this](const rocc::SdpMessagePayload& sdp) {
        if (signaling_) {
            signaling_->SendRoccSdp(sdp);
        }
    };
    cb.on_send_ice = [this](const rocc::IceMessagePayload& ice) {
        if (signaling_) {
            signaling_->SendRoccIce(ice);
        }
    };
    cb.on_km_event = [this](const std::string& pid,
                            const std::string& label,
                            const std::string& payload) {
        if (km_sink_) {
            km_sink_->OnKmEvent(pid, label, payload);
        }
    };
    cb.on_stats = [](const PeerSessionStats& stats) {
        std::cout << "[Stats:" << stats.participant_id << "]"
                  << " res=" << stats.frame_width << "x" << stats.frame_height
                  << " fps=" << std::fixed << std::setprecision(1) << stats.frames_per_second
                  << " enc=" << stats.frames_encoded
                  << " bytes=" << stats.bytes_sent
                  << " rttMs=" << stats.current_rtt_ms
                  << " bweKbps=" << static_cast<long>(stats.available_outgoing_bitrate_bps / 1000.0)
                  << " lost=" << stats.packets_lost
                  << " limit=" << (stats.quality_limitation_reason.empty() ? "none" : stats.quality_limitation_reason)
                  << " impl=" << (stats.encoder_implementation.empty() ? "?" : stats.encoder_implementation)
                  << std::endl;
    };
    if (remote_renderer_) {
        cb.on_remote_video_track = [this](const std::string&,
                                          webrtc::scoped_refptr<webrtc::VideoTrackInterface> track) {
            if (remote_renderer_ && track) {
                track->AddOrUpdateSink(remote_renderer_, webrtc::VideoSinkWants());
            }
        };
    }

    auto session = std::make_shared<PeerSession>(
        config_.my_user_id,
        config_.my_unique_name,
        remote,
        config_.stream,
        signaling_thread_.get(),
        std::move(cb));

    auto ice_servers = BuildIceServers();
    if (!session->Initialize(peer_connection_factory_, local_video_track_, ice_servers,
                             config_.force_relay, initiate_offer)) {
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto [it, inserted] = sessions_.emplace(remote.id, session);
        if (!inserted) {
            session->Close();
            return it->second;
        }
    }
    return session;
}

void WebRtcClient::OnRoccAuthenticated(const rocc::AuthResponsePayload& auth) {
    if (!initialized_) return;

    std::unordered_set<std::string> current_participant_ids;
    for (const auto& p : auth.participants) {
        current_participant_ids.insert(p.id);
    }

    std::vector<std::shared_ptr<PeerSession>> stale_sessions;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        if (!auth.user_id.empty()) {
            config_.my_user_id = auth.user_id;
        }
        rocc_ice_servers_ = auth.ice_servers;

        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (current_participant_ids.find(it->first) == current_participant_ids.end()) {
                stale_sessions.push_back(it->second);
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (auto& s : stale_sessions) {
        if (s) s->Close();
    }

    std::cout << "[WebRTC] Authenticated as userId=" << config_.my_user_id
              << ", sessionId=" << auth.session_id
              << ", room participants=" << auth.participants.size()
              << ", iceServers=" << auth.ice_servers.size() << std::endl;

    for (const auto& remote : auth.participants) {
        if (remote.id != config_.my_user_id) {
            GetOrCreateSession(remote, /*initiate_offer=*/true);
        }
    }
}

void WebRtcClient::OnRoccSdp(const rocc::SdpMessagePayload& sdp) {
    if (!initialized_) return;
    // Lazy session creation when a remote participant joins after our AUTH response.
    // Do not race a brand-new local offer ahead of answering an incoming offer.
    const bool should_initiate_offer = (sdp.type != "offer");
    auto session = GetOrCreateSession(sdp.sender, should_initiate_offer);
    if (session) {
        session->HandleRemoteSdp(sdp);
    }
}

void WebRtcClient::OnRoccIce(const rocc::IceMessagePayload& ice) {
    if (!initialized_) return;
    // Lazy creation guarantees ICE candidates arriving ahead of SDP are buffered cleanly.
    auto session = GetOrCreateSession(ice.sender, /*initiate_offer=*/true);
    if (session) {
        session->HandleRemoteIceCandidate(ice.ice_candidate);
    }
}

void WebRtcClient::OnParticipantDisconnected(const std::string& participant_id) {
    std::shared_ptr<PeerSession> session;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(participant_id);
        if (it != sessions_.end()) {
            session = std::move(it->second);
            sessions_.erase(it);
        }
    }
    if (session) {
        std::cout << "[WebRTC] Participant disconnected; closing session " << participant_id << std::endl;
        session->Close();
    }
}

void WebRtcClient::StartCall() {
    rocc::ParticipantInfo legacy{"legacy-peer", "LegacyPeer"};
    GetOrCreateSession(legacy, /*initiate_offer=*/true);
}

void WebRtcClient::OnRemoteSdp(const std::string& type, const std::string& sdp) {
    rocc::SdpMessagePayload payload;
    payload.type = type;
    payload.sdp = sdp;
    payload.sender = {"legacy-peer", "LegacyPeer"};
    payload.receiver_id = config_.my_user_id;
    OnRoccSdp(payload);
}

void WebRtcClient::OnRemoteIceCandidate(const std::string& mid,
                                        int mline_index,
                                        const std::string& candidate) {
    rocc::IceMessagePayload payload;
    payload.sender = {"legacy-peer", "LegacyPeer"};
    payload.receiver_id = config_.my_user_id;
    payload.ice_candidate.sdp_mid = mid;
    payload.ice_candidate.sdp_mline_index = mline_index;
    payload.ice_candidate.candidate = candidate;
    OnRoccIce(payload);
}

void WebRtcClient::StatsLoop() {
    const int interval_sec = std::max(1, config_.stream.stats_interval_sec);
    while (!stop_stats_) {
        for (int i = 0; i < interval_sec * 10 && !stop_stats_; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (stop_stats_) break;

        std::vector<std::shared_ptr<PeerSession>> snapshot;
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            snapshot.reserve(sessions_.size());
            for (const auto& [id, s] : sessions_) {
                snapshot.push_back(s);
            }
        }
        for (const auto& s : snapshot) {
            if (s) {
                s->CollectStats();
                s->SendHeartbeatDataChannelMessage("{\"type\":\"HEARTBEAT\"}");
            }
        }
    }
}

} // namespace webrtc_demo
