#include "webrtc_client.h"
#include "rocc_protocol.h"
#include "signaling_client.h"
#include "video_renderer.h"

#ifdef __APPLE__
#include "capture_macos.h"
#endif

#include <chrono>
#include <cmath>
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

std::shared_ptr<ScreencastTrackSource> WebRtcClient::CreateVideoCapturePipeline(
    const std::string& mode,
    size_t index,
    const rocc::VideoStreamConfig& stream_cfg) {
    if (!sdk_client_) return nullptr;

    const bool is_screencast = (mode == "screen") || (mode == "synthetic") ||
                               (mode.empty() && stream_cfg.is_screencast);
    auto vsrc_res = sdk_client_->CreateVideoSource(
        rocc::webrtc::VideoSourceConfig{
            .is_screencast = is_screencast,
            .needs_denoising = false,
        });
    if (!vsrc_res.ok()) {
        std::cerr << "[WebRTC] Failed to create VideoSource: "
                  << vsrc_res.error().message << std::endl;
        return nullptr;
    }

    auto src = std::make_shared<ScreencastTrackSource>(vsrc_res.value());
    std::unique_ptr<ICaptureBackend> backend;
    if (mode == "synthetic") {
        backend = std::make_unique<SyntheticPatternCaptureBackend>();
    } else if (mode == "screen") {
#ifdef __APPLE__
        backend = std::make_unique<MacScreenCaptureBackend>(index);
#elif defined(_WIN32)
        backend = std::make_unique<WinScreenCaptureBackend>(index);
#else
        std::cerr << "[WebRTC] Screen capture (--screen) is currently implemented for macOS and Windows only."
                  << std::endl;
#endif
    } else {
#ifdef __APPLE__
        backend = std::make_unique<MacCameraCaptureBackend>(index);
#elif defined(_WIN32)
        backend = std::make_unique<WinCameraCaptureBackend>(index);
#endif
    }

    if (!src->AttachBackend(std::move(backend),
                            stream_cfg.width,
                            stream_cfg.height,
                            stream_cfg.fps)) {
        if (mode != "synthetic") {
            std::cerr << "[WebRTC] Hardware capture failed; falling back to SyntheticPattern backend."
                      << std::endl;
            if (!src->AttachBackend(std::make_unique<SyntheticPatternCaptureBackend>(),
                                    stream_cfg.width,
                                    stream_cfg.height,
                                    stream_cfg.fps)) {
                std::cerr << "[WebRTC] Fallback synthetic capture also failed!" << std::endl;
                return nullptr;
            }
        } else {
            return nullptr;
        }
    }
    return src;
}

bool WebRtcClient::Initialize(SignalingClient* signaling,
                              std::shared_ptr<VideoRenderer> remote_renderer,
                              std::shared_ptr<VideoRenderer> local_renderer) {
    if (initialized_) {
        return true;
    }
    signaling_ = signaling;
    remote_renderer_ = std::move(remote_renderer);
    local_renderer_ = std::move(local_renderer);

    rocc::webrtc::WebRtcClientConfig sdk_cfg;
    sdk_cfg.enable_audio = true;
    sdk_cfg.enable_video = true;
    sdk_cfg.prefer_hardware_codecs = true;
    sdk_cfg.log.min_level = rocc::webrtc::LogLevel::Warning;

    sdk_client_ = rocc::webrtc::WebRtcClient::Create(sdk_cfg);
    if (!sdk_client_) {
        std::cerr << "[WebRTC] Failed to create rocc::webrtc::WebRtcClient!" << std::endl;
        return false;
    }
    if (auto err = sdk_client_->Initialize(); !err.ok()) {
        std::cerr << "[WebRTC] Failed to initialize rocc::webrtc::WebRtcClient: "
                  << err.message << std::endl;
        return false;
    }

    const std::string initial_mode =
        config_.use_synthetic_capture ? "synthetic"
        : (config_.use_screen_capture ? "screen" : "device");
    const size_t initial_idx =
        config_.use_screen_capture ? config_.screen_display_index : config_.capture_device_index;

    video_source_ = CreateVideoCapturePipeline(initial_mode, initial_idx, config_.stream);
    if (!video_source_) {
        return false;
    }

    const std::string track_id = GenerateUuidV4();
    auto vtrack_res = sdk_client_->CreateVideoTrack(track_id, video_source_->SdkSource());
    if (!vtrack_res.ok()) {
        std::cerr << "[WebRTC] Failed to create local VideoTrack: "
                  << vtrack_res.error().message << std::endl;
        return false;
    }
    local_video_track_ = vtrack_res.value();
    (void)local_video_track_->SetContentHint(rocc::webrtc::VideoContentHint::Detailed);
    (void)local_video_track_->SetEnabled(true);
    if (local_renderer_) {
        local_video_track_->AddViewSink(local_renderer_);
    }

    if (config_.enable_secondary_display && config_.use_screen_capture) {
        secondary_video_source_ = CreateVideoCapturePipeline(
            config_.use_synthetic_capture ? "synthetic" : "screen",
            config_.secondary_display_index,
            config_.secondary_stream);
        if (secondary_video_source_) {
            auto sec_track_res = sdk_client_->CreateVideoTrack(
                "rocc-display2-" + GenerateUuidV4(),
                secondary_video_source_->SdkSource());
            if (sec_track_res.ok()) {
                local_secondary_video_track_ = sec_track_res.value();
                (void)local_secondary_video_track_->SetContentHint(
                    rocc::webrtc::VideoContentHint::Detailed);
                (void)local_secondary_video_track_->SetEnabled(true);
            } else {
                std::cerr << "[WebRTC] Failed to create secondary VideoTrack: "
                          << sec_track_res.error().message << std::endl;
                secondary_video_source_->StopBackend();
                secondary_video_source_.reset();
            }
        }
    }

    if (config_.split_sessions && config_.enable_call_video) {
        call_video_source_ = CreateVideoCapturePipeline(
            config_.use_synthetic_capture ? "synthetic" : "device",
            config_.call_camera_index,
            config_.call_stream);
        if (call_video_source_) {
            auto call_track_res = sdk_client_->CreateVideoTrack(
                "rocc-call-video-" + GenerateUuidV4(),
                call_video_source_->SdkSource());
            if (call_track_res.ok()) {
                local_call_video_track_ = call_track_res.value();
                (void)local_call_video_track_->SetContentHint(rocc::webrtc::VideoContentHint::Fluid);
                (void)local_call_video_track_->SetEnabled(true);
            }
        }
    }

    if (!config_.speaker_device.empty()) {
        const auto spk_err = sdk_client_->SetAudioOutputDevice(config_.speaker_device);
        if (!spk_err.ok()) {
            std::cerr << "[Audio] Speaker selection failed (" << config_.speaker_device
                      << "): " << spk_err.message << std::endl;
        }
    }

    if (config_.enable_audio_track || config_.use_hardware_mic) {
        const bool requested_tone = config_.enable_audio_track && !config_.use_hardware_mic;
        bool use_hw_mic = config_.use_hardware_mic;
        bool mic_unavailable = false;
#ifdef __APPLE__
        if (use_hw_mic && !EnsureMacMicrophonePermission()) {
            std::cerr << "[Audio] macOS Microphone permission denied (TCC) for this process/terminal.\n"
                      << "[Audio] Native mic send is muted (NOT playing 440Hz tone). "
                      << "To send real mic audio: grant Microphone in System Settings -> Privacy & Security -> Microphone "
                      << "or run NativeWebRtcClient from Terminal.app, or launch with --audio for synthetic test tone."
                      << std::endl;
            use_hw_mic = false;
            mic_unavailable = true;
        }
#endif
        rocc::webrtc::AudioSourceConfig acfg;
        acfg.input_mode = use_hw_mic
            ? rocc::webrtc::AudioInputMode::PlatformDevice
            : rocc::webrtc::AudioInputMode::ExternalPcm;
        auto asrc_res = sdk_client_->CreateAudioSource(acfg);
        if (asrc_res.ok()) {
            audio_source_ = asrc_res.value();
            if (use_hw_mic && !config_.mic_device.empty()) {
                const auto mic_err = sdk_client_->SetAudioInputDevice(config_.mic_device);
                if (!mic_err.ok()) {
                    std::cerr << "[Audio] Mic selection failed (" << config_.mic_device
                              << "): " << mic_err.message << ". Native mic send muted."
                              << std::endl;
                    use_hw_mic = false;
                    mic_unavailable = true;
                    (void)sdk_client_->SetUseExternalAudioInput(true);
                }
            }
            auto atrack_res = sdk_client_->CreateAudioTrack("rocc-audio-" + GenerateUuidV4(), audio_source_);
            if (atrack_res.ok()) {
                local_audio_track_ = atrack_res.value();
                (void)local_audio_track_->SetEnabled(!mic_unavailable);
                if (requested_tone && !mic_unavailable) {
                    stop_audio_ = false;
                    audio_thread_ = std::thread(&WebRtcClient::AudioToneLoop, this);
                }
            } else {
                std::cerr << "[WebRTC] Failed to create AudioTrack: "
                          << atrack_res.error().message << std::endl;
            }
        } else {
            std::cerr << "[WebRTC] Failed to create AudioSource: "
                      << asrc_res.error().message << std::endl;
        }
    }

    std::cout << "[WebRTC] SDK v" << rocc::webrtc::GetVersionString()
              << " (" << rocc::webrtc::GetLibWebRtcVersionString() << ") initialized."
              << " mode=" << (config_.split_sessions ? "split-6pc(console+call)" : "unified")
              << " trackId=" << track_id
              << " (" << config_.stream.width << "x" << config_.stream.height
              << "@" << config_.stream.fps << "fps codec=" << config_.stream.codec
              << " audio=" << (local_audio_track_ ? "on" : "off")
              << " maxBps=" << rocc::ComputeTargetBitrateBpsForFps(
                                   config_.stream.width,
                                   config_.stream.height,
                                   config_.stream.fps,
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

    {
        std::lock_guard<std::mutex> audio_lock(audio_control_mutex_);
        stop_audio_ = true;
        if (audio_thread_.joinable()) {
            audio_thread_.join();
        }
    }

    CloseAllSessions();

    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        if (video_source_) {
            video_source_->StopBackend();
            video_source_.reset();
        }
        if (secondary_video_source_) {
            secondary_video_source_->StopBackend();
            secondary_video_source_.reset();
        }
        if (call_video_source_) {
            call_video_source_->StopBackend();
            call_video_source_.reset();
        }
        if (local_video_track_ && local_renderer_) {
            local_video_track_->RemoveViewSink(local_renderer_);
        }
        local_video_track_.reset();
        local_secondary_video_track_.reset();
        local_call_video_track_.reset();
        local_audio_track_.reset();
        audio_source_.reset();
    }

    if (sdk_client_) {
        sdk_client_->Shutdown();
        sdk_client_.reset();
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
                                                              rocc::RoccSessionRole role,
                                                              bool initiate_offer) {
    if (!initialized_ || !sdk_client_ || remote.id.empty()) {
        return nullptr;
    }

    const std::string session_key = rocc::MakeSessionKey(remote.id, role);
    std::string my_uid;
    std::string my_uname;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        if (remote.id == config_.my_user_id) {
            return nullptr;
        }
        auto it = sessions_.find(session_key);
        if (it != sessions_.end()) {
            return it->second;
        }
        my_uid = config_.my_user_id;
        my_uname = config_.my_unique_name;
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
        const std::string role_tag = (stats.role == rocc::RoccSessionRole::Unified)
                                         ? ""
                                         : (":" + rocc::SessionRoleToString(stats.role));
        std::cout << "[Stats:" << stats.participant_id << role_tag << "]"
                  << " res=" << stats.frame_width << "x" << stats.frame_height
                  << " fps=" << std::fixed << std::setprecision(1) << stats.frames_per_second
                  << " enc=" << stats.frames_encoded
                  << " bytes=" << stats.bytes_sent
                  << " rttMs=" << stats.current_rtt_ms
                  << " bweKbps=" << static_cast<long>(stats.available_outgoing_bitrate_bps / 1000.0)
                  << " lost=" << stats.packets_lost
                  << " txAudioBytes=" << stats.audio_bytes_sent
                  << " rxAudioBytes=" << stats.audio_bytes_received
                  << " rxAudioPkts=" << stats.audio_packets_received
                  << " limit=" << (stats.quality_limitation_reason.empty() ? "none" : stats.quality_limitation_reason)
                  << " impl=" << (stats.encoder_implementation.empty() ? "?" : stats.encoder_implementation)
                  << " hw=" << (stats.is_hardware_encoder ? 1 : 0)
                  << std::endl;
    };
    if (remote_renderer_) {
        cb.on_remote_video_track =
            [renderer = remote_renderer_](const std::string&,
                                          std::shared_ptr<rocc::webrtc::VideoTrack> track) {
                if (renderer && track) {
                    track->AddViewSink(renderer);
                }
            };
    }

    const rocc::VideoStreamConfig& stream_cfg =
        (role == rocc::RoccSessionRole::Call) ? config_.call_stream : config_.stream;
    auto session = std::make_shared<PeerSession>(
        std::move(my_uid),
        std::move(my_uname),
        remote,
        stream_cfg,
        std::move(cb),
        role);

    auto ice_servers = BuildIceServers();
    std::shared_ptr<rocc::webrtc::VideoTrack> video_track;
    std::shared_ptr<rocc::webrtc::VideoTrack> secondary_video_track;
    std::shared_ptr<rocc::webrtc::AudioTrack> audio_track;
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        if (role == rocc::RoccSessionRole::Console) {
            video_track = local_video_track_;
            secondary_video_track = local_secondary_video_track_;
        } else if (role == rocc::RoccSessionRole::Call) {
            video_track = local_call_video_track_;
            audio_track = local_audio_track_;
        } else {
            video_track = local_video_track_;
            secondary_video_track = local_secondary_video_track_;
            audio_track = local_audio_track_;
        }
    }
    if (!session->Initialize(*sdk_client_, video_track, audio_track, ice_servers,
                             config_.force_relay, initiate_offer,
                             secondary_video_track, config_.secondary_stream)) {
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto [it, inserted] = sessions_.emplace(session_key, session);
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
            const std::string pid = it->second ? it->second->participant_id() : it->first;
            if (current_participant_ids.find(pid) == current_participant_ids.end()) {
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

    std::string uid_snapshot;
    std::vector<rocc::ParticipantInfo> pending_participants;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        uid_snapshot = config_.my_user_id;
        pending_participants = auth.participants;
    }

    std::cout << "[WebRTC] Authenticated as userId=" << uid_snapshot
              << ", sessionId=" << auth.session_id
              << ", room participants=" << pending_participants.size()
              << ", iceServers=" << auth.ice_servers.size()
              << ", splitSessions=" << (config_.split_sessions ? "true" : "false")
              << std::endl;

    for (const auto& remote : pending_participants) {
        if (remote.id != uid_snapshot) {
            if (config_.split_sessions) {
                GetOrCreateSession(remote, rocc::RoccSessionRole::Console, /*initiate_offer=*/true);
                GetOrCreateSession(remote, rocc::RoccSessionRole::Call, /*initiate_offer=*/true);
            } else {
                GetOrCreateSession(remote, rocc::RoccSessionRole::Unified, /*initiate_offer=*/true);
            }
        }
    }
}

void WebRtcClient::OnRoccSdp(const rocc::SdpMessagePayload& sdp) {
    if (!initialized_) return;
    rocc::RoccSessionRole role = sdp.session_role;
    if (role == rocc::RoccSessionRole::Unified && config_.split_sessions) {
        role = rocc::RoccSessionRole::Console;
    }
    const bool should_initiate_offer = (sdp.type != "offer");
    auto session = GetOrCreateSession(sdp.sender, role, should_initiate_offer);
    if (session) {
        session->HandleRemoteSdp(sdp);
    }
}

void WebRtcClient::OnRoccIce(const rocc::IceMessagePayload& ice) {
    if (!initialized_) return;
    rocc::RoccSessionRole role = ice.session_role;
    if (role == rocc::RoccSessionRole::Unified && config_.split_sessions) {
        role = rocc::RoccSessionRole::Console;
    }
    auto session = GetOrCreateSession(ice.sender, role, /*initiate_offer=*/false);
    if (session) {
        session->HandleRemoteIceCandidate(ice.ice_candidate);
    }
}

void WebRtcClient::OnParticipantDisconnected(const std::string& participant_id) {
    std::vector<std::shared_ptr<PeerSession>> to_close;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->second && it->second->participant_id() == participant_id) {
                to_close.push_back(std::move(it->second));
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& session : to_close) {
        if (session) {
            std::cout << "[WebRTC] Participant disconnected; closing session "
                      << session->session_key() << std::endl;
            session->Close();
        }
    }
}

void WebRtcClient::StartCall() {
    rocc::ParticipantInfo legacy{"legacy-peer", "LegacyPeer"};
    if (config_.split_sessions) {
        GetOrCreateSession(legacy, rocc::RoccSessionRole::Console, /*initiate_offer=*/true);
        GetOrCreateSession(legacy, rocc::RoccSessionRole::Call, /*initiate_offer=*/true);
    } else {
        GetOrCreateSession(legacy, rocc::RoccSessionRole::Unified, /*initiate_offer=*/true);
    }
}

void WebRtcClient::OnRemoteSdp(const std::string& type, const std::string& sdp) {
    rocc::SdpMessagePayload payload;
    payload.type = type;
    payload.sdp = sdp;
    payload.sender = {"legacy-peer", "LegacyPeer"};
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        payload.receiver_id = config_.my_user_id;
    }
    OnRoccSdp(payload);
}

void WebRtcClient::OnRemoteIceCandidate(const std::string& mid,
                                        int mline_index,
                                        const std::string& candidate) {
    rocc::IceMessagePayload payload;
    payload.sender = {"legacy-peer", "LegacyPeer"};
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        payload.receiver_id = config_.my_user_id;
    }
    payload.ice_candidate.sdp_mid = mid;
    payload.ice_candidate.sdp_mline_index = mline_index;
    payload.ice_candidate.candidate = candidate;
    OnRoccIce(payload);
}

void WebRtcClient::AudioToneLoop() {
    constexpr int kSampleRate = 48000;
    constexpr size_t kFrames = 480; // 10ms
    std::vector<int16_t> pcm(kFrames);
    double phase = 0.0;
    const double phase_inc = 2.0 * 3.14159265358979323846 *
                             static_cast<double>(std::max(100, config_.audio_tone_hz)) /
                             static_cast<double>(kSampleRate);
    auto next_tick = std::chrono::steady_clock::now();

    while (!stop_audio_) {
        for (size_t i = 0; i < kFrames; ++i) {
            pcm[i] = static_cast<int16_t>(std::sin(phase) * 8000.0);
            phase += phase_inc;
            if (phase >= 2.0 * 3.14159265358979323846) {
                phase -= 2.0 * 3.14159265358979323846;
            }
        }
        std::shared_ptr<rocc::webrtc::AudioSource> src;
        {
            std::lock_guard<std::mutex> lock(media_mutex_);
            src = audio_source_;
        }
        if (src) {
            (void)src->PushPcm16(pcm.data(), kSampleRate, 1, kFrames);
        }
        next_tick += std::chrono::milliseconds(10);
        std::this_thread::sleep_until(next_tick);
    }
}

bool WebRtcClient::SetVideoEnabled(bool enabled) {
    std::shared_ptr<rocc::webrtc::VideoTrack> track;
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        track = local_video_track_;
    }
    if (!track) return false;
    const auto err = track->SetEnabled(enabled);
    std::cout << "[MediaControl] Video track " << (enabled ? "enabled" : "muted")
              << (err.ok() ? "" : " (warn: " + err.message + ")") << std::endl;
    return err.ok();
}

bool WebRtcClient::SetAudioEnabled(bool enabled) {
    std::shared_ptr<rocc::webrtc::AudioTrack> track;
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        track = local_audio_track_;
    }
    if (!track) {
        std::cerr << "[MediaControl] Audio track is not enabled (launch with --audio)." << std::endl;
        return false;
    }
    const auto err = track->SetEnabled(enabled);
    std::cout << "[MediaControl] Audio track " << (enabled ? "enabled" : "muted")
              << (err.ok() ? "" : " (warn: " + err.message + ")") << std::endl;
    return err.ok();
}

bool WebRtcClient::SetAudioInputDevice(const std::string& device_id_or_index) {
    if (!initialized_ || !sdk_client_) return false;
    std::lock_guard<std::mutex> audio_lock(audio_control_mutex_);
    stop_audio_ = true;
    if (audio_thread_.joinable()) {
        audio_thread_.join();
    }
    const auto err = sdk_client_->SetAudioInputDevice(device_id_or_index);
    std::cout << "[MediaControl] Microphone -> '" << device_id_or_index << "' "
              << (err.ok() ? "ok" : ("failed: " + err.message)) << std::endl;
    return err.ok();
}

bool WebRtcClient::SetAudioOutputDevice(const std::string& device_id_or_index) {
    if (!initialized_ || !sdk_client_) return false;
    const auto err = sdk_client_->SetAudioOutputDevice(device_id_or_index);
    std::cout << "[MediaControl] Speaker -> '" << device_id_or_index << "' "
              << (err.ok() ? "ok" : ("failed: " + err.message)) << std::endl;
    return err.ok();
}

bool WebRtcClient::UseAudioToneInput() {
    if (!initialized_ || !sdk_client_) return false;
    std::lock_guard<std::mutex> audio_lock(audio_control_mutex_);
    {
        std::lock_guard<std::mutex> media_lock(media_mutex_);
        if (!audio_source_) {
            std::cerr << "[MediaControl] Cannot switch to tone input: audio track was not enabled at startup (--audio)."
                      << std::endl;
            return false;
        }
    }
    const auto err = sdk_client_->SetUseExternalAudioInput(true);
    if (!err.ok()) return false;
    {
        std::lock_guard<std::mutex> media_lock(media_mutex_);
        if (local_audio_track_) {
            (void)local_audio_track_->SetEnabled(true);
        }
    }
    if (!audio_thread_.joinable()) {
        stop_audio_ = false;
        audio_thread_ = std::thread(&WebRtcClient::AudioToneLoop, this);
    }
    std::cout << "[MediaControl] Audio input switched to synthetic "
              << config_.audio_tone_hz << "Hz tone" << std::endl;
    return true;
}

bool WebRtcClient::SetParticipantAudioMuted(const std::string& participant_id, bool muted) {
    std::vector<std::shared_ptr<PeerSession>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (const auto& [key, s] : sessions_) {
            if (s && s->participant_id() == participant_id) {
                snapshot.push_back(s);
            }
        }
    }
    bool any = false;
    for (const auto& s : snapshot) {
        if (s && s->SetRemoteAudioMuted(muted)) {
            any = true;
        }
    }
    std::cout << "[MediaControl] Remote audio for participant '" << participant_id << "' -> "
              << (muted ? "muted" : "unmuted") << (any ? "" : " (no active remote audio track)")
              << std::endl;
    return any;
}

bool WebRtcClient::SwitchVideoSource(const std::string& mode, size_t index) {
    if (!initialized_ || !sdk_client_) return false;
    auto new_src = CreateVideoCapturePipeline(mode, index, config_.stream);
    if (!new_src) return false;

    const std::string track_id = "rocc-video-" + GenerateUuidV4();
    auto track_res = sdk_client_->CreateVideoTrack(track_id, new_src->SdkSource());
    if (!track_res.ok()) {
        new_src->StopBackend();
        std::cerr << "[MediaControl] CreateVideoTrack failed: "
                  << track_res.error().message << std::endl;
        return false;
    }
    auto new_track = track_res.value();
    (void)new_track->SetContentHint(rocc::webrtc::VideoContentHint::Detailed);
    (void)new_track->SetEnabled(true);
    if (local_renderer_) {
        new_track->AddViewSink(local_renderer_);
    }

    std::vector<std::shared_ptr<PeerSession>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (const auto& [id, s] : sessions_) {
            if (s && s->role() != rocc::RoccSessionRole::Call) {
                snapshot.push_back(s);
            }
        }
    }
    for (const auto& s : snapshot) {
        if (s) (void)s->ReplaceVideoTrack(new_track);
    }

    std::shared_ptr<ScreencastTrackSource> old_src;
    std::shared_ptr<rocc::webrtc::VideoTrack> old_track;
    {
        std::lock_guard<std::mutex> lock(media_mutex_);
        old_src = std::move(video_source_);
        old_track = std::move(local_video_track_);
        video_source_ = std::move(new_src);
        local_video_track_ = std::move(new_track);
    }
    if (old_track && local_renderer_) old_track->RemoveViewSink(local_renderer_);
    if (old_src) old_src->StopBackend();

    std::cout << "[MediaControl] Live switched video source -> " << mode
              << " via RtpSender::SetTrack()" << std::endl;
    return true;
}

bool WebRtcClient::SetLiveMaxBitrate(int max_bitrate_bps, rocc::RoccSessionRole role_filter) {
    if (!initialized_) return false;
    std::vector<std::shared_ptr<PeerSession>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (const auto& [id, s] : sessions_) {
            if (s && (role_filter == rocc::RoccSessionRole::Unified || s->role() == role_filter)) {
                snapshot.push_back(s);
            }
        }
    }
    for (const auto& s : snapshot) {
        if (s) (void)s->UpdateMaxBitrate(max_bitrate_bps);
    }
    std::cout << "[MediaControl] Live updated max bitrate -> " << max_bitrate_bps
              << " bps (role=" << rocc::SessionRoleToString(role_filter)
              << ") via RtpSender::SetEncodingConfig()" << std::endl;
    return true;
}

bool WebRtcClient::RestartIce(const std::string& participant_id, rocc::RoccSessionRole role) {
    if (!initialized_) return false;
    std::shared_ptr<PeerSession> target;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        const std::string key = rocc::MakeSessionKey(participant_id, role);
        auto it = sessions_.find(key);
        if (it != sessions_.end()) {
            target = it->second;
        }
    }
    return target ? target->RestartIce() : false;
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
            }
        }
    }
}

} // namespace webrtc_demo
