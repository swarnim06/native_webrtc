#include <gtest/gtest.h>

#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#include <mach/mach.h>
#endif

#if defined(__linux__)
#include <cstdio>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace {

using namespace rocc::webrtc;

class LoopbackObserver : public PeerConnectionObserver {
public:
    void SetRemotePeer(std::weak_ptr<PeerConnection> remote) {
        std::lock_guard<std::mutex> lock(mu_);
        remote_ = std::move(remote);
    }

    void MarkRemoteReady() {
        std::shared_ptr<PeerConnection> peer;
        std::vector<IceCandidate> to_flush;
        {
            std::lock_guard<std::mutex> lock(mu_);
            remote_ready_ = true;
            peer = remote_.lock();
            to_flush.swap(pending_candidates_);
        }
        if (peer) {
            for (const auto& cand : to_flush) {
                ApplyCandidate(peer, cand);
            }
        }
    }

    void OnIceCandidate(const IceCandidate& candidate) override {
        std::shared_ptr<PeerConnection> peer;
        {
            std::lock_guard<std::mutex> lock(mu_);
            candidates_emitted_.push_back(candidate.candidate);
            if (!remote_ready_) {
                pending_candidates_.push_back(candidate);
                return;
            }
            peer = remote_.lock();
        }
        if (peer) {
            ApplyCandidate(peer, candidate);
        }
    }

    void OnSignalingStateChanged(SignalingState state) override {
        std::lock_guard<std::mutex> lock(mu_);
        signaling_state_ = state;
    }

    void OnIceConnectionStateChanged(IceConnectionState state) override {
        std::lock_guard<std::mutex> lock(mu_);
        ice_state_ = state;
    }

    void OnIceGatheringStateChanged(IceGatheringState state) override {
        std::lock_guard<std::mutex> lock(mu_);
        gathering_state_ = state;
    }

    void OnConnectionStateChanged(PeerConnectionState state) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            state_ = state;
        }
        cv_.notify_all();
    }

    void OnError(const Error& error) override {
        std::lock_guard<std::mutex> lock(mu_);
        errors_.push_back(error.message);
    }

    void OnDataChannelStateChanged(const std::string& label, bool is_open) override {
        if (label == "interop" && is_open) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                dc_open_ = true;
            }
            cv_.notify_all();
        }
    }

    void OnDataChannelMessage(const std::string& label, const std::string& message) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            messages_.emplace_back(label + ":" + message);
        }
        cv_.notify_all();
    }

    void AttachRemoteVideoSink(std::shared_ptr<VideoSink> sink) {
        std::lock_guard<std::mutex> lock(mu_);
        remote_video_sink_ = std::move(sink);
    }

    void OnTrack(const RemoteTrackInfo& info) override {
        std::shared_ptr<VideoSink> sink;
        {
            std::lock_guard<std::mutex> lock(mu_);
            remote_tracks_.push_back(info);
            sink = remote_video_sink_;
        }
        if (info.video_track && sink) {
            info.video_track->AddSink(sink);
        }
        cv_.notify_all();
    }

    bool WaitRemoteTracks(size_t count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&]() { return remote_tracks_.size() >= count; });
    }

    std::vector<RemoteTrackInfo> RemoteTracks() const {
        std::lock_guard<std::mutex> lock(mu_);
        return remote_tracks_;
    }

    bool WaitConnected(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&]() {
            return state_ == PeerConnectionState::Connected;
        });
    }

    bool WaitDataChannelOpen(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&]() { return dc_open_; });
    }

    bool WaitMessage(const std::string& expected, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&]() {
            for (const auto& m : messages_) {
                if (m == expected) return true;
            }
            return false;
        });
    }

    std::string DebugSummary(const char* name) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::string out = std::string(name) + " state=" + ToString(state_) +
                          " ice=" + ToString(ice_state_) +
                          " gathering=" + ToString(gathering_state_) +
                          " signaling=" + ToString(signaling_state_) +
                          " emitted=" + std::to_string(candidates_emitted_.size()) +
                          " added_ok=" + std::to_string(candidates_added_) +
                          " pending=" + std::to_string(pending_candidates_.size()) +
                          " errors=" + std::to_string(errors_.size());
        for (const auto& c : candidates_emitted_) {
            out += "\n  cand: " + c;
        }
        for (const auto& e : errors_) {
            out += "\n  err: " + e;
        }
        return out;
    }

private:
    void ApplyCandidate(const std::shared_ptr<PeerConnection>& peer, const IceCandidate& cand) {
        Error err = peer->AddIceCandidate(cand);
        std::lock_guard<std::mutex> lock(mu_);
        if (err.ok()) {
            ++candidates_added_;
        } else {
            errors_.push_back("AddIceCandidate(" + cand.candidate + "): " + err.message);
        }
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::weak_ptr<PeerConnection> remote_;
    bool remote_ready_{false};
    SignalingState signaling_state_{SignalingState::Stable};
    IceConnectionState ice_state_{IceConnectionState::New};
    IceGatheringState gathering_state_{IceGatheringState::New};
    PeerConnectionState state_{PeerConnectionState::New};
    bool dc_open_{false};
    int candidates_added_{0};
    std::vector<IceCandidate> pending_candidates_;
    std::vector<std::string> candidates_emitted_;
    std::vector<std::string> errors_;
    std::vector<std::string> messages_;
    std::shared_ptr<VideoSink> remote_video_sink_;
    std::vector<RemoteTrackInfo> remote_tracks_;
};

class DecodedVideoRecorder final : public VideoSink {
public:
    void OnFrame(const VideoFrame& frame) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++frame_count_;
            last_width_ = frame.width;
            last_height_ = frame.height;
        }
        cv_.notify_all();
    }

    int Count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return frame_count_;
    }

    int LastWidth() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_width_;
    }

    int LastHeight() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_height_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int frame_count_{0};
    int last_width_{0};
    int last_height_{0};
};

void RunOfferAnswerExchange(const std::shared_ptr<PeerConnection>& offerer,
                            const std::shared_ptr<LoopbackObserver>& offer_obs,
                            const std::shared_ptr<PeerConnection>& answerer,
                            const std::shared_ptr<LoopbackObserver>& answer_obs,
                            std::string* out_offer_sdp = nullptr) {
    std::promise<Result<SessionDescription>> offer_p;
    auto offer_f = offer_p.get_future();
    offerer->CreateOffer([&](Result<SessionDescription> res) { offer_p.set_value(std::move(res)); });
    auto offer_res = offer_f.get();
    ASSERT_TRUE(offer_res.ok()) << offer_res.error().message;
    if (out_offer_sdp) *out_offer_sdp = offer_res.value().sdp;

    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future();
        auto f2 = p2.get_future();
        offerer->SetLocalDescription(offer_res.value(), [&](Error e) { p1.set_value(std::move(e)); });
        answerer->SetRemoteDescription(offer_res.value(), [&](Error e) { p2.set_value(std::move(e)); });
        ASSERT_TRUE(f1.get().ok());
        ASSERT_TRUE(f2.get().ok());
        offer_obs->MarkRemoteReady();
    }

    std::promise<Result<SessionDescription>> ans_p;
    auto ans_f = ans_p.get_future();
    answerer->CreateAnswer([&](Result<SessionDescription> res) { ans_p.set_value(std::move(res)); });
    auto ans_res = ans_f.get();
    ASSERT_TRUE(ans_res.ok()) << ans_res.error().message;

    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future();
        auto f2 = p2.get_future();
        answerer->SetLocalDescription(ans_res.value(), [&](Error e) { p2.set_value(std::move(e)); });
        offerer->SetRemoteDescription(ans_res.value(), [&](Error e) { p1.set_value(std::move(e)); });
        ASSERT_TRUE(f2.get().ok());
        ASSERT_TRUE(f1.get().ok());
        answer_obs->MarkRemoteReady();
    }
}

class CountingObserver : public PeerConnectionObserver {
public:
    explicit CountingObserver(std::atomic<int>& counter) : counter_(counter) {}

    void OnSignalingStateChanged(SignalingState) override { ++counter_; }
    void OnIceConnectionStateChanged(IceConnectionState) override { ++counter_; }
    void OnConnectionStateChanged(PeerConnectionState) override { ++counter_; }
    void OnIceCandidate(const IceCandidate&) override { ++counter_; }

private:
    std::atomic<int>& counter_;
};

TEST(SdkIntegrationTest, RepeatedInitializeAndShutdownWithLogSink) {
    for (int i = 0; i < 3; ++i) {
        std::atomic<int> log_count{0};
        WebRtcClientConfig cfg;
        cfg.log.min_level = LogLevel::Debug;
        cfg.log.sink = [&](LogLevel, const std::string&) { ++log_count; };

        auto client = WebRtcClient::Create(cfg);
        ASSERT_TRUE(client->Initialize().ok());
        EXPECT_TRUE(client->IsInitialized());
        EXPECT_EQ(client->ActivePeerConnectionCount(), 0u);
        client->Shutdown();
        EXPECT_FALSE(client->IsInitialized());
        EXPECT_GT(log_count.load(), 0);
    }
}

TEST(SdkIntegrationTest, LoopbackOfferAnswerIceExchangeAndIceRestart) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::Warning;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();

    auto r1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1);
    auto r2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2);
    ASSERT_TRUE(r1.ok());
    ASSERT_TRUE(r2.ok());
    auto pc1 = r1.value();
    auto pc2 = r2.value();
    EXPECT_EQ(client->ActivePeerConnectionCount(), 2u);

    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    ASSERT_TRUE(pc1->CreateDataChannel("interop").ok());

    // 1. Create Offer on pc1
    std::promise<Result<SessionDescription>> offer_p;
    auto offer_f = offer_p.get_future();
    pc1->CreateOffer([&](Result<SessionDescription> res) { offer_p.set_value(std::move(res)); });
    auto offer_res = offer_f.get();
    ASSERT_TRUE(offer_res.ok()) << offer_res.error().message;

    auto extract_ufrag = [](const std::string& sdp) {
        auto pos = sdp.find("a=ice-ufrag:");
        if (pos == std::string::npos) return std::string{};
        auto end = sdp.find('\n', pos);
        return sdp.substr(pos, end - pos);
    };
    const std::string initial_ufrag = extract_ufrag(offer_res.value().sdp);

    // 2. Apply Offer locally & remotely
    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future();
        auto f2 = p2.get_future();
        pc1->SetLocalDescription(offer_res.value(), [&](Error e) { p1.set_value(std::move(e)); });
        pc2->SetRemoteDescription(offer_res.value(), [&](Error e) { p2.set_value(std::move(e)); });
        ASSERT_TRUE(f1.get().ok());
        ASSERT_TRUE(f2.get().ok());
        obs1->MarkRemoteReady();
    }

    // 3. Create Answer on pc2 and apply both sides
    std::promise<Result<SessionDescription>> ans_p;
    auto ans_f = ans_p.get_future();
    pc2->CreateAnswer([&](Result<SessionDescription> res) { ans_p.set_value(std::move(res)); });
    auto ans_res = ans_f.get();
    ASSERT_TRUE(ans_res.ok()) << ans_res.error().message;

    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future();
        auto f2 = p2.get_future();
        pc2->SetLocalDescription(ans_res.value(), [&](Error e) { p2.set_value(std::move(e)); });
        pc1->SetRemoteDescription(ans_res.value(), [&](Error e) { p1.set_value(std::move(e)); });
        ASSERT_TRUE(f2.get().ok());
        ASSERT_TRUE(f1.get().ok());
        obs2->MarkRemoteReady();
    }

    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)))
        << obs1->DebugSummary("pc1") << "\n"
        << obs2->DebugSummary("pc2");
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)))
        << obs1->DebugSummary("pc1") << "\n"
        << obs2->DebugSummary("pc2");
    ASSERT_TRUE(obs1->WaitDataChannelOpen(std::chrono::seconds(5)))
        << obs1->DebugSummary("pc1") << "\n"
        << obs2->DebugSummary("pc2");

    // 4. Verify DataChannel bidirectional & binary traffic + buffered amount
    EXPECT_GE(pc1->GetDataChannelBufferedAmount("interop"), 0);
    ASSERT_TRUE(pc1->SendData("interop", "ping").ok());
    ASSERT_TRUE(obs2->WaitMessage("interop:ping", std::chrono::seconds(5)));
    ASSERT_TRUE(pc2->SendData("interop", "pong", /*binary=*/true).ok());
    ASSERT_TRUE(obs1->WaitMessage("interop:pong", std::chrono::seconds(5)));

    // 5. Verify ICE restart changes ice-ufrag
    ASSERT_TRUE(pc1->RestartIce().ok());
    std::promise<Result<SessionDescription>> restart_p;
    auto restart_f = restart_p.get_future();
    pc1->CreateOffer(
        [&](Result<SessionDescription> res) { restart_p.set_value(std::move(res)); },
        /*ice_restart=*/true);
    auto restart_res = restart_f.get();
    ASSERT_TRUE(restart_res.ok());
    EXPECT_NE(extract_ufrag(restart_res.value().sdp), initial_ufrag);

    pc1->Close();
    pc2->Close();
    EXPECT_EQ(client->ActivePeerConnectionCount(), 0u);
    client->Shutdown();
}

TEST(SdkIntegrationTest, NoCallbacksAfterObserverDestroyedAndCleanShutdown) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    std::atomic<int> callback_count{0};
    auto obs = std::make_shared<CountingObserver>(callback_count);
    auto pc_res = client->CreatePeerConnection(PeerConnectionConfig{}, obs);
    ASSERT_TRUE(pc_res.ok());
    auto pc = pc_res.value();

    auto extra1 = client->CreatePeerConnection(PeerConnectionConfig{});
    auto extra2 = client->CreatePeerConnection(PeerConnectionConfig{});
    ASSERT_TRUE(extra1.ok());
    ASSERT_TRUE(extra2.ok());
    EXPECT_EQ(client->ActivePeerConnectionCount(), 3u);

    // Drop observer before triggering SDP & Close.
    obs.reset();
    const int count_at_drop = callback_count.load();

    ASSERT_TRUE(pc->CreateDataChannel("dc").ok());
    std::promise<Result<SessionDescription>> offer_p;
    auto offer_f = offer_p.get_future();
    pc->CreateOffer([&](Result<SessionDescription> res) { offer_p.set_value(std::move(res)); });
    auto offer_res = offer_f.get();
    ASSERT_TRUE(offer_res.ok());

    std::promise<Error> set_p;
    auto set_f = set_p.get_future();
    pc->SetLocalDescription(offer_res.value(), [&](Error e) { set_p.set_value(std::move(e)); });
    ASSERT_TRUE(set_f.get().ok());

    client->Shutdown();
    EXPECT_EQ(callback_count.load(), count_at_drop);
    EXPECT_TRUE(pc->IsClosed());
    EXPECT_TRUE(extra1.value()->IsClosed());
    EXPECT_TRUE(extra2.value()->IsClosed());
    EXPECT_EQ(client->ActivePeerConnectionCount(), 0u);
}

TEST(SdkIntegrationTest, LoopbackVideoAndAudioTracksDeliverDecodedFrames) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();
    auto remote_sink = std::make_shared<DecodedVideoRecorder>();
    obs2->AttachRemoteVideoSink(remote_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource().value();
    auto vtrack = client->CreateVideoTrack("cam-loopback", vsrc).value();
    auto asrc = client->CreateAudioSource().value();
    auto atrack = client->CreateAudioTrack("mic-loopback", asrc).value();

    auto vsender_res = pc1->AddTrack(vtrack, {"media-stream"});
    ASSERT_TRUE(vsender_res.ok()) << vsender_res.error().message;
    auto asender_res = pc1->AddTrack(atrack, {"media-stream"});
    ASSERT_TRUE(asender_res.ok()) << asender_res.error().message;

    RtpEncodingConfig enc;
    enc.max_bitrate_bps = 800'000;
    enc.min_bitrate_bps = 100'000;
    enc.max_framerate = 30.0;
    ASSERT_TRUE(vsender_res.value()->SetEncodingConfig(enc).ok());
    for (const auto& tx : pc1->GetTransceivers()) {
        if (tx && tx->Kind() == MediaKind::Video) {
            ASSERT_TRUE(tx->SetCodecPreferences({"H264"}).ok());
        }
    }

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);

    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)))
        << obs1->DebugSummary("pc1") << "\n"
        << obs2->DebugSummary("pc2");
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)))
        << obs1->DebugSummary("pc1") << "\n"
        << obs2->DebugSummary("pc2");
    ASSERT_TRUE(obs2->WaitRemoteTracks(2, std::chrono::seconds(5)));

    bool saw_video = false;
    bool saw_audio = false;
    for (const auto& info : obs2->RemoteTracks()) {
        EXPECT_NE(info.track, nullptr);
        EXPECT_NE(info.receiver, nullptr);
        EXPECT_NE(info.transceiver, nullptr);
        if (info.kind == MediaKind::Video && info.video_track) saw_video = true;
        if (info.kind == MediaKind::Audio && info.audio_track) saw_audio = true;
    }
    EXPECT_TRUE(saw_video);
    EXPECT_TRUE(saw_audio);

    // Push BGRA pattern frames until remote VideoSink receives decoded frames.
    auto frame = VideoFrame::CreatePacked(PixelFormat::BGRA, 160, 120, 0);
    std::vector<int16_t> pcm(480);
    for (int k = 0; k < 480; ++k) {
        pcm[k] = static_cast<int16_t>(((k % 109) < 54) ? 6000 : -6000);
    }
    for (int i = 1; i <= 90 && remote_sink->Count() < 2; ++i) {
        frame.timestamp_us = static_cast<int64_t>(i) * 33'000;
        uint8_t* px = frame.MutablePlaneY();
        for (int p = 0; p < frame.width * frame.height; ++p) {
            px[p * 4 + 0] = static_cast<uint8_t>((p + i * 11) % 255);
            px[p * 4 + 1] = static_cast<uint8_t>((p / 160 + i * 7) % 255);
            px[p * 4 + 2] = 200;
            px[p * 4 + 3] = 255;
        }
        ASSERT_TRUE(vsrc->PushFrame(frame).ok());
        for (int a = 0; a < 3; ++a) {
            ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    // Keep pushing continuous 10ms audio frames briefly so Opus packets transmit and arrive.
    for (int a = 0; a < 40; ++a) {
        ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    EXPECT_GE(vsrc->DeliveredFrames(), 1u);
    EXPECT_GE(asrc->DeliveredSamples(), 480u);
    EXPECT_GE(remote_sink->Count(), 1);
    EXPECT_EQ(remote_sink->LastWidth(), 160);
    EXPECT_EQ(remote_sink->LastHeight(), 120);

    std::promise<PeerStatsSummary> tx_stats_p;
    auto tx_stats_f = tx_stats_p.get_future();
    pc1->GetStatsSummary([&](const PeerStatsSummary& s) { tx_stats_p.set_value(s); });
    ASSERT_EQ(tx_stats_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const PeerStatsSummary tx_stats = tx_stats_f.get();

    std::promise<PeerStatsSummary> rx_stats_p;
    auto rx_stats_f = rx_stats_p.get_future();
    pc2->GetStatsSummary([&](const PeerStatsSummary& s) { rx_stats_p.set_value(s); });
    ASSERT_EQ(rx_stats_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const PeerStatsSummary rx_stats = rx_stats_f.get();

    EXPECT_GT(tx_stats.bytes_sent, 0u);
    EXPECT_FALSE(tx_stats.encoder_implementation.empty());
    std::cout << "[LoopbackStats] encoder_implementation=" << tx_stats.encoder_implementation
              << " is_hardware_encoder=" << (tx_stats.is_hardware_encoder ? "true" : "false")
              << " bytes_sent=" << tx_stats.bytes_sent
              << " frames_encoded=" << tx_stats.frames_encoded << std::endl;
#ifdef __APPLE__
    EXPECT_TRUE(tx_stats.is_hardware_encoder)
        << "Expected hardware VideoToolbox encoder, got: " << tx_stats.encoder_implementation;
#endif
    EXPECT_GT(tx_stats.audio_packets_sent, 0u)
        << "tx audio_bytes_sent=" << tx_stats.audio_bytes_sent;
    EXPECT_GT(tx_stats.audio_bytes_sent, 0u);
    EXPECT_GT(rx_stats.audio_packets_received, 0u)
        << "rx audio_bytes_received=" << rx_stats.audio_bytes_received;
    EXPECT_GT(rx_stats.audio_bytes_received, 0u);

    EXPECT_TRUE(vtrack->SetEnabled(false).ok());
    EXPECT_TRUE(pc1->RemoveTrack(vsender_res.value()).ok());

    pc1->Close();
    pc2->Close();
    client->Shutdown();
}

void RunVideoCodecLoopbackTest(const std::string& codec_name,
                               bool expect_hardware_on_apple) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();
    auto remote_sink = std::make_shared<DecodedVideoRecorder>();
    obs2->AttachRemoteVideoSink(remote_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource().value();
    auto vtrack = client->CreateVideoTrack("cam-codec", vsrc).value();
    auto vsender_res = pc1->AddTrack(vtrack, {"media-stream"});
    ASSERT_TRUE(vsender_res.ok()) << vsender_res.error().message;

    RtpEncodingConfig enc;
    enc.max_bitrate_bps = 1'200'000;
    enc.min_bitrate_bps = 150'000;
    enc.max_framerate = 30.0;
    ASSERT_TRUE(vsender_res.value()->SetEncodingConfig(enc).ok());
    for (const auto& tx : pc1->GetTransceivers()) {
        if (tx && tx->Kind() == MediaKind::Video) {
            ASSERT_TRUE(tx->SetCodecPreferences({codec_name}).ok());
        }
    }

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteTracks(1, std::chrono::seconds(5)));

    auto frame = VideoFrame::CreatePacked(PixelFormat::BGRA, 160, 120, 0);
    for (int i = 1; i <= 90 && remote_sink->Count() < 2; ++i) {
        frame.timestamp_us = static_cast<int64_t>(i) * 33'000;
        uint8_t* px = frame.MutablePlaneY();
        for (int p = 0; p < frame.width * frame.height; ++p) {
            px[p * 4 + 0] = static_cast<uint8_t>((p + i * 11) % 255);
            px[p * 4 + 1] = static_cast<uint8_t>((p / 160 + i * 7) % 255);
            px[p * 4 + 2] = 200;
            px[p * 4 + 3] = 255;
        }
        ASSERT_TRUE(vsrc->PushFrame(frame).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    EXPECT_GE(remote_sink->Count(), 1) << "codec=" << codec_name;
    EXPECT_EQ(remote_sink->LastWidth(), 160);
    EXPECT_EQ(remote_sink->LastHeight(), 120);

    std::promise<PeerStatsSummary> tx_stats_p;
    auto tx_stats_f = tx_stats_p.get_future();
    pc1->GetStatsSummary([&](const PeerStatsSummary& s) { tx_stats_p.set_value(s); });
    ASSERT_EQ(tx_stats_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const PeerStatsSummary tx_stats = tx_stats_f.get();

    EXPECT_GT(tx_stats.bytes_sent, 0u);
    EXPECT_FALSE(tx_stats.encoder_implementation.empty());
    std::cout << "[LoopbackStats:" << codec_name << "] encoder_implementation="
              << tx_stats.encoder_implementation
              << " is_hardware_encoder=" << (tx_stats.is_hardware_encoder ? "true" : "false")
              << " frames_encoded=" << tx_stats.frames_encoded
              << " decoded=" << remote_sink->Count() << std::endl;
#ifdef __APPLE__
    EXPECT_EQ(tx_stats.is_hardware_encoder, expect_hardware_on_apple)
        << "codec=" << codec_name << " impl=" << tx_stats.encoder_implementation;
#else
    (void)expect_hardware_on_apple;
#endif

    pc1->Close();
    pc2->Close();
    client->Shutdown();
}

TEST(SdkIntegrationTest, Av1LoopbackEncodesAndDecodes) {
    RunVideoCodecLoopbackTest("AV1", /*expect_hardware_on_apple=*/false);
}

#ifdef __APPLE__
TEST(SdkIntegrationTest, H265LoopbackUsesVideoToolbox) {
    RunVideoCodecLoopbackTest("H265", /*expect_hardware_on_apple=*/true);
}
#endif

TEST(SdkIntegrationTest, ConcurrentCloseAndPeerOperationsNoRace) {
    // Stress F-004: 6 simultaneous PCs undergoing concurrent API calls + Close() from multiple threads.
    for (int iter = 0; iter < 3; ++iter) {
        WebRtcClientConfig cfg;
        cfg.log.min_level = LogLevel::None;
        auto client = WebRtcClient::Create(cfg);
        ASSERT_TRUE(client->Initialize().ok());

        std::vector<std::shared_ptr<PeerConnection>> pcs;
        pcs.reserve(6);
        for (int i = 0; i < 6; ++i) {
            auto res = client->CreatePeerConnection(PeerConnectionConfig{});
            ASSERT_TRUE(res.ok()) << res.error().message;
            ASSERT_TRUE(res.value()->CreateDataChannel("km").ok());
            pcs.push_back(res.value());
        }

        auto async_counter = std::make_shared<std::atomic<int>>(0);
        std::atomic<bool> go{false};
        std::atomic<bool> stop{false};

        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                while (!go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int step = 0; step < 30 && !stop.load(std::memory_order_relaxed); ++step) {
                    const auto& pc = pcs[static_cast<size_t>((t + step) % pcs.size())];
                    if ((step % 4) == 0) {
                        pc->CreateOffer([async_counter](Result<SessionDescription>) {
                            async_counter->fetch_add(1, std::memory_order_relaxed);
                        });
                    } else if ((step % 4) == 1) {
                        (void)pc->SendData("km", "ping");
                    } else if ((step % 4) == 2) {
                        (void)pc->AddIceCandidate(IceCandidate{"0", 0, "candidate:1 1 udp 1 127.0.0.1 9 typ host"});
                    } else {
                        pc->GetStatsSummary([async_counter](const PeerStatsSummary&) {
                            async_counter->fetch_add(1, std::memory_order_relaxed);
                        });
                        (void)pc->GetSignalingState();
                        (void)pc->IsClosed();
                    }
                }
            });
        }

        std::thread closer([&]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            for (const auto& pc : pcs) {
                pc->Close();
            }
            stop.store(true, std::memory_order_release);
        });

        go.store(true, std::memory_order_release);
        closer.join();
        for (auto& w : workers) {
            w.join();
        }
        pcs.clear();
        client->Shutdown();
    }
}

TEST(SdkIntegrationTest, ConcurrentShutdownReentrancyAndHandleDestruction) {
    // Stress F-003 & R-001 & R-002: re-entrant observer + Shutdown() racing with handle drops.
    struct ReentrantObserver : public PeerConnectionObserver {
        explicit ReentrantObserver(WebRtcClient* client_ptr,
                                   std::shared_ptr<std::atomic<int>> callbacks)
            : client(client_ptr), cb_count(std::move(callbacks)) {}

        void OnSignalingStateChanged(SignalingState) override {
            cb_count->fetch_add(1, std::memory_order_relaxed);
            (void)client->IsInitialized();
        }

        void OnIceConnectionStateChanged(IceConnectionState) override {
            cb_count->fetch_add(1, std::memory_order_relaxed);
            (void)client->ActivePeerConnectionCount();
        }

        WebRtcClient* client;
        std::shared_ptr<std::atomic<int>> cb_count;
    };

    for (int iter = 0; iter < 3; ++iter) {
        WebRtcClientConfig cfg;
        cfg.log.min_level = LogLevel::None;
        auto client = WebRtcClient::Create(cfg);
        ASSERT_TRUE(client->Initialize().ok());

        auto cb_count = std::make_shared<std::atomic<int>>(0);
        auto vsrc = client->CreateVideoSource({.is_screencast = true}).value();
        auto vtrack = client->CreateVideoTrack("screen", vsrc).value();

        std::vector<std::shared_ptr<PeerConnection>> pcs;
        for (int i = 0; i < 6; ++i) {
            auto obs = std::make_shared<ReentrantObserver>(client.get(), cb_count);
            auto res = client->CreatePeerConnection(PeerConnectionConfig{}, obs);
            ASSERT_TRUE(res.ok()) << res.error().message;
            ASSERT_TRUE(res.value()->AddTrack(vtrack, {"rocc-console"}).ok());
            ASSERT_TRUE(res.value()->CreateDataChannel("ctrl").ok());
            res.value()->CreateOffer([](Result<SessionDescription>) {});
            pcs.push_back(res.value());
        }

        std::atomic<bool> go{false};
        std::thread dropper([&]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (const auto& pc : pcs) {
                pc->Close();
            }
            pcs.clear();
            vtrack.reset();
            vsrc.reset();
        });

        std::thread shutdown_thread([&]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            client->Shutdown();
        });

        go.store(true, std::memory_order_release);
        dropper.join();
        shutdown_thread.join();
        EXPECT_FALSE(client->IsInitialized());
    }
}

TEST(SdkIntegrationTest, ConcurrentAudioPushTrackDestroyAndDeviceModeSwitch) {
    // Stress F-005 & F-007: PCM16 push vs sink add/remove + ADM mode toggling.
    class NullAudioSink : public AudioSink {
    public:
        void OnAudioData(const int16_t*, int, size_t, size_t) override {
            calls.fetch_add(1, std::memory_order_relaxed);
        }
        std::atomic<int> calls{0};
    };

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto asrc_res = client->CreateAudioSource({.echo_cancellation = false});
    ASSERT_TRUE(asrc_res.ok());
    auto asrc = asrc_res.value();

    std::atomic<bool> stop{false};
    std::vector<int16_t> pcm(480 * 2, 500);

    std::thread pusher([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480);
            std::this_thread::yield();
        }
    });

    std::thread sink_thrasher([&]() {
        for (int i = 0; i < 40 && !stop.load(std::memory_order_relaxed); ++i) {
            auto track_res = client->CreateAudioTrack("a-" + std::to_string(i), asrc);
            if (!track_res.ok()) break;
            auto track = track_res.value();
            auto sink = std::make_shared<NullAudioSink>();
            track->AddSink(sink);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            track->RemoveSink(sink);
            track->ClearSinks();
        }
    });

    std::thread adm_toggler([&]() {
        for (int i = 0; i < 15 && !stop.load(std::memory_order_relaxed); ++i) {
            (void)client->SetUseExternalAudioInput((i % 2) == 0);
            (void)client->GetAudioInputDevices();
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });

    sink_thrasher.join();
    adm_toggler.join();
    stop.store(true, std::memory_order_release);
    pusher.join();

    client->Shutdown();
}

TEST(SdkIntegrationTest, ConcurrentMultiProducerAudioPushReentrancyAndImmediateDestroy) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto asrc = client->CreateAudioSource({.echo_cancellation = false}).value();
    std::vector<int16_t> pcm(480 * 2, 700);

    // Part A: Re-entrant ClearSinks() from one producer while a second producer is inside OnAudioData.
    {
        class ReentrantMultiProducerSink final : public AudioSink {
        public:
            std::mutex mu;
            std::condition_variable cv;
            int active_inside{0};
            bool reentrant_done{false};
            bool allow_first_exit{false};
            std::atomic<int> post_removal_calls{0};
            std::weak_ptr<AudioTrack> track_ref;

            void OnAudioData(const int16_t*, int, size_t, size_t) override {
                int my_order = 0;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    my_order = ++active_inside;
                    cv.notify_all();
                }
                if (my_order == 1) {
                    std::unique_lock<std::mutex> lock(mu);
                    cv.wait_for(lock, std::chrono::seconds(5), [&] { return allow_first_exit; });
                } else if (my_order == 2) {
                    if (auto t = track_ref.lock()) {
                        t->ClearSinks();
                    }
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        reentrant_done = true;
                        cv.notify_all();
                    }
                } else {
                    post_removal_calls.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };

        auto track = client->CreateAudioTrack("multi-prod-reentrant", asrc).value();
        auto sink = std::make_shared<ReentrantMultiProducerSink>();
        sink->track_ref = track;
        track->AddSink(sink);

        std::thread p1([&]() { (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480); });
        {
            std::unique_lock<std::mutex> lock(sink->mu);
            ASSERT_TRUE(sink->cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return sink->active_inside >= 1;
            }));
        }

        // Producer 2 dispatches concurrently and calls ClearSinks() re-entrantly while Producer 1
        // is still inside OnAudioData(). ClearSinks() must NOT deadlock on self_tid AND must
        // wait until Producer 1 completes before returning.
        std::thread p2([&]() { (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480); });
        {
            std::unique_lock<std::mutex> lock(sink->mu);
            ASSERT_TRUE(sink->cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return sink->active_inside >= 2;
            }));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        {
            std::lock_guard<std::mutex> lock(sink->mu);
            EXPECT_FALSE(sink->reentrant_done);
            sink->allow_first_exit = true;
            sink->cv.notify_all();
        }
        p1.join();
        p2.join();
        EXPECT_TRUE(sink->reentrant_done);
        EXPECT_EQ(sink->post_removal_calls.load(), 0);
        track.reset();
        std::weak_ptr<ReentrantMultiProducerSink> weak_sink = sink;
        sink.reset();
        EXPECT_TRUE(weak_sink.expired());
    }

    // Part B: External ClearSinks() waits for two concurrent producers and allows immediate destroy.
    {
        class GatedSink final : public AudioSink {
        public:
            std::mutex mu;
            std::condition_variable cv;
            int active{0};
            bool release{false};

            void OnAudioData(const int16_t*, int, size_t, size_t) override {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    ++active;
                    cv.notify_all();
                }
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
            }
        };

        auto track = client->CreateAudioTrack("multi-prod-external", asrc).value();
        auto sink = std::make_shared<GatedSink>();
        track->AddSink(sink);

        std::thread p1([&]() { (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480); });
        std::thread p2([&]() { (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480); });
        {
            std::unique_lock<std::mutex> lock(sink->mu);
            ASSERT_TRUE(sink->cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return sink->active == 2;
            }));
        }

        std::atomic<bool> cleared{false};
        std::thread remover([&]() {
            track->ClearSinks();
            cleared.store(true, std::memory_order_release);
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_FALSE(cleared.load(std::memory_order_acquire));

        {
            std::lock_guard<std::mutex> lock(sink->mu);
            sink->release = true;
            sink->cv.notify_all();
        }
        p1.join();
        p2.join();
        remover.join();
        EXPECT_TRUE(cleared.load(std::memory_order_acquire));
        std::weak_ptr<GatedSink> weak_sink = sink;
        sink.reset();
        EXPECT_TRUE(weak_sink.expired());
    }

    // Part C: 3 concurrent producers + volume scaling + rapid RemoveSink/destroy churn.
    {
        class AtomicSink final : public AudioSink {
        public:
            void OnAudioData(const int16_t*, int, size_t, size_t) override {
                calls.fetch_add(1, std::memory_order_relaxed);
            }
            std::atomic<int> calls{0};
        };

        (void)asrc->SetVolume(0.5);
        std::atomic<bool> stop{false};
        std::vector<std::thread> producers;
        for (int p = 0; p < 3; ++p) {
            producers.emplace_back([&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480);
                    std::this_thread::yield();
                }
            });
        }

        for (int i = 0; i < 40; ++i) {
            auto track = client->CreateAudioTrack("mp-" + std::to_string(i), asrc).value();
            auto s1 = std::make_shared<AtomicSink>();
            auto s2 = std::make_shared<AtomicSink>();
            track->AddSink(s1);
            track->AddSink(s2);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            track->RemoveSink(s1);
            s1.reset();
            track->ClearSinks();
            s2.reset();
        }

        stop.store(true, std::memory_order_release);
        for (auto& t : producers) t.join();
        (void)asrc->SetVolume(1.0);
    }

    client->Shutdown();
}

TEST(SdkIntegrationTest, ThreeConsolePeerConnectionsAdaptIndependentlyWithSharedBuffer) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    struct ConsolePair {
        std::shared_ptr<LoopbackObserver> tx_obs;
        std::shared_ptr<LoopbackObserver> rx_obs;
        std::shared_ptr<DecodedVideoRecorder> rx_sink;
        std::shared_ptr<PeerConnection> tx_pc;
        std::shared_ptr<PeerConnection> rx_pc;
        std::shared_ptr<VideoSource> vsrc;
        std::shared_ptr<VideoTrack> vtrack;
        std::shared_ptr<RtpSender> vsender;
    };

    std::vector<ConsolePair> pairs(3);
    for (int i = 0; i < 3; ++i) {
        auto& p = pairs[i];
        p.tx_obs = std::make_shared<LoopbackObserver>();
        p.rx_obs = std::make_shared<LoopbackObserver>();
        p.rx_sink = std::make_shared<DecodedVideoRecorder>();
        p.rx_obs->AttachRemoteVideoSink(p.rx_sink);

        p.tx_pc = client->CreatePeerConnection(PeerConnectionConfig{}, p.tx_obs).value();
        p.rx_pc = client->CreatePeerConnection(PeerConnectionConfig{}, p.rx_obs).value();
        p.tx_obs->SetRemotePeer(p.rx_pc);
        p.rx_obs->SetRemotePeer(p.tx_pc);

        p.vsrc = client->CreateVideoSource({.is_screencast = true}).value();
        p.vtrack = client->CreateVideoTrack("console-" + std::to_string(i), p.vsrc).value();
        p.vsender = p.tx_pc->AddTrack(p.vtrack, {"console-stream-" + std::to_string(i)}).value();

        RtpEncodingConfig enc;
        DegradationPreference deg = DegradationPreference::MaintainResolution;
        if (i == 0) {
            // Throttle Console PC #0 independently without degrading PC #1 and #2.
            enc.max_bitrate_bps = 60'000;
            enc.min_bitrate_bps = 25'000;
            enc.max_framerate = 10.0;
            deg = DegradationPreference::MaintainFramerate;
        } else {
            enc.max_bitrate_bps = 1'500'000;
            enc.min_bitrate_bps = 200'000;
            enc.max_framerate = 30.0;
        }
        ASSERT_TRUE(p.vsender->SetEncodingConfig(enc, deg).ok());

        for (const auto& tx : p.tx_pc->GetTransceivers()) {
            if (tx && tx->Kind() == MediaKind::Video) {
                (void)tx->SetCodecPreferences({"VP8", "H264"});
            }
        }
        RunOfferAnswerExchange(p.tx_pc, p.tx_obs, p.rx_pc, p.rx_obs);
    }

    for (auto& p : pairs) {
        ASSERT_TRUE(p.tx_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(p.rx_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(p.rx_obs->WaitRemoteTracks(1, std::chrono::seconds(5)));
    }

    // Create ONE shared NV12 capture buffer and fan it out to all 3 Console VideoSources.
    auto shared_buf = VideoFrameBuffer::CreateNV12(320, 180);
    ASSERT_NE(shared_buf, nullptr);
    for (int i = 1; i <= 60; ++i) {
        const int64_t ts = static_cast<int64_t>(i) * 33'333;
        std::memset(shared_buf->MutablePlaneY(), static_cast<uint8_t>((i * 13) % 240), 320 * 180);
        for (auto& p : pairs) {
            ASSERT_TRUE(p.vsrc->PushFrame(shared_buf, ts).ok());
        }
        if (pairs[0].rx_sink->Count() >= 2 &&
            pairs[1].rx_sink->Count() >= 3 &&
            pairs[2].rx_sink->Count() >= 3) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    for (int i = 0; i < 3; ++i) {
        EXPECT_GE(pairs[i].rx_sink->Count(), 1) << "Console PC " << i << " did not decode frames";
    }
    EXPECT_EQ(pairs[1].rx_sink->LastWidth(), 320);
    EXPECT_EQ(pairs[2].rx_sink->LastWidth(), 320);

    client->Shutdown();
}

TEST(SdkIntegrationTest, SimultaneousPlatformMicAndExternalPcmDoNotDisableEachOther) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();
    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto mic_src = client->CreateAudioSource({.input_mode = AudioInputMode::PlatformDevice}).value();
    auto mic_track = client->CreateAudioTrack("call-mic", mic_src).value();
    ASSERT_TRUE(pc1->AddTrack(mic_track, {"call-stream"}).ok());

    // Constructing and pushing ExternalPcm source must NOT globally suppress hardware mic mode.
    auto ext_src = client->CreateAudioSource({.echo_cancellation = false, .input_mode = AudioInputMode::ExternalPcm}).value();
    auto ext_track = client->CreateAudioTrack("ext-tone", ext_src).value();
    (void)ext_track;

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));

    // Push unaligned PCM16 chunks (441 frames @ 48kHz) through ring buffer while Call PC runs.
    std::vector<int16_t> pcm(441, 4000);
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(ext_src->PushPcm16(pcm.data(), 48000, 1, 441).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(9));
    }
    EXPECT_GE(ext_src->DeliveredSamples(), 441u * 20u);

    std::promise<PeerStatsSummary> stats_p;
    auto stats_f = stats_p.get_future();
    pc1->GetStatsSummary([&](const PeerStatsSummary& s) { stats_p.set_value(s); });
    ASSERT_EQ(stats_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const PeerStatsSummary tx_stats = stats_f.get();
    EXPECT_GT(tx_stats.audio_packets_sent, 0u);

    client->Shutdown();
}

class Phase3LoopbackObserver final : public LoopbackObserver {
public:
    struct ReceivedPacket {
        int channel_id{-1};
        std::string label;
        std::vector<uint8_t> data;
        bool binary{false};
    };

    void OnDataChannel(std::shared_ptr<DataChannel> channel) override {
        {
            std::lock_guard<std::mutex> lock(p3_mu_);
            remote_dcs_.push_back(channel);
        }
        p3_cv_.notify_all();
    }

    void OnDataChannelData(int channel_id,
                           const std::string& label,
                           const std::vector<uint8_t>& data,
                           bool binary) override {
        {
            std::lock_guard<std::mutex> lock(p3_mu_);
            packets_.push_back(ReceivedPacket{channel_id, label, data, binary});
        }
        p3_cv_.notify_all();
    }

    void OnDataChannelBufferedAmountChanged(int channel_id,
                                            const std::string& label,
                                            uint64_t previous_amount) override {
        std::lock_guard<std::mutex> lock(p3_mu_);
        buffered_events_.push_back({channel_id, label, previous_amount});
        p3_cv_.notify_all();
    }

    void OnRemoveTrack(const std::shared_ptr<RtpReceiver>& receiver) override {
        {
            std::lock_guard<std::mutex> lock(p3_mu_);
            removed_receivers_.push_back(receiver);
        }
        p3_cv_.notify_all();
    }

    void OnIceCandidateError(const std::string& address,
                             int port,
                             const std::string& url,
                             int error_code,
                             const std::string& error_text) override {
        std::lock_guard<std::mutex> lock(p3_mu_);
        candidate_errors_.push_back(address + ":" + std::to_string(port) + " " + url +
                                    " (" + std::to_string(error_code) + ") " + error_text);
        p3_cv_.notify_all();
    }

    bool WaitRemoteDataChannels(size_t count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(p3_mu_);
        return p3_cv_.wait_for(lock, timeout, [&] { return remote_dcs_.size() >= count; });
    }

    bool WaitPacket(const std::function<bool(const ReceivedPacket&)>& pred,
                    std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(p3_mu_);
        return p3_cv_.wait_for(lock, timeout, [&] {
            for (const auto& p : packets_) {
                if (pred(p)) return true;
            }
            return false;
        });
    }

    bool WaitRemovedTracks(size_t count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(p3_mu_);
        return p3_cv_.wait_for(lock, timeout, [&] { return removed_receivers_.size() >= count; });
    }

    std::vector<std::shared_ptr<DataChannel>> RemoteDataChannels() const {
        std::lock_guard<std::mutex> lock(p3_mu_);
        return remote_dcs_;
    }

    std::vector<ReceivedPacket> Packets() const {
        std::lock_guard<std::mutex> lock(p3_mu_);
        return packets_;
    }

private:
    mutable std::mutex p3_mu_;
    std::condition_variable p3_cv_;
    std::vector<std::shared_ptr<DataChannel>> remote_dcs_;
    std::vector<ReceivedPacket> packets_;
    struct BufferedEv {
        int id;
        std::string label;
        uint64_t prev;
    };
    std::vector<BufferedEv> buffered_events_;
    std::vector<std::shared_ptr<RtpReceiver>> removed_receivers_;
    std::vector<std::string> candidate_errors_;
};

TEST(SdkIntegrationTest, DataChannelHandleSupportsMultipleSameLabelBinaryBufferedAmountAndClosePruning) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<Phase3LoopbackObserver>();
    auto obs2 = std::make_shared<Phase3LoopbackObserver>();
    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    class TestDcObserver final : public DataChannelObserver {
    public:
        void OnStateChange(DataChannelState state) override {
            {
                std::lock_guard<std::mutex> lock(mu_);
                last_state_ = state;
                state_changes_.push_back(static_cast<int>(state));
            }
            cv_.notify_all();
        }
        void OnMessage(const std::vector<uint8_t>& data, bool binary) override {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (binary) {
                    binary_msgs_.push_back(data);
                } else {
                    text_msgs_.emplace_back(data.begin(), data.end());
                }
            }
            cv_.notify_all();
        }
        void OnBufferedAmountChange(uint64_t prev) override {
            std::lock_guard<std::mutex> lock(mu_);
            buffered_changes_.push_back(prev);
        }

        bool WaitState(DataChannelState expected, std::chrono::milliseconds timeout) {
            std::unique_lock<std::mutex> lock(mu_);
            return cv_.wait_for(lock, timeout, [&] { return last_state_ == expected; });
        }
        std::string StateTrace() const {
            std::lock_guard<std::mutex> lock(mu_);
            std::string s = "changes=" + std::to_string(state_changes_.size()) + " [";
            for (int v : state_changes_) s += std::to_string(v) + ",";
            s += "] last=" + std::to_string(static_cast<int>(last_state_));
            return s;
        }
        bool WaitBinaryCount(size_t count, std::chrono::milliseconds timeout) {
            std::unique_lock<std::mutex> lock(mu_);
            return cv_.wait_for(lock, timeout, [&] { return binary_msgs_.size() >= count; });
        }
        std::vector<std::vector<uint8_t>> BinaryMsgs() const {
            std::lock_guard<std::mutex> lock(mu_);
            return binary_msgs_;
        }
        size_t BufferedChanges() const {
            std::lock_guard<std::mutex> lock(mu_);
            return buffered_changes_.size();
        }

    private:
        mutable std::mutex mu_;
        std::condition_variable cv_;
        DataChannelState last_state_{DataChannelState::Connecting};
        std::vector<int> state_changes_;
        std::vector<std::string> text_msgs_;
        std::vector<std::vector<uint8_t>> binary_msgs_;
        std::vector<uint64_t> buffered_changes_;
    };

    // Create two DataChannels with identical label "dup_ctrl" via negotiated SCTP IDs 11 and 12,
    // plus an in-band unnegotiated channel "dcep_ctrl".
    DataChannelConfig cfg11;
    cfg11.ordered = true;
    cfg11.negotiated = true;
    cfg11.id = 11;
    auto pc1_dc11 = pc1->OpenDataChannel("dup_ctrl", cfg11).value();
    auto pc2_dc11 = pc2->OpenDataChannel("dup_ctrl", cfg11).value();

    DataChannelConfig cfg12;
    cfg12.ordered = false;
    cfg12.max_retransmits = 0;
    cfg12.negotiated = true;
    cfg12.id = 12;
    auto pc1_dc12 = pc1->OpenDataChannel("dup_ctrl", cfg12).value();
    auto pc2_dc12 = pc2->OpenDataChannel("dup_ctrl", cfg12).value();

    auto dcep_dc = pc1->OpenDataChannel("dcep_ctrl", DataChannelConfig{}).value();
    (void)dcep_dc;

    auto obs_dc11_tx = std::make_shared<TestDcObserver>();
    auto obs_dc11_rx = std::make_shared<TestDcObserver>();
    auto obs_dc12_rx = std::make_shared<TestDcObserver>();
    pc1_dc11->SetObserver(obs_dc11_tx);
    pc2_dc11->SetObserver(obs_dc11_rx);
    pc2_dc12->SetObserver(obs_dc12_rx);

    EXPECT_EQ(pc1_dc11->Id(), 11);
    EXPECT_EQ(pc1_dc12->Id(), 12);
    EXPECT_EQ(pc1_dc11->Label(), "dup_ctrl");
    EXPECT_EQ(pc1_dc12->Label(), "dup_ctrl");
    EXPECT_GE(pc1->GetDataChannels().size(), 3u);

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteDataChannels(1, std::chrono::seconds(5)));
    ASSERT_TRUE(obs_dc11_tx->WaitState(DataChannelState::Open, std::chrono::seconds(2)))
        << "tx=" << obs_dc11_tx->StateTrace()
        << " rx11=" << obs_dc11_rx->StateTrace()
        << " rx12=" << obs_dc12_rx->StateTrace()
        << " pc1_dc11=" << static_cast<int>(pc1_dc11->State())
        << " pc2_dc11=" << static_cast<int>(pc2_dc11->State())
        << " dcep=" << static_cast<int>(dcep_dc->State());
    ASSERT_TRUE(obs_dc11_rx->WaitState(DataChannelState::Open, std::chrono::seconds(5)));
    ASSERT_TRUE(obs_dc12_rx->WaitState(DataChannelState::Open, std::chrono::seconds(5)));

    // Text payload arrives with binary=false; binary payload with embedded NULs arrives with binary=true.
    ASSERT_TRUE(pc1_dc11->Send("hello-text").ok());
    const std::vector<uint8_t> bin11{0x00, 0x7F, 0xFF, 0x10, 0x00, 0x42};
    const std::vector<uint8_t> bin12{0xCA, 0xFE, 0xBA, 0xBE};
    ASSERT_TRUE(pc1_dc11->Send(bin11).ok());
    ASSERT_TRUE(pc1_dc12->Send(bin12).ok());

    ASSERT_TRUE(obs2->WaitPacket(
        [](const Phase3LoopbackObserver::ReceivedPacket& p) {
            return p.channel_id == 11 && !p.binary &&
                   std::string(p.data.begin(), p.data.end()) == "hello-text";
        },
        std::chrono::seconds(5)));
    ASSERT_TRUE(obs_dc11_rx->WaitBinaryCount(1, std::chrono::seconds(5)));
    ASSERT_TRUE(obs_dc12_rx->WaitBinaryCount(1, std::chrono::seconds(5)));
    EXPECT_EQ(obs_dc11_rx->BinaryMsgs().at(0), bin11);
    EXPECT_EQ(obs_dc12_rx->BinaryMsgs().at(0), bin12);
    EXPECT_GE(obs_dc11_tx->BufferedChanges(), 1u);

    // Closing pc1_dc11 must prune it from pc1->GetDataChannels() without touching pc1_dc12.
    pc1_dc11->Close();
    ASSERT_TRUE(obs_dc11_tx->WaitState(DataChannelState::Closed, std::chrono::seconds(5)));
    bool found_11 = false;
    bool found_12 = false;
    for (const auto& ch : pc1->GetDataChannels()) {
        if (ch->Id() == 11) found_11 = true;
        if (ch->Id() == 12 && ch->State() == DataChannelState::Open) found_12 = true;
    }
    EXPECT_FALSE(found_11);
    EXPECT_TRUE(found_12);

    client->Shutdown();
}

TEST(SdkIntegrationTest, DiagnosticsSnapshotPopulatesInboundOutboundVideoAudioCandidateTypesAndDcStats) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<Phase3LoopbackObserver>();
    auto obs2 = std::make_shared<Phase3LoopbackObserver>();
    auto rx_sink = std::make_shared<DecodedVideoRecorder>();
    obs2->AttachRemoteVideoSink(rx_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource({}).value();
    auto vtrack = client->CreateVideoTrack("diag-v0", vsrc).value();
    ASSERT_TRUE(pc1->AddTrack(vtrack, {"diag-stream"}).ok());

    auto asrc = client->CreateAudioSource({.input_mode = AudioInputMode::ExternalPcm}).value();
    auto atrack = client->CreateAudioTrack("diag-a0", asrc).value();
    ASSERT_TRUE(pc1->AddTrack(atrack, {"diag-stream"}).ok());

    auto dc = pc1->OpenDataChannel("diag-dc", DataChannelConfig{}).value();
    ASSERT_TRUE(dc != nullptr);

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteTracks(1, std::chrono::seconds(5)));

    auto frame_buf = VideoFrameBuffer::CreateI420(160, 120);
    std::vector<int16_t> pcm(480, 1200);
    for (int i = 1; i <= 40; ++i) {
        std::memset(frame_buf->MutablePlaneY(), static_cast<uint8_t>((i * 19) % 240), 160 * 120);
        ASSERT_TRUE(vsrc->PushFrame(frame_buf, static_cast<int64_t>(i) * 33'333).ok());
        ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
        if (rx_sink->Count() >= 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    ASSERT_GE(rx_sink->Count(), 2);

    std::promise<DiagnosticsSnapshot> tx_p;
    auto tx_f = tx_p.get_future();
    pc1->GetDiagnostics([&](const DiagnosticsSnapshot& d) { tx_p.set_value(d); });
    ASSERT_EQ(tx_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const DiagnosticsSnapshot tx_diag = tx_f.get();

    EXPECT_GT(tx_diag.timestamp_us, 0);
    ASSERT_FALSE(tx_diag.outbound_video.empty());
    EXPECT_GT(tx_diag.outbound_video[0].bytes_sent, 0u);
    EXPECT_GT(tx_diag.outbound_video[0].frames_encoded, 0u);
    EXPECT_FALSE(tx_diag.outbound_video[0].codec_name.empty());
    EXPECT_GT(tx_diag.transport.total_bytes_sent, 0u);
    EXPECT_EQ(tx_diag.transport.local_candidate_type, IceCandidateType::Host);
    EXPECT_FALSE(tx_diag.data_channels.empty());
    EXPECT_EQ(tx_diag.data_channels[0].label, "diag-dc");
    EXPECT_EQ(tx_diag.data_channels[0].state, DataChannelState::Open);

    std::promise<DiagnosticsSnapshot> rx_p;
    auto rx_f = rx_p.get_future();
    pc2->GetDiagnostics([&](const DiagnosticsSnapshot& d) { rx_p.set_value(d); });
    ASSERT_EQ(rx_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const DiagnosticsSnapshot rx_diag = rx_f.get();
    ASSERT_FALSE(rx_diag.inbound_video.empty());
    EXPECT_GT(rx_diag.inbound_video[0].frames_decoded, 0u);
    EXPECT_GT(rx_diag.inbound_video[0].bytes_received, 0u);
    EXPECT_FALSE(rx_diag.inbound_video[0].codec_name.empty());

    client->Shutdown();
}

TEST(SdkIntegrationTest, SetConfigurationAndRemoveTrackTriggerExpectedCallbacks) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<Phase3LoopbackObserver>();
    auto obs2 = std::make_shared<Phase3LoopbackObserver>();
    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource({}).value();
    auto vtrack = client->CreateVideoTrack("rem-v0", vsrc).value();
    auto sender = pc1->AddTrack(vtrack, {"rem-s0"}).value();

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteTracks(1, std::chrono::seconds(5)));

    // SetConfiguration validates and updates ICE config cleanly on active PC
    // (updating ice_servers is valid post-SLD; mutating pool_size post-SLD is rejected by libwebrtc).
    PeerConnectionConfig bad_cfg;
    bad_cfg.ice_servers.push_back(IceServer{});
    EXPECT_FALSE(pc1->SetConfiguration(bad_cfg).ok());

    PeerConnectionConfig good_cfg;
    good_cfg.ice_servers.push_back(IceServer{{"stun:stun.l.google.com:19302"}, "", ""});
    const Error cfg_err = pc1->SetConfiguration(good_cfg);
    EXPECT_TRUE(cfg_err.ok()) << cfg_err.message;

    // Removing the local sender track and renegotiating fires OnRemoveTrack on the remote PC.
    ASSERT_TRUE(pc1->RemoveTrack(sender).ok());
    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    EXPECT_TRUE(obs2->WaitRemovedTracks(1, std::chrono::seconds(5)));

    client->Shutdown();
}

#ifdef __APPLE__
TEST(SdkIntegrationTest, CvPixelBufferZeroCopyLoopbackUsesVideoToolbox) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    cfg.prefer_hardware_codecs = true;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();
    auto rx_sink = std::make_shared<DecodedVideoRecorder>();
    obs2->AttachRemoteVideoSink(rx_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client->CreateVideoTrack("gpu-mac-v0", vsrc).value();
    ASSERT_TRUE(pc1->AddTrack(vtrack, {"gpu-stream"}).ok());

    auto transceivers = pc1->GetTransceivers();
    ASSERT_FALSE(transceivers.empty());
    ASSERT_TRUE(transceivers[0]->SetCodecPreferences({"H264"}).ok());

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteTracks(1, std::chrono::seconds(5)));

    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef iosurface_props = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurface_props);
    CFRelease(iosurface_props);

    CVPixelBufferRef px = nullptr;
    ASSERT_EQ(CVPixelBufferCreate(
                  kCFAllocatorDefault,
                  320,
                  180,
                  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                  attrs,
                  &px),
              kCVReturnSuccess);
    CFRelease(attrs);
    ASSERT_NE(px, nullptr);

    ASSERT_EQ(CVPixelBufferLockBaseAddress(px, 0), kCVReturnSuccess);
    auto* y_dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 0));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(px, 0);
    auto* uv_dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 1));
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(px, 1);
    for (int r = 0; r < 180; ++r) {
        std::memset(y_dst + static_cast<size_t>(r) * y_stride, 96, 320);
    }
    for (int r = 0; r < 90; ++r) {
        std::memset(uv_dst + static_cast<size_t>(r) * uv_stride, 128, 320);
    }
    CVPixelBufferUnlockBaseAddress(px, 0);

    auto gpu_buf = VideoFrameBuffer::FromCvPixelBuffer(px);
    // Drop caller's reference immediately to prove VideoFrameBuffer owns its own CFRetain.
    CVPixelBufferRelease(px);
    ASSERT_NE(gpu_buf, nullptr);
    EXPECT_EQ(gpu_buf->native_type(), NativeBufferType::CvPixelBuffer);
    EXPECT_EQ(gpu_buf->width(), 320);
    EXPECT_EQ(gpu_buf->height(), 180);

    for (int i = 1; i <= 40; ++i) {
        ASSERT_TRUE(vsrc->PushFrame(gpu_buf, static_cast<int64_t>(i) * 33'333).ok());
        if (rx_sink->Count() >= 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    EXPECT_GE(rx_sink->Count(), 2);
    EXPECT_EQ(rx_sink->LastWidth(), 320);
    EXPECT_EQ(rx_sink->LastHeight(), 180);

    std::promise<DiagnosticsSnapshot> diag_p;
    auto diag_f = diag_p.get_future();
    pc1->GetDiagnostics([&](const DiagnosticsSnapshot& d) { diag_p.set_value(d); });
    ASSERT_EQ(diag_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const DiagnosticsSnapshot tx_diag = diag_f.get();
    ASSERT_FALSE(tx_diag.outbound_video.empty());
    EXPECT_GT(tx_diag.outbound_video[0].frames_encoded, 0u);
    EXPECT_NE(tx_diag.outbound_video[0].encoder_implementation.find("VideoToolbox"), std::string::npos);
    EXPECT_TRUE(tx_diag.outbound_video[0].is_hardware_encoder);

    client->Shutdown();
}
#endif  // __APPLE__

#ifdef _WIN32
TEST(SdkIntegrationTest, D3D11Texture2DLoopbackEncodesAndFallsBackSafely) {
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_ctx;
    D3D_FEATURE_LEVEL fl{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = ::D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
        &d3d_dev, &fl, &d3d_ctx);
    if (FAILED(hr) || !d3d_dev) {
        hr = ::D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    }
    ASSERT_TRUE(SUCCEEDED(hr) && d3d_dev && d3d_ctx);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 320;
    desc.Height = 180;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    std::vector<uint8_t> init_bgra(320u * 180u * 4u, 0x70);
    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = init_bgra.data();
    init_data.SysMemPitch = 320 * 4;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    ASSERT_TRUE(SUCCEEDED(d3d_dev->CreateTexture2D(&desc, &init_data, &tex)) && tex);

    auto gpu_buf = VideoFrameBuffer::FromD3D11Texture2D(tex.Get(), d3d_dev.Get());
    tex.Reset();
    ASSERT_NE(gpu_buf, nullptr);
    EXPECT_EQ(gpu_buf->native_type(), NativeBufferType::D3D11Texture2D);
    EXPECT_EQ(gpu_buf->width(), 320);
    EXPECT_EQ(gpu_buf->height(), 180);

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    cfg.prefer_hardware_codecs = true;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto obs1 = std::make_shared<LoopbackObserver>();
    auto obs2 = std::make_shared<LoopbackObserver>();
    auto rx_sink = std::make_shared<DecodedVideoRecorder>();
    obs2->AttachRemoteVideoSink(rx_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemotePeer(pc2);
    obs2->SetRemotePeer(pc1);

    auto vsrc = client->CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client->CreateVideoTrack("gpu-win-v0", vsrc).value();
    ASSERT_TRUE(pc1->AddTrack(vtrack, {"gpu-stream"}).ok());

    RunOfferAnswerExchange(pc1, obs1, pc2, obs2);
    ASSERT_TRUE(obs1->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitConnected(std::chrono::seconds(10)));
    ASSERT_TRUE(obs2->WaitRemoteTracks(1, std::chrono::seconds(5)));

    for (int i = 1; i <= 40; ++i) {
        ASSERT_TRUE(vsrc->PushFrame(gpu_buf, static_cast<int64_t>(i) * 33'333).ok());
        if (rx_sink->Count() >= 2) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    EXPECT_GE(rx_sink->Count(), 2);

    std::promise<DiagnosticsSnapshot> diag_p;
    auto diag_f = diag_p.get_future();
    pc1->GetDiagnostics([&](const DiagnosticsSnapshot& d) { diag_p.set_value(d); });
    ASSERT_EQ(diag_f.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const DiagnosticsSnapshot tx_diag = diag_f.get();
    ASSERT_FALSE(tx_diag.outbound_video.empty());
    EXPECT_GT(tx_diag.outbound_video[0].frames_encoded, 0u);

    client->Shutdown();
}
#endif  // _WIN32

namespace {

uint64_t GetProcessRssBytes() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<uint64_t>(info.resident_size);
    }
#elif defined(__linux__)
    std::FILE* fp = std::fopen("/proc/self/statm", "r");
    if (fp) {
        long size_pages = 0;
        long rss_pages = 0;
        if (std::fscanf(fp, "%ld %ld", &size_pages, &rss_pages) == 2 && rss_pages > 0) {
            std::fclose(fp);
            return static_cast<uint64_t>(rss_pages) * 4096ull;
        }
        std::fclose(fp);
    }
#endif
    return 0;
}

class AudioFrameCounter final : public AudioSink {
public:
    void OnAudioData(const int16_t*, int, size_t, size_t) override {
        callbacks_.fetch_add(1, std::memory_order_relaxed);
    }
    int Count() const { return callbacks_.load(std::memory_order_relaxed); }

private:
    std::atomic<int> callbacks_{0};
};

}  // namespace

TEST(SdkIntegrationTest, SixPeerConnectionRoccFullTopologyCoexistence) {
    // SDK-019: 1 EU WebRtcClient hosting 6 active ROCC PeerConnections simultaneously:
    //   3 Console PCs (shared video buffer + KM DataChannel + independent bitrate/ICE restart)
    //   3 Call PCs    (bidirectional audio + shared call video + independent SetConfiguration)
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto console_src = client->CreateVideoSource({.is_screencast = true}).value();
    auto console_track = client->CreateVideoTrack("eu-console-v0", console_src).value();
    auto call_vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto call_vtrack = client->CreateVideoTrack("eu-call-v0", call_vsrc).value();
    AudioSourceConfig call_acfg;
    call_acfg.input_mode = AudioInputMode::ExternalPcm;
    call_acfg.echo_cancellation = false;
    call_acfg.auto_gain_control = false;
    call_acfg.noise_suppression = false;
    auto call_asrc = client->CreateAudioSource(call_acfg).value();
    auto call_atrack = client->CreateAudioTrack("eu-call-a0", call_asrc).value();
    AudioSourceConfig remote_acfg;
    remote_acfg.input_mode = AudioInputMode::ExternalPcm;
    remote_acfg.echo_cancellation = false;
    auto remote_back_asrc = client->CreateAudioSource(remote_acfg).value();
    auto remote_back_atrack = client->CreateAudioTrack("tech-call-back-a0", remote_back_asrc).value();

    constexpr int kNumTechs = 3;
    struct PcPair {
        std::shared_ptr<PeerConnection> local;
        std::shared_ptr<LoopbackObserver> local_obs;
        std::shared_ptr<PeerConnection> remote;
        std::shared_ptr<LoopbackObserver> remote_obs;
        std::shared_ptr<DecodedVideoRecorder> remote_vsink;
        std::shared_ptr<RtpSender> video_sender;
    };

    std::vector<PcPair> console_pcs(kNumTechs);
    std::vector<PcPair> call_pcs(kNumTechs);
    auto eu_rx_audio_sink = std::make_shared<AudioFrameCounter>();

    for (int i = 0; i < kNumTechs; ++i) {
        auto& c = console_pcs[i];
        c.local_obs = std::make_shared<LoopbackObserver>();
        c.remote_obs = std::make_shared<LoopbackObserver>();
        c.remote_vsink = std::make_shared<DecodedVideoRecorder>();
        c.remote_obs->AttachRemoteVideoSink(c.remote_vsink);
        c.local = client->CreatePeerConnection(PeerConnectionConfig{}, c.local_obs).value();
        c.remote = client->CreatePeerConnection(PeerConnectionConfig{}, c.remote_obs).value();
        c.local_obs->SetRemotePeer(c.remote);
        c.remote_obs->SetRemotePeer(c.local);
        ASSERT_TRUE(c.local->CreateDataChannel("km").ok());
        ASSERT_TRUE(c.local->CreateDataChannel("interop").ok());
        auto s_res = c.local->AddTrack(console_track, {"rocc_console_stream"});
        ASSERT_TRUE(s_res.ok());
        c.video_sender = s_res.value();

        auto& a = call_pcs[i];
        a.local_obs = std::make_shared<LoopbackObserver>();
        a.remote_obs = std::make_shared<LoopbackObserver>();
        a.remote_vsink = std::make_shared<DecodedVideoRecorder>();
        a.remote_obs->AttachRemoteVideoSink(a.remote_vsink);
        a.local = client->CreatePeerConnection(PeerConnectionConfig{}, a.local_obs).value();
        a.remote = client->CreatePeerConnection(PeerConnectionConfig{}, a.remote_obs).value();
        a.local_obs->SetRemotePeer(a.remote);
        a.remote_obs->SetRemotePeer(a.local);
        auto cv_res = a.local->AddTrack(call_vtrack, {"rocc_call_stream"});
        ASSERT_TRUE(cv_res.ok());
        a.video_sender = cv_res.value();
        ASSERT_TRUE(a.local->AddTrack(call_atrack, {"rocc_call_stream"}).ok());
        if (i == 0) {
            ASSERT_TRUE(a.remote->AddTrack(remote_back_atrack, {"rocc_tech_call"}).ok());
        }
    }

    EXPECT_EQ(client->ActivePeerConnectionCount(), 12u);

    for (int i = 0; i < kNumTechs; ++i) {
        RunOfferAnswerExchange(console_pcs[i].local, console_pcs[i].local_obs,
                               console_pcs[i].remote, console_pcs[i].remote_obs);
        RunOfferAnswerExchange(call_pcs[i].local, call_pcs[i].local_obs,
                               call_pcs[i].remote, call_pcs[i].remote_obs);
    }

    for (int i = 0; i < kNumTechs; ++i) {
        ASSERT_TRUE(console_pcs[i].local_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(console_pcs[i].remote_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(console_pcs[i].remote_obs->WaitRemoteTracks(1, std::chrono::seconds(5)));
        ASSERT_TRUE(console_pcs[i].remote_obs->WaitDataChannelOpen(std::chrono::seconds(5)));

        ASSERT_TRUE(call_pcs[i].local_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(call_pcs[i].remote_obs->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(call_pcs[i].remote_obs->WaitRemoteTracks(2, std::chrono::seconds(5)));
    }
    ASSERT_TRUE(call_pcs[0].local_obs->WaitRemoteTracks(1, std::chrono::seconds(5)));
    for (const auto& info : call_pcs[0].local_obs->RemoteTracks()) {
        if (info.audio_track) {
            info.audio_track->AddSink(eu_rx_audio_sink);
        }
    }

    auto console_buf = VideoFrameBuffer::CreateNV12(320, 180);
    auto call_buf = VideoFrameBuffer::CreateI420(320, 180);
    ASSERT_NE(console_buf, nullptr);
    ASSERT_NE(call_buf, nullptr);
    std::memset(console_buf->MutablePlaneY(), 0x55, console_buf->DataSize());
    std::memset(call_buf->MutablePlaneY(), 0x6A, call_buf->DataSize());
    std::vector<int16_t> pcm(480, 1200);

    for (int i = 0; i < kNumTechs; ++i) {
        ASSERT_TRUE(console_pcs[i].local->SendData("interop", "km-move-" + std::to_string(i)).ok());
    }

    for (int f = 1; f <= 35; ++f) {
        const int64_t ts = static_cast<int64_t>(f) * 33'333;
        ASSERT_TRUE(console_src->PushFrame(console_buf, ts).ok());
        ASSERT_TRUE(call_vsrc->PushFrame(call_buf, ts).ok());
        ASSERT_TRUE(call_asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
        ASSERT_TRUE(remote_back_asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    for (int i = 0; i < kNumTechs; ++i) {
        EXPECT_GE(console_pcs[i].remote_vsink->Count(), 2) << "console " << i;
        EXPECT_GE(call_pcs[i].remote_vsink->Count(), 2) << "call " << i;
        EXPECT_TRUE(console_pcs[i].remote_obs->WaitMessage(
            "interop:km-move-" + std::to_string(i), std::chrono::seconds(3)));
    }

    // Independent per-PC bitrate policy, SetConfiguration, and ICE restart on one Console PC
    // without disrupting the other 5 PeerConnections.
    RtpEncodingConfig low_enc;
    low_enc.max_bitrate_bps = 250'000;
    low_enc.min_bitrate_bps = 60'000;
    low_enc.max_framerate = 15.0;
    ASSERT_TRUE(console_pcs[1].video_sender->SetEncodingConfig(
        low_enc, DegradationPreference::MaintainFramerate).ok());

    PeerConnectionConfig updated_cfg;
    updated_cfg.ice_servers = {IceServer{{"stun:stun.l.google.com:19302"}, "", ""}};
    ASSERT_TRUE(call_pcs[2].local->SetConfiguration(updated_cfg).ok());

    const int before_restart_frames = console_pcs[0].remote_vsink->Count();
    ASSERT_TRUE(console_pcs[0].local->RestartIce().ok());
    RunOfferAnswerExchange(console_pcs[0].local, console_pcs[0].local_obs,
                           console_pcs[0].remote, console_pcs[0].remote_obs);
    ASSERT_TRUE(console_pcs[0].local_obs->WaitConnected(std::chrono::seconds(10)));

    for (int f = 36; f <= 55; ++f) {
        const int64_t ts = static_cast<int64_t>(f) * 33'333;
        ASSERT_TRUE(console_src->PushFrame(console_buf, ts).ok());
        ASSERT_TRUE(call_vsrc->PushFrame(call_buf, ts).ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_GT(console_pcs[0].remote_vsink->Count(), before_restart_frames);

    // Tear down one Technologist independently and verify remaining count.
    console_pcs[2].local->Close();
    console_pcs[2].remote->Close();
    call_pcs[2].local->Close();
    call_pcs[2].remote->Close();
    EXPECT_EQ(client->ActivePeerConnectionCount(), 8u);

    client->Shutdown();
}

TEST(SdkIntegrationTest, SixPeerConnectionBoundedEnduranceSoak) {
    // SDK-019: Bounded soak + RSS stability + concurrent stats/DataChannel churn across 6 PCs.
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto console_src = client->CreateVideoSource({.is_screencast = true}).value();
    auto console_track = client->CreateVideoTrack("soak-console-v0", console_src).value();
    auto call_vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto call_vtrack = client->CreateVideoTrack("soak-call-v0", call_vsrc).value();
    AudioSourceConfig soak_acfg;
    soak_acfg.input_mode = AudioInputMode::ExternalPcm;
    soak_acfg.echo_cancellation = false;
    auto call_asrc = client->CreateAudioSource(soak_acfg).value();
    auto call_atrack = client->CreateAudioTrack("soak-call-a0", call_asrc).value();

    constexpr int kPairs = 3;
    std::vector<std::shared_ptr<PeerConnection>> eu_pcs;
    std::vector<std::shared_ptr<PeerConnection>> remote_pcs;
    std::vector<std::shared_ptr<LoopbackObserver>> eu_obs;
    std::vector<std::shared_ptr<LoopbackObserver>> rem_obs;
    std::vector<std::shared_ptr<DecodedVideoRecorder>> sinks;

    for (int i = 0; i < kPairs; ++i) {
        auto lo = std::make_shared<LoopbackObserver>();
        auto ro = std::make_shared<LoopbackObserver>();
        auto sk = std::make_shared<DecodedVideoRecorder>();
        ro->AttachRemoteVideoSink(sk);
        auto lp = client->CreatePeerConnection(PeerConnectionConfig{}, lo).value();
        auto rp = client->CreatePeerConnection(PeerConnectionConfig{}, ro).value();
        lo->SetRemotePeer(rp);
        ro->SetRemotePeer(lp);
        ASSERT_TRUE(lp->CreateDataChannel("km").ok());
        ASSERT_TRUE(lp->AddTrack(console_track, {"soak_console"}).ok());
        RunOfferAnswerExchange(lp, lo, rp, ro);
        eu_pcs.push_back(lp);
        remote_pcs.push_back(rp);
        eu_obs.push_back(lo);
        rem_obs.push_back(ro);
        sinks.push_back(sk);
    }
    for (int i = 0; i < kPairs; ++i) {
        auto lo = std::make_shared<LoopbackObserver>();
        auto ro = std::make_shared<LoopbackObserver>();
        auto sk = std::make_shared<DecodedVideoRecorder>();
        ro->AttachRemoteVideoSink(sk);
        auto lp = client->CreatePeerConnection(PeerConnectionConfig{}, lo).value();
        auto rp = client->CreatePeerConnection(PeerConnectionConfig{}, ro).value();
        lo->SetRemotePeer(rp);
        ro->SetRemotePeer(lp);
        ASSERT_TRUE(lp->AddTrack(call_vtrack, {"soak_call"}).ok());
        ASSERT_TRUE(lp->AddTrack(call_atrack, {"soak_call"}).ok());
        RunOfferAnswerExchange(lp, lo, rp, ro);
        eu_pcs.push_back(lp);
        remote_pcs.push_back(rp);
        eu_obs.push_back(lo);
        rem_obs.push_back(ro);
        sinks.push_back(sk);
    }

    for (size_t i = 0; i < eu_obs.size(); ++i) {
        ASSERT_TRUE(eu_obs[i]->WaitConnected(std::chrono::seconds(10)));
        ASSERT_TRUE(rem_obs[i]->WaitConnected(std::chrono::seconds(10)));
    }

    auto c_buf = VideoFrameBuffer::CreateNV12(320, 180);
    auto a_buf = VideoFrameBuffer::CreateI420(320, 180);
    ASSERT_NE(c_buf, nullptr);
    ASSERT_NE(a_buf, nullptr);
    std::memset(c_buf->MutablePlaneY(), 0x4E, c_buf->DataSize());
    std::memset(a_buf->MutablePlaneY(), 0x61, a_buf->DataSize());
    std::vector<int16_t> pcm(480, 900);

    // Warmup phase.
    for (int step = 1; step <= 20; ++step) {
        const int64_t ts = static_cast<int64_t>(step) * 33'333;
        (void)console_src->PushFrame(c_buf, ts);
        (void)call_vsrc->PushFrame(a_buf, ts);
        (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const uint64_t rss_after_warmup = GetProcessRssBytes();
    std::vector<int> post_warmup_counts(sinks.size());
    for (size_t i = 0; i < sinks.size(); ++i) {
        post_warmup_counts[i] = sinks[i]->Count();
    }

    std::atomic<int> diag_callbacks{0};
    for (int step = 21; step <= 110; ++step) {
        const int64_t ts = static_cast<int64_t>(step) * 33'333;
        ASSERT_TRUE(console_src->PushFrame(c_buf, ts).ok());
        ASSERT_TRUE(call_vsrc->PushFrame(a_buf, ts).ok());
        ASSERT_TRUE(call_asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
        for (int i = 0; i < kPairs; ++i) {
            (void)eu_pcs[i]->SendData("km", "{\"seq\":" + std::to_string(step) + "}");
        }
        if ((step % 30) == 0) {
            for (const auto& pc : eu_pcs) {
                pc->GetDiagnostics([&diag_callbacks](const DiagnosticsSnapshot&) {
                    diag_callbacks.fetch_add(1, std::memory_order_relaxed);
                });
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Flush final async diagnostics and verify all 6 streams progressed.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (size_t i = 0; i < sinks.size(); ++i) {
        EXPECT_GT(sinks[i]->Count(), post_warmup_counts[i]) << "sink " << i;
    }
    EXPECT_GE(diag_callbacks.load(std::memory_order_relaxed), 12);

#if defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#    define ROCC_SANITIZER_ACTIVE 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  ifndef ROCC_SANITIZER_ACTIVE
#    define ROCC_SANITIZER_ACTIVE 1
#  endif
#endif

#ifndef ROCC_SANITIZER_ACTIVE
    const uint64_t rss_end = GetProcessRssBytes();
    if (rss_after_warmup > 0 && rss_end > rss_after_warmup) {
        const uint64_t growth_bytes = rss_end - rss_after_warmup;
        EXPECT_LT(growth_bytes, 64ull * 1024ull * 1024ull);
    }
#else
    (void)rss_after_warmup;
#endif

    client->Shutdown();
}

TEST(SdkIntegrationTest, ShutdownFromObserverCallbackDoesNotDeadlock) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    class ReentrantShutdownObserver : public PeerConnectionObserver {
    public:
        explicit ReentrantShutdownObserver(WebRtcClient* c) : client_(c) {}

        void OnConnectionStateChanged(PeerConnectionState state) override {
            if (state == PeerConnectionState::Connected && !triggered_.exchange(true)) {
                client_->Shutdown();
                const Error err = client_->TryShutdown();
                try_shutdown_code_.store(static_cast<int>(err.code), std::memory_order_release);
                finished_.set_value();
            }
        }

        std::atomic<bool> triggered_{false};
        std::atomic<int> try_shutdown_code_{-1};
        std::promise<void> finished_;

    private:
        WebRtcClient* client_{nullptr};
    };

    auto lo = std::make_shared<LoopbackObserver>();
    auto ro = std::make_shared<LoopbackObserver>();
    auto guard_obs = std::make_shared<ReentrantShutdownObserver>(client.get());

    // Wrap connection state forwarding inside a lightweight observer on PC A.
    class ForwardingObserver : public LoopbackObserver {
    public:
        explicit ForwardingObserver(std::shared_ptr<ReentrantShutdownObserver> target)
            : target_(std::move(target)) {}
        void OnConnectionStateChanged(PeerConnectionState state) override {
            LoopbackObserver::OnConnectionStateChanged(state);
            target_->OnConnectionStateChanged(state);
        }
    private:
        std::shared_ptr<ReentrantShutdownObserver> target_;
    };

    auto fobs = std::make_shared<ForwardingObserver>(guard_obs);
    auto pc_a = client->CreatePeerConnection(PeerConnectionConfig{}, fobs).value();
    auto pc_b = client->CreatePeerConnection(PeerConnectionConfig{}, ro).value();
    fobs->SetRemotePeer(pc_b);
    ro->SetRemotePeer(pc_a);
    ASSERT_TRUE(pc_a->CreateDataChannel("shutdown-test").ok());
    RunOfferAnswerExchange(pc_a, fobs, pc_b, ro);

    ASSERT_TRUE(fobs->WaitConnected(std::chrono::seconds(10)));
    ASSERT_EQ(guard_obs->finished_.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_EQ(static_cast<ErrorCode>(guard_obs->try_shutdown_code_.load(std::memory_order_acquire)),
              ErrorCode::InvalidState);
    EXPECT_TRUE(client->IsInitialized());

    // Normal off-thread shutdown still succeeds cleanly.
    EXPECT_TRUE(client->TryShutdown().ok());
    EXPECT_FALSE(client->IsInitialized());
    (void)lo;
}

}  // namespace
