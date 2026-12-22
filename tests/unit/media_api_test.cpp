#include <gtest/gtest.h>

#include "rocc/webrtc/advanced/native_media_access.h"
#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace rocc::webrtc;

class CountingVideoSink : public VideoSink {
public:
    void OnFrame(const VideoFrame& frame) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++count_;
            last_width_ = frame.width;
            last_height_ = frame.height;
        }
        cv_.notify_all();
    }

    bool WaitFrames(int target, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&] { return count_ >= target; });
    }

    int Count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return count_;
    }

    int LastWidth() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_width_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int count_{0};
    int last_width_{0};
    int last_height_{0};
};

class CountingAudioSink : public AudioSink {
public:
    void OnAudioData(const int16_t* pcm16,
                     int sample_rate_hz,
                     size_t channels,
                     size_t frames_per_channel) override {
        if (!pcm16) return;
        std::lock_guard<std::mutex> lock(mu_);
        ++calls_;
        last_rate_ = sample_rate_hz;
        last_channels_ = channels;
        last_frames_ = frames_per_channel;
    }

    int Calls() const {
        std::lock_guard<std::mutex> lock(mu_);
        return calls_;
    }

    int LastRate() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_rate_;
    }

private:
    mutable std::mutex mu_;
    int calls_{0};
    int last_rate_{0};
    size_t last_channels_{0};
    size_t last_frames_{0};
};

TEST(VideoFrameTest, CreateI420AndPackedValidatePlanesAndStrides) {
    auto i420 = VideoFrame::CreateI420(64, 48, 12345);
    ASSERT_TRUE(i420.IsValid());
    EXPECT_EQ(i420.width, 64);
    EXPECT_EQ(i420.height, 48);
    EXPECT_EQ(i420.format, PixelFormat::I420);
    EXPECT_EQ(i420.timestamp_us, 12345);
    EXPECT_EQ(i420.stride_y, 64);
    EXPECT_EQ(i420.stride_u, 32);
    EXPECT_EQ(i420.stride_v, 32);
    EXPECT_NE(i420.PlaneY(), nullptr);
    EXPECT_NE(i420.PlaneU(), nullptr);
    EXPECT_NE(i420.PlaneV(), nullptr);
    EXPECT_EQ(i420.PlaneU() - i420.PlaneY(), 64 * 48);
    EXPECT_EQ(i420.PlaneV() - i420.PlaneU(), 32 * 24);

    auto bgra = VideoFrame::CreatePacked(PixelFormat::BGRA, 32, 24, 99);
    ASSERT_TRUE(bgra.IsValid());
    EXPECT_EQ(bgra.stride_y, 32 * 4);
    EXPECT_NE(bgra.PlaneY(), nullptr);
    EXPECT_EQ(bgra.PlaneU(), nullptr);
    EXPECT_EQ(bgra.PlaneV(), nullptr);

    VideoFrame bad;
    EXPECT_FALSE(bad.IsValid());
    EXPECT_EQ(bad.PlaneY(), nullptr);
    bad.width = 16;
    bad.height = 16;
    bad.data.resize(10);
    EXPECT_FALSE(bad.IsValid());

    auto nv12 = VideoFrame::CreateNV12(32, 24, 555);
    ASSERT_TRUE(nv12.IsValid());
    EXPECT_EQ(nv12.format, PixelFormat::NV12);
    EXPECT_EQ(nv12.stride_y, 32);
    EXPECT_EQ(nv12.stride_u, 32);
    std::memset(nv12.MutablePlaneY(), 16, 32 * 24);
    std::memset(nv12.MutablePlaneU(), 128, 32 * 12);
    std::vector<uint8_t> bgra_out(32 * 24 * 4, 0);
    EXPECT_TRUE(nv12.CopyToBGRA(bgra_out.data(), 32 * 4));
    EXPECT_EQ(bgra_out[3], 0xFF);

    auto rgba = VideoFrame::CreatePacked(PixelFormat::RGBA, 8, 8, 1);
    ASSERT_TRUE(rgba.IsValid());
    uint8_t* px = rgba.MutablePlaneY();
    px[0] = 0x11;  // R
    px[1] = 0x22;  // G
    px[2] = 0x33;  // B
    px[3] = 0xFF;  // A
    std::vector<uint8_t> rgba_to_bgra(8 * 8 * 4, 0);
    EXPECT_TRUE(rgba.CopyToBGRA(rgba_to_bgra.data(), 8 * 4));
    EXPECT_EQ(rgba_to_bgra[0], 0x33);
    EXPECT_EQ(rgba_to_bgra[1], 0x22);
    EXPECT_EQ(rgba_to_bgra[2], 0x11);
    EXPECT_EQ(rgba_to_bgra[3], 0xFF);
}

TEST(MediaApiTest, OperationsBeforeInitializeFailCleanly) {
    auto client = WebRtcClient::Create();
    EXPECT_EQ(client->CreateVideoSource().error().code, ErrorCode::NotInitialized);
    EXPECT_EQ(client->CreateAudioSource().error().code, ErrorCode::NotInitialized);
    EXPECT_EQ(client->CreateVideoTrack("v0", nullptr).error().code, ErrorCode::NotInitialized);
    EXPECT_EQ(client->CreateAudioTrack("a0", nullptr).error().code, ErrorCode::NotInitialized);
}

TEST(MediaApiTest, VideoAndAudioSourceTrackSinksAndMediaStreamWork) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc_res = client->CreateVideoSource({.is_screencast = true, .needs_denoising = false});
    ASSERT_TRUE(vsrc_res.ok());
    auto vsrc = vsrc_res.value();
    EXPECT_TRUE(vsrc->Config().is_screencast);
    EXPECT_NE(advanced::GetNativeVideoSource(*vsrc), nullptr);

    auto vtrack_res = client->CreateVideoTrack("video-0", vsrc);
    ASSERT_TRUE(vtrack_res.ok());
    auto vtrack = vtrack_res.value();
    EXPECT_EQ(vtrack->Id(), "video-0");
    EXPECT_EQ(vtrack->Kind(), MediaKind::Video);
    EXPECT_EQ(vtrack->GetState(), TrackState::Live);
    EXPECT_TRUE(vtrack->IsEnabled());
    EXPECT_TRUE(vtrack->SetEnabled(false).ok());
    EXPECT_FALSE(vtrack->IsEnabled());
    EXPECT_TRUE(vtrack->SetEnabled(true).ok());
    EXPECT_TRUE(vtrack->SetContentHint(VideoContentHint::Detailed).ok());
    EXPECT_EQ(vtrack->GetContentHint(), VideoContentHint::Detailed);
    EXPECT_NE(advanced::GetNativeTrack(*vtrack), nullptr);
    EXPECT_NE(advanced::GetNativeVideoTrack(*vtrack), nullptr);

    auto vsink = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(vsink);

    // Push invalid frame -> error
    VideoFrame empty;
    EXPECT_EQ(vsrc->PushFrame(empty).code, ErrorCode::InvalidArgument);

    // Push valid I420, BGRA, and RGBA frames
    auto f1 = VideoFrame::CreateI420(64, 48, 33000);
    std::memset(f1.MutablePlaneY(), 120, static_cast<size_t>(64 * 48));
    ASSERT_TRUE(vsrc->PushFrame(f1).ok());

    auto f2 = VideoFrame::CreatePacked(PixelFormat::BGRA, 64, 48, 66000);
    ASSERT_TRUE(vsrc->PushFrame(f2).ok());

    auto f3 = VideoFrame::CreatePacked(PixelFormat::RGBA, 64, 48, 99000);
    ASSERT_TRUE(vsrc->PushFrame(f3).ok());

    EXPECT_EQ(vsrc->DeliveredFrames(), 3u);
    EXPECT_TRUE(vsink->WaitFrames(3, std::chrono::seconds(2)));
    EXPECT_EQ(vsink->LastWidth(), 64);

    // Removing / dropping sink stops further delivery cleanly
    vtrack->RemoveSink(vsink);
    auto f4 = VideoFrame::CreateI420(64, 48, 132000);
    ASSERT_TRUE(vsrc->PushFrame(f4).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(vsink->Count(), 3);

    // Audio source + track + local sink
    auto asrc_res = client->CreateAudioSource({.echo_cancellation = false});
    ASSERT_TRUE(asrc_res.ok());
    auto asrc = asrc_res.value();
    EXPECT_FALSE(asrc->Config().echo_cancellation);
    EXPECT_NE(advanced::GetNativeAudioSource(*asrc), nullptr);

    auto atrack_res = client->CreateAudioTrack("audio-0", asrc);
    ASSERT_TRUE(atrack_res.ok());
    auto atrack = atrack_res.value();
    EXPECT_EQ(atrack->Id(), "audio-0");
    EXPECT_EQ(atrack->Kind(), MediaKind::Audio);
    EXPECT_NE(advanced::GetNativeAudioTrack(*atrack), nullptr);

    auto asink = std::make_shared<CountingAudioSink>();
    atrack->AddSink(asink);

    std::vector<int16_t> pcm(480 * 2, 1000);
    EXPECT_EQ(asrc->PushPcm16(nullptr, 48000, 2, 480).code, ErrorCode::InvalidArgument);
    ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 2, 480).ok());
    EXPECT_EQ(asrc->DeliveredSamples(), 480u);
    EXPECT_GE(asink->Calls(), 1);
    EXPECT_EQ(asink->LastRate(), 48000);

    // MediaStream container semantics
    auto stream = MediaStream::Create("stream-main");
    EXPECT_EQ(stream->Id(), "stream-main");
    ASSERT_TRUE(stream->AddTrack(vtrack).ok());
    ASSERT_TRUE(stream->AddTrack(atrack).ok());
    EXPECT_EQ(stream->AddTrack(vtrack).code, ErrorCode::InvalidArgument);
    EXPECT_EQ(stream->GetTracks().size(), 2u);
    EXPECT_EQ(stream->GetVideoTracks().size(), 1u);
    EXPECT_EQ(stream->GetAudioTracks().size(), 1u);
    EXPECT_TRUE(stream->RemoveTrack("video-0").ok());
    EXPECT_EQ(stream->RemoveTrack("missing").code, ErrorCode::InvalidArgument);
    EXPECT_EQ(stream->GetTracks().size(), 1u);

    vtrack->ClearSinks();
    atrack->ClearSinks();
    client->Shutdown();
}

TEST(MediaApiTest, PeerConnectionTracksTransceiversAndCodecPreferencesWork) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto pc_res = client->CreatePeerConnection(PeerConnectionConfig{});
    ASSERT_TRUE(pc_res.ok());
    auto pc = pc_res.value();

    auto vsrc = client->CreateVideoSource().value();
    auto vtrack = client->CreateVideoTrack("cam-0", vsrc).value();

    auto sender_res = pc->AddTrack(vtrack, {"stream-0"});
    ASSERT_TRUE(sender_res.ok()) << sender_res.error().message;
    auto sender = sender_res.value();
    EXPECT_EQ(sender->Kind(), MediaKind::Video);
    EXPECT_NE(sender->Track(), nullptr);
    EXPECT_EQ(sender->Track()->Id(), "cam-0");
    ASSERT_EQ(sender->StreamIds().size(), 1u);
    EXPECT_EQ(sender->StreamIds()[0], "stream-0");
    EXPECT_NE(advanced::GetNativeRtpSender(*sender), nullptr);

    RtpEncodingConfig enc;
    enc.max_bitrate_bps = 1'200'000;
    enc.min_bitrate_bps = 150'000;
    enc.max_framerate = 30.0;
    enc.active = true;
    EXPECT_TRUE(sender->SetEncodingConfig(enc, DegradationPreference::MaintainResolution).ok());

    EXPECT_EQ(pc->GetSenders().size(), 1u);
    EXPECT_EQ(pc->GetTransceivers().size(), 1u);
    EXPECT_EQ(pc->GetReceivers().size(), 1u);

    // Transceiver + CodecPreferences check
    auto tx_list = pc->GetTransceivers();
    ASSERT_EQ(tx_list.size(), 1u);
    auto tx = tx_list[0];
    EXPECT_NE(advanced::GetNativeRtpTransceiver(*tx), nullptr);
    EXPECT_NE(tx->Receiver(), nullptr);
    EXPECT_NE(advanced::GetNativeRtpReceiver(*tx->Receiver()), nullptr);
    EXPECT_TRUE(tx->SetDirection(TransceiverDirection::SendOnly).ok());
    EXPECT_EQ(tx->Direction(), TransceiverDirection::SendOnly);

    EXPECT_TRUE(tx->SetCodecPreferences({"VP8"}).ok());
    EXPECT_TRUE(tx->SetCodecPreferences({"AV1"}).ok());
#ifdef __APPLE__
    EXPECT_TRUE(tx->SetCodecPreferences({"H265"}).ok());
    EXPECT_TRUE(tx->SetCodecPreferences({"HEVC"}).ok());
#endif
    EXPECT_TRUE(tx->SetCodecPreferences({"H264"}).ok());

    EXPECT_TRUE(pc->CreateDataChannel("heartbeat", {.ordered = true, .negotiated = true, .id = 0}).ok());
    std::promise<PeerStatsSummary> stats_p;
    auto stats_f = stats_p.get_future();
    pc->GetStatsSummary([&](const PeerStatsSummary& s) { stats_p.set_value(s); });
    ASSERT_EQ(stats_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    (void)stats_f.get();

    // Add transceiver by kind + replace sender track
    RtpTransceiverInit init;
    init.direction = TransceiverDirection::RecvOnly;
    auto atx_res = pc->AddTransceiver(MediaKind::Audio, init);
    ASSERT_TRUE(atx_res.ok()) << atx_res.error().message;
    EXPECT_EQ(atx_res.value()->Kind(), MediaKind::Audio);
    EXPECT_EQ(atx_res.value()->Direction(), TransceiverDirection::RecvOnly);

    auto vtrack2 = client->CreateVideoTrack("cam-1", vsrc).value();
    EXPECT_TRUE(sender->SetTrack(vtrack2).ok());
    EXPECT_EQ(sender->Track()->Id(), "cam-1");

    EXPECT_TRUE(pc->RemoveTrack(sender).ok());

    auto mics = client->GetAudioInputDevices();
    EXPECT_TRUE(mics.ok()) << mics.error().message;
    auto speakers = client->GetAudioOutputDevices();
    EXPECT_TRUE(speakers.ok()) << speakers.error().message;
    if (!mics.value().empty()) {
        EXPECT_TRUE(client->SetAudioInputDevice(mics.value()[0].name).ok());
    }
    if (!speakers.value().empty()) {
        EXPECT_TRUE(client->SetAudioOutputDevice(speakers.value()[0].name).ok());
    }
    EXPECT_TRUE(client->SetUseExternalAudioInput(true).ok());
    EXPECT_FALSE(client->SetAudioInputDevice("nonexistent-device-xyz-999").ok());
    EXPECT_FALSE(client->SetAudioOutputDevice("nonexistent-device-xyz-999").ok());

    pc->Close();
    client->Shutdown();
}

TEST(MediaApiTest, VideoFrameRejectsOverflowDimensionsSafely) {
    // Reject signed multiplication overflow (F-012) without UB or huge allocation.
    EXPECT_FALSE(VideoFrame::CreatePacked(PixelFormat::BGRA, INT_MAX, 4, 0).IsValid());
    EXPECT_FALSE(VideoFrame::CreatePacked(PixelFormat::BGRA, (INT_MAX / 4) + 1, 2, 0).IsValid());
    EXPECT_FALSE(VideoFrame::CreatePacked(PixelFormat::RGBA, 100000, 100000, 0).IsValid());
    EXPECT_FALSE(VideoFrame::CreateI420(INT_MAX, 4, 0).IsValid());
    EXPECT_FALSE(VideoFrame::CreateI420(0, 10, 0).IsValid());
    EXPECT_FALSE(VideoFrame::CreateI420(10, -2, 0).IsValid());

    VideoFrame bad;
    bad.format = PixelFormat::I420;
    bad.width = 640;
    bad.height = 480;
    bad.stride_y = INT_MAX;
    bad.stride_u = 320;
    bad.stride_v = 320;
    bad.data.resize(64);
    EXPECT_FALSE(bad.IsValid());

    std::vector<uint8_t> dst(64 * 4, 0);
    int stride = 64;
    EXPECT_FALSE(bad.CopyToBGRA(dst.data(), stride));
}

TEST(MediaApiTest, SourcesAndTracksSurviveClientShutdownSafely) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc_res = client->CreateVideoSource({.is_screencast = true});
    auto asrc_res = client->CreateAudioSource({.echo_cancellation = false});
    ASSERT_TRUE(vsrc_res.ok());
    ASSERT_TRUE(asrc_res.ok());
    auto vsrc = vsrc_res.value();
    auto asrc = asrc_res.value();

    auto vtrack_res = client->CreateVideoTrack("orphan-v", vsrc);
    auto atrack_res = client->CreateAudioTrack("orphan-a", asrc);
    ASSERT_TRUE(vtrack_res.ok());
    ASSERT_TRUE(atrack_res.ok());
    auto vtrack = vtrack_res.value();
    auto atrack = atrack_res.value();

    auto vsink = std::make_shared<CountingVideoSink>();
    auto asink = std::make_shared<CountingAudioSink>();
    vtrack->AddSink(vsink);
    atrack->AddSink(asink);

    // Shutdown factory while sources/tracks remain alive in caller shared_ptrs (R-002).
    client->Shutdown();

    auto frame = VideoFrame::CreateI420(64, 48, 1000);
    (void)vsrc->PushFrame(frame);

    std::vector<int16_t> pcm(480 * 2, 123);
    (void)asrc->PushPcm16(pcm.data(), 48000, 2, 480);

    vtrack->RemoveSink(vsink);
    atrack->RemoveSink(asink);
    vtrack.reset();
    atrack.reset();
    vsrc.reset();
    asrc.reset();
    client.reset();
}

TEST(MediaApiTest, VideoFrameBufferAndPoolRecycleAndConvertOddDimsSafely) {
    auto pool = std::make_shared<VideoFrameBufferPool>(4);
    auto pooled1 = pool->Acquire(PixelFormat::NV12, 19, 13);
    ASSERT_NE(pooled1, nullptr);
    ASSERT_TRUE(pooled1->IsValid());
    const uint8_t* ptr1 = pooled1->PlaneY();
    std::memset(pooled1->MutablePlaneY(), 0x42, pooled1->DataSize());
    pooled1.reset();  // returns backing vector to pool

    auto pooled2 = pool->Acquire(PixelFormat::NV12, 19, 13);
    ASSERT_NE(pooled2, nullptr);
    EXPECT_EQ(pooled2->PlaneY(), ptr1);  // recycled storage

    // Destroy pool while pooled2 is still alive -> safe lifetime.
    pool.reset();
    EXPECT_TRUE(pooled2->IsValid());

    // Verify ConvertToI420 handles odd BGRA dimensions cleanly.
    auto bgra = VideoFrameBuffer::CreatePacked(PixelFormat::BGRA, 15, 11);
    ASSERT_NE(bgra, nullptr);
    std::memset(bgra->MutablePlaneY(), 0x80, bgra->DataSize());
    auto i420 = VideoFrameBuffer::ConvertToI420(bgra->View(5000));
    ASSERT_NE(i420, nullptr);
    EXPECT_EQ(i420->width(), 15);
    EXPECT_EQ(i420->height(), 11);
    EXPECT_EQ(i420->format(), PixelFormat::I420);
}

TEST(MediaApiTest, LazyNativeSinkAndSharedBufferAndAudioVolumeWork) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc = client->CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client->CreateVideoTrack("lazy-v", vsrc).value();

    // Without sinks, PushFrame skips consumer delivery (AdaptFrame lazy drop when unattached).
    auto shared_buf = VideoFrameBuffer::CreateNV12(160, 120);
    ASSERT_NE(shared_buf, nullptr);
    std::memset(shared_buf->MutablePlaneY(), 110, shared_buf->DataSize());
    EXPECT_TRUE(vsrc->PushFrame(shared_buf, 1000).ok());
    EXPECT_EQ(vsrc->DeliveredFrames(), 0u);

    auto vsink = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(vsink);
    EXPECT_TRUE(vsrc->PushFrame(shared_buf, 2000).ok());
    EXPECT_GE(vsink->Count(), 1);
    EXPECT_GE(vsrc->DeliveredFrames(), 1u);

    const int before_detach = vsink->Count();
    vtrack->ClearSinks();
    EXPECT_TRUE(vsrc->PushFrame(shared_buf, 3000).ok());
    EXPECT_EQ(vsink->Count(), before_detach);

    // Per-AudioSource volume scaling + clamping.
    class CaptureAudioSink final : public AudioSink {
    public:
        void OnAudioData(const int16_t* pcm, int, size_t ch, size_t frames) override {
            if (pcm && frames > 0 && ch > 0) {
                last_sample.store(pcm[0], std::memory_order_relaxed);
            }
        }
        std::atomic<int16_t> last_sample{-1};
    };

    auto asrc = client->CreateAudioSource({.echo_cancellation = false, .input_mode = AudioInputMode::ExternalPcm}).value();
    auto atrack = client->CreateAudioTrack("vol-a", asrc).value();
    auto asink = std::make_shared<CaptureAudioSink>();
    atrack->AddSink(asink);

    std::vector<int16_t> pcm(480, 1000);
    EXPECT_DOUBLE_EQ(asrc->Volume(), 1.0);
    EXPECT_TRUE(asrc->SetVolume(0.5).ok());
    EXPECT_DOUBLE_EQ(asrc->Volume(), 0.5);
    EXPECT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
    EXPECT_EQ(asink->last_sample.load(), 500);

    EXPECT_TRUE(asrc->SetVolume(0.0).ok());
    EXPECT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
    EXPECT_EQ(asink->last_sample.load(), 0);
    EXPECT_FALSE(asrc->SetVolume(-0.1).ok());

    atrack->ClearSinks();
    client->Shutdown();
}

TEST(MediaApiTest, GetSenderAndReceiverCapabilitiesReturnVideoAndAudioCodecs) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto video_tx = client->GetSenderCapabilities(MediaKind::Video);
    ASSERT_TRUE(video_tx.ok()) << video_tx.error().message;
    ASSERT_FALSE(video_tx.value().empty());
    bool found_video = false;
    for (const auto& c : video_tx.value()) {
        EXPECT_FALSE(c.mime_type.empty());
        if (c.mime_type.find("H264") != std::string::npos ||
            c.mime_type.find("VP8") != std::string::npos ||
            c.mime_type.find("VP9") != std::string::npos) {
            EXPECT_GT(c.clock_rate, 0);
            found_video = true;
        }
    }
    EXPECT_TRUE(found_video);

    auto audio_rx = client->GetReceiverCapabilities(MediaKind::Audio);
    ASSERT_TRUE(audio_rx.ok()) << audio_rx.error().message;
    ASSERT_FALSE(audio_rx.value().empty());
    bool found_opus = false;
    for (const auto& c : audio_rx.value()) {
        if (c.mime_type.find("opus") != std::string::npos ||
            c.mime_type.find("OPUS") != std::string::npos) {
            EXPECT_GT(c.clock_rate, 0);
            found_opus = true;
        }
    }
    EXPECT_TRUE(found_opus);

    client->Shutdown();
}

TEST(MediaApiTest, SetEncodingConfigRejectsInvalidBitrateAndScaleOnAllPlatforms) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto pc = client->CreatePeerConnection(PeerConnectionConfig{}, nullptr).value();
    auto vsrc = client->CreateVideoSource({}).value();
    auto vtrack = client->CreateVideoTrack("enc-v0", vsrc).value();
    auto sender = pc->AddTrack(vtrack, {"enc-s0"}).value();

    RtpEncodingConfig bad_bitrate{};
    bad_bitrate.min_bitrate_bps = 1'500'000;
    bad_bitrate.max_bitrate_bps = 500'000;
    EXPECT_FALSE(sender->SetEncodingConfig(bad_bitrate).ok());

    RtpEncodingConfig bad_scale{};
    bad_scale.scale_resolution_down_by = 0.5;
    EXPECT_FALSE(sender->SetEncodingConfig(bad_scale).ok());

    RtpEncodingConfig valid_enc{};
    valid_enc.min_bitrate_bps = 150'000;
    valid_enc.max_bitrate_bps = 1'500'000;
    valid_enc.max_framerate = 30.0;
    valid_enc.scale_resolution_down_by = 2.0;
    const Error ok_err = sender->SetEncodingConfig(valid_enc);
    EXPECT_TRUE(ok_err.ok()) << ok_err.message;

    client->Shutdown();
}

TEST(MediaApiTest, GetStatsSummaryAndDiagnosticsInvokeCallbackEvenWhenClosed) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto pc = client->CreatePeerConnection(PeerConnectionConfig{}, nullptr).value();
    pc->Close();

    std::promise<PeerStatsSummary> summary_p;
    auto summary_f = summary_p.get_future();
    pc->GetStatsSummary([&](const PeerStatsSummary& s) { summary_p.set_value(s); });
    ASSERT_EQ(summary_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    (void)summary_f.get();

    std::promise<DiagnosticsSnapshot> diag_p;
    auto diag_f = diag_p.get_future();
    pc->GetDiagnostics([&](const DiagnosticsSnapshot& d) { diag_p.set_value(d); });
    ASSERT_EQ(diag_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    (void)diag_f.get();

    client->Shutdown();
}

TEST(MediaApiTest, GetHardwareCodecSupportReportsAdapterAndRespectsFlag) {
    auto uninit = WebRtcClient::Create(WebRtcClientConfig{});
    EXPECT_FALSE(uninit->GetHardwareCodecSupport().ok());

    WebRtcClientConfig hw_cfg;
    hw_cfg.log.min_level = LogLevel::None;
    hw_cfg.prefer_hardware_codecs = true;
    auto hw_client = WebRtcClient::Create(hw_cfg);
    ASSERT_TRUE(hw_client->Initialize().ok());
    auto hw_res = hw_client->GetHardwareCodecSupport();
    ASSERT_TRUE(hw_res.ok()) << hw_res.error().message;
    EXPECT_FALSE(hw_res.value().adapter_name.empty());
#ifdef __APPLE__
    EXPECT_TRUE(hw_res.value().h264_hw_encode);
    EXPECT_TRUE(hw_res.value().h264_hw_decode);
#endif
    hw_client->Shutdown();

    WebRtcClientConfig sw_cfg;
    sw_cfg.log.min_level = LogLevel::None;
    sw_cfg.prefer_hardware_codecs = false;
    auto sw_client = WebRtcClient::Create(sw_cfg);
    ASSERT_TRUE(sw_client->Initialize().ok());
    auto sw_res = sw_client->GetHardwareCodecSupport();
    ASSERT_TRUE(sw_res.ok()) << sw_res.error().message;
    EXPECT_FALSE(sw_res.value().h264_hw_encode);
    EXPECT_FALSE(sw_res.value().h265_hw_encode);
    EXPECT_FALSE(sw_res.value().av1_hw_encode);
    sw_client->Shutdown();
}

TEST(MediaApiTest, VideoFrameBufferNativeHandleLifecycleAndInvalidInputs) {
    EXPECT_EQ(VideoFrameBuffer::FromCvPixelBuffer(nullptr), nullptr);
    EXPECT_EQ(VideoFrameBuffer::FromD3D11Texture2D(nullptr), nullptr);

    int released_count = 0;
    auto deleter = [](void*, void* ctx) {
        if (ctx) ++(*static_cast<int*>(ctx));
    };

    int sentinel = 42;
    // Invalid type or zero dims must release handle cleanly and return nullptr.
    EXPECT_EQ(VideoFrameBuffer::WrapNativeHandle(
                  NativeBufferType::None, 640, 360, PixelFormat::NV12, &sentinel, deleter, &released_count),
              nullptr);
    EXPECT_EQ(released_count, 1);

    EXPECT_EQ(VideoFrameBuffer::WrapNativeHandle(
                  NativeBufferType::DmaBuf, 0, 360, PixelFormat::NV12, &sentinel, deleter, &released_count),
              nullptr);
    EXPECT_EQ(released_count, 2);

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());
    auto vsrc = client->CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client->CreateVideoTrack("native-v0", vsrc).value();
    auto vsink = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(vsink);

    {
        int aux = 99;
        auto buf = VideoFrameBuffer::WrapNativeHandle(
            NativeBufferType::DmaBuf, 640, 360, PixelFormat::NV12, &sentinel, deleter, &released_count, &aux);
        ASSERT_NE(buf, nullptr);
        EXPECT_TRUE(buf->IsValid());
        EXPECT_EQ(buf->width(), 640);
        EXPECT_EQ(buf->height(), 360);
        EXPECT_EQ(buf->native_type(), NativeBufferType::DmaBuf);
        EXPECT_EQ(buf->native_handle(), &sentinel);
        EXPECT_EQ(buf->native_aux_handle(), &aux);
        // Synthetic unsupported native handle fails gracefully without crashing.
        EXPECT_EQ(vsrc->PushFrame(buf, 1000).code, ErrorCode::Unsupported);
    }
    vtrack->ClearSinks();
    EXPECT_EQ(released_count, 3);
    client->Shutdown();
}

TEST(MediaApiTest, ThrowingCallbacksAndSinksAreContained) {
    class ThrowingVideoSink : public VideoSink {
    public:
        std::atomic<int> calls{0};
        void OnFrame(const VideoFrame&) override {
            ++calls;
            throw std::runtime_error("boom-video");
        }
    };
    class ThrowingAudioSink : public AudioSink {
    public:
        std::atomic<int> calls{0};
        void OnAudioData(const int16_t*, int, size_t, size_t) override {
            ++calls;
            throw 123;  // non-std exception
        }
    };
    class ThrowingObserver : public PeerConnectionObserver {
    public:
        std::atomic<int> sig_calls{0};
        std::atomic<int> ice_calls{0};
        void OnSignalingStateChanged(SignalingState) override {
            ++sig_calls;
            throw std::runtime_error("boom-sig");
        }
        void OnIceGatheringStateChanged(IceGatheringState) override {
            ++ice_calls;
            throw std::runtime_error("boom-ice-gather");
        }
    };

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    // Video sink exception must not block sibling sink or subsequent frame.
    auto vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto vtrack = client->CreateVideoTrack("throw-v0", vsrc).value();
    auto bad_vsink = std::make_shared<ThrowingVideoSink>();
    auto good_vsink = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(bad_vsink);
    vtrack->AddSink(good_vsink);
    auto frame = VideoFrame::CreateI420(64, 64, 1000);
    ASSERT_TRUE(vsrc->PushFrame(frame).ok());
    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 64, 34000)).ok());
    EXPECT_EQ(bad_vsink->calls.load(), 2);
    EXPECT_TRUE(good_vsink->WaitFrames(2, std::chrono::milliseconds(500)));

    // Audio sink exception must not block sibling sink or subsequent chunk.
    auto asrc = client->CreateAudioSource(
                          {.echo_cancellation = false, .input_mode = AudioInputMode::ExternalPcm})
                    .value();
    auto atrack = client->CreateAudioTrack("throw-a0", asrc).value();
    auto bad_asink = std::make_shared<ThrowingAudioSink>();
    auto good_asink = std::make_shared<CountingAudioSink>();
    atrack->AddSink(bad_asink);
    atrack->AddSink(good_asink);
    std::vector<int16_t> pcm(480, 0);
    ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
    ASSERT_TRUE(asrc->PushPcm16(pcm.data(), 48000, 1, 480).ok());
    EXPECT_EQ(bad_asink->calls.load(), 2);
    EXPECT_EQ(good_asink->Calls(), 2);

    // Observer & SDP/completion callback exceptions must not crash or drop later callbacks.
    auto obs = std::make_shared<ThrowingObserver>();
    auto pc = client->CreatePeerConnection(PeerConnectionConfig{}, obs).value();
    ASSERT_TRUE(pc->AddTrack(vtrack, {"s0"}).ok());
    std::promise<std::string> offer_sdp;
    std::atomic<int> offer_calls{0};
    pc->CreateOffer([&](Result<SessionDescription> res) {
        if (++offer_calls == 1) {
            ASSERT_TRUE(res.ok()) << res.error().message;
            offer_sdp.set_value(res.value().sdp);
        }
        throw std::runtime_error("boom-offer");
    });
    const std::string sdp = offer_sdp.get_future().get();

    std::promise<void> first_set_done;
    pc->SetLocalDescription({SdpType::Offer, sdp}, [&](Error err) {
        EXPECT_TRUE(err.ok()) << err.message;
        first_set_done.set_value();
        throw std::runtime_error("boom-set-local");
    });
    first_set_done.get_future().get();

    // A subsequent async callback on the same PC must still be delivered.
    std::promise<bool> second_done;
    pc->CreateOffer([&](Result<SessionDescription> res) {
        second_done.set_value(res.ok());
    });
    EXPECT_TRUE(second_done.get_future().get());
    EXPECT_GE(obs->sig_calls.load(), 1);

    pc->Close();
    client->Shutdown();
}

TEST(MediaApiTest, CloseWaitsForInFlightCallbackAndAllowsReentrantClose) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto vtrack = client->CreateVideoTrack("close-drain-v0", vsrc).value();

    // Case 1: Close() from another thread blocks until a sleeping callback completes.
    {
        auto pc = client->CreatePeerConnection(PeerConnectionConfig{}).value();
        ASSERT_TRUE(pc->AddTrack(vtrack, {"s0"}).ok());

        std::promise<void> entered;
        auto entered_f = entered.get_future();
        std::atomic<bool> callback_done{false};

        pc->CreateOffer([&](Result<SessionDescription>) {
            entered.set_value();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            callback_done.store(true, std::memory_order_release);
        });

        ASSERT_EQ(entered_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        const auto t0 = std::chrono::steady_clock::now();
        pc->Close();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_TRUE(callback_done.load(std::memory_order_acquire));
        EXPECT_GE(elapsed, std::chrono::milliseconds(80));
    }

    // Case 2: Reentrant Close() from inside the PC's own callback must not deadlock.
    {
        auto pc = client->CreatePeerConnection(PeerConnectionConfig{}).value();
        ASSERT_TRUE(pc->AddTrack(vtrack, {"s0"}).ok());

        std::promise<void> done;
        auto done_f = done.get_future();
        pc->CreateOffer([&](Result<SessionDescription>) {
            pc->Close();
            done.set_value();
        });

        ASSERT_EQ(done_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(pc->IsClosed());
    }

    client->Shutdown();
}

TEST(MediaApiTest, SinkDispatchHandlesReentrantAddRemoveAndExpiredSinks) {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto vtrack = client->CreateVideoTrack("reent-v0", vsrc).value();

    auto extra = std::make_shared<CountingVideoSink>();
    class MutatingSink : public VideoSink {
    public:
        MutatingSink(std::shared_ptr<VideoTrack> t, std::shared_ptr<VideoSink> e)
            : track_(std::move(t)), extra_(std::move(e)) {}
        void OnFrame(const VideoFrame&) override {
            if (calls.fetch_add(1) == 0) {
                track_->AddSink(extra_);
                track_->RemoveSink(self_.lock());
            }
        }
        std::atomic<int> calls{0};
        std::weak_ptr<VideoSink> self_;
        std::shared_ptr<VideoTrack> track_;
        std::shared_ptr<VideoSink> extra_;
    };

    auto mut = std::make_shared<MutatingSink>(vtrack, extra);
    mut->self_ = mut;
    auto ephemeral = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(mut);
    vtrack->AddSink(ephemeral);
    ephemeral.reset();  // expires before dispatch

    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 64, 1000)).ok());
    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 64, 34000)).ok());
    EXPECT_EQ(mut->calls.load(), 1);
    EXPECT_TRUE(extra->WaitFrames(1, std::chrono::milliseconds(500)));

    vtrack->ClearSinks();
    client->Shutdown();
}

TEST(MediaApiTest, VideoFrameViewSinkReceivesZeroCopyFramesAndCoexistsWithOwningSink) {
    class RecordingViewSink : public VideoFrameViewSink {
    public:
        void OnFrameView(const VideoFrameView& view) override {
            ASSERT_TRUE(view.IsValid());
            last_w.store(view.width);
            last_h.store(view.height);
            last_fmt.store(static_cast<int>(view.format));
            count.fetch_add(1);
        }
        std::atomic<int> count{0};
        std::atomic<int> last_w{0};
        std::atomic<int> last_h{0};
        std::atomic<int> last_fmt{-1};
    };
    class ThrowingViewSink : public VideoFrameViewSink {
    public:
        void OnFrameView(const VideoFrameView&) override {
            calls.fetch_add(1);
            throw std::runtime_error("boom-view-sink");
        }
        std::atomic<int> calls{0};
    };

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    ASSERT_TRUE(client->Initialize().ok());

    auto vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto vtrack = client->CreateVideoTrack("view-v0", vsrc).value();

    auto view_sink = std::make_shared<RecordingViewSink>();
    auto bad_view_sink = std::make_shared<ThrowingViewSink>();
    vtrack->AddViewSink(bad_view_sink);
    vtrack->AddViewSink(view_sink);

    // View-sink-only path must deliver valid frames without any owning VideoSink.
    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 48, 1000)).ok());
    EXPECT_EQ(bad_view_sink->calls.load(), 1);
    EXPECT_EQ(view_sink->count.load(), 1);
    EXPECT_EQ(view_sink->last_w.load(), 64);
    EXPECT_EQ(view_sink->last_h.load(), 48);

    // Coexistence with an owning VideoSink.
    auto owning_sink = std::make_shared<CountingVideoSink>();
    vtrack->AddSink(owning_sink);
    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 48, 34000)).ok());
    EXPECT_EQ(view_sink->count.load(), 2);
    EXPECT_EQ(owning_sink->Count(), 1);

    // Removing the owning sink must keep the view sink attached.
    vtrack->RemoveSink(owning_sink);
    ASSERT_TRUE(vsrc->PushFrame(VideoFrame::CreateI420(64, 48, 67000)).ok());
    EXPECT_EQ(view_sink->count.load(), 3);
    EXPECT_EQ(owning_sink->Count(), 1);

    vtrack->ClearSinks();
    client->Shutdown();
}

}  // namespace
