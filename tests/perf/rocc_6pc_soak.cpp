#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/resource.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <cstdio>
#include <sys/resource.h>
#endif

namespace {

using namespace rocc::webrtc;
using Clock = std::chrono::steady_clock;

uint64_t GetProcessRssBytes() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<uint64_t>(info.resident_size);
    }
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<uint64_t>(pmc.WorkingSetSize);
    }
#elif defined(__linux__)
    std::FILE* fp = std::fopen("/proc/self/statm", "r");
    if (fp) {
        long sz = 0, rss = 0;
        if (std::fscanf(fp, "%ld %ld", &sz, &rss) == 2 && rss > 0) {
            std::fclose(fp);
            return static_cast<uint64_t>(rss) * 4096ull;
        }
        std::fclose(fp);
    }
#endif
    return 0;
}

double GetProcessCpuSeconds() {
#if defined(__APPLE__) || defined(__linux__)
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        return static_cast<double>(ru.ru_utime.tv_sec) +
               static_cast<double>(ru.ru_utime.tv_usec) * 1e-6 +
               static_cast<double>(ru.ru_stime.tv_sec) +
               static_cast<double>(ru.ru_stime.tv_usec) * 1e-6;
    }
#elif defined(_WIN32)
    FILETIME creation{}, exit_t{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_t, &kernel, &user)) {
        auto to_sec = [](const FILETIME& ft) -> double {
            ULARGE_INTEGER u{};
            u.LowPart = ft.dwLowDateTime;
            u.HighPart = ft.dwHighDateTime;
            return static_cast<double>(u.QuadPart) * 1e-7;
        };
        return to_sec(kernel) + to_sec(user);
    }
#endif
    return 0.0;
}

class SoakVideoSink final : public VideoSink {
public:
    void OnFrame(const VideoFrame&) override {
        frames_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t Count() const { return frames_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint64_t> frames_{0};
};

class SoakAudioSink final : public AudioSink {
public:
    void OnAudioData(const int16_t*, int, size_t, size_t) override {
        calls_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t Count() const { return calls_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint64_t> calls_{0};
};

class SoakObserver final : public PeerConnectionObserver {
public:
    std::weak_ptr<PeerConnection> remote;
    std::shared_ptr<SoakVideoSink> vsink;
    std::shared_ptr<SoakAudioSink> asink;
    std::atomic<uint64_t> dc_msgs{0};
    std::atomic<uint64_t> errors{0};

    void OnIceCandidate(const IceCandidate& c) override {
        if (auto r = remote.lock()) {
            (void)r->AddIceCandidate(c);
        }
    }
    void OnConnectionStateChanged(PeerConnectionState s) override {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = s;
        cv_.notify_all();
    }
    void OnError(const Error&) override {
        errors.fetch_add(1, std::memory_order_relaxed);
    }
    void OnDataChannelMessage(const std::string&, const std::string&) override {
        dc_msgs.fetch_add(1, std::memory_order_relaxed);
    }
    void OnTrack(const RemoteTrackInfo& info) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            retained_tracks_.push_back(info);
        }
        if (info.video_track && vsink) info.video_track->AddSink(vsink);
        if (info.audio_track && asink) info.audio_track->AddSink(asink);
    }
    bool WaitConnected(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&] {
            return state_ == PeerConnectionState::Connected;
        });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    PeerConnectionState state_{PeerConnectionState::New};
    std::vector<RemoteTrackInfo> retained_tracks_;
};

struct Pair {
    std::shared_ptr<PeerConnection> tx;
    std::shared_ptr<PeerConnection> rx;
    std::shared_ptr<SoakObserver> tx_obs;
    std::shared_ptr<SoakObserver> rx_obs;
    std::shared_ptr<SoakVideoSink> vsink;
    std::shared_ptr<SoakAudioSink> asink;
    std::shared_ptr<RtpSender> vsender;
};

bool Negotiate(Pair& p) {
    std::promise<Result<SessionDescription>> op;
    auto of = op.get_future();
    p.tx->CreateOffer([&](Result<SessionDescription> r) { op.set_value(std::move(r)); });
    auto offer = of.get();
    if (!offer.ok()) return false;
    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future(), f2 = p2.get_future();
        p.tx->SetLocalDescription(offer.value(), [&](Error e) { p1.set_value(std::move(e)); });
        p.rx->SetRemoteDescription(offer.value(), [&](Error e) { p2.set_value(std::move(e)); });
        if (!f1.get().ok() || !f2.get().ok()) return false;
    }
    std::promise<Result<SessionDescription>> ap;
    auto af = ap.get_future();
    p.rx->CreateAnswer([&](Result<SessionDescription> r) { ap.set_value(std::move(r)); });
    auto ans = af.get();
    if (!ans.ok()) return false;
    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future(), f2 = p2.get_future();
        p.rx->SetLocalDescription(ans.value(), [&](Error e) { p1.set_value(std::move(e)); });
        p.tx->SetRemoteDescription(ans.value(), [&](Error e) { p2.set_value(std::move(e)); });
        if (!f1.get().ok() || !f2.get().ok()) return false;
    }
    return true;
}

struct SoakOptions {
    std::string tier{"smoke"};
    int duration_sec{60};
    int warmup_sec{5};
    int interval_sec{5};
    int ice_restart_interval_sec{30};
    int console_w{1280};
    int console_h{720};
    int console_fps{30};
    double max_rss_growth_pct{25.0};
    double max_rss_growth_mb{96.0};
};

bool ParseArgs(int argc, char* argv[], SoakOptions& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << name << "\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") {
            std::cout
                << "Usage: rocc_6pc_soak [options]\n"
                << "  --tier <smoke|extended|prerelease|release>  (60s | 1h | 4h | 8h)\n"
                << "  --duration-sec <N>             Override total duration in seconds\n"
                << "  --warmup-sec <N>               Warmup period before RSS baseline (default 5)\n"
                << "  --interval-sec <N>             Telemetry reporting interval (default 5)\n"
                << "  --ice-restart-sec <N>          Periodic ICE restart cadence (default 30, 0=off)\n"
                << "  --console-1080p                Use 1920x1080 console video instead of 1280x720\n"
                << "  --max-rss-growth-pct <P>       Fail if relative RSS growth exceeds P% (default 25)\n"
                << "  --max-rss-growth-mb <M>        Fail if absolute RSS growth exceeds M MiB (default 96)\n";
            return false;
        } else if (a == "--tier") {
            if (const char* v = val("--tier")) {
                o.tier = v;
                if (o.tier == "smoke") o.duration_sec = 60;
                else if (o.tier == "extended") o.duration_sec = 3600;
                else if (o.tier == "prerelease") o.duration_sec = 14400;
                else if (o.tier == "release") o.duration_sec = 28800;
                else {
                    std::cerr << "Unknown tier: " << o.tier << "\n";
                    return false;
                }
            } else return false;
        } else if (a == "--duration-sec") {
            if (const char* v = val("--duration-sec")) o.duration_sec = std::atoi(v);
            else return false;
        } else if (a == "--warmup-sec") {
            if (const char* v = val("--warmup-sec")) o.warmup_sec = std::atoi(v);
            else return false;
        } else if (a == "--interval-sec") {
            if (const char* v = val("--interval-sec")) o.interval_sec = std::atoi(v);
            else return false;
        } else if (a == "--ice-restart-sec") {
            if (const char* v = val("--ice-restart-sec")) o.ice_restart_interval_sec = std::atoi(v);
            else return false;
        } else if (a == "--console-1080p") {
            o.console_w = 1920;
            o.console_h = 1080;
        } else if (a == "--max-rss-growth-pct") {
            if (const char* v = val("--max-rss-growth-pct")) o.max_rss_growth_pct = std::atof(v);
            else return false;
        } else if (a == "--max-rss-growth-mb") {
            if (const char* v = val("--max-rss-growth-mb")) o.max_rss_growth_mb = std::atof(v);
            else return false;
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            return false;
        }
    }
    if (o.duration_sec <= 0) o.duration_sec = 5;
    if (o.warmup_sec >= o.duration_sec) o.warmup_sec = (std::max)(1, o.duration_sec / 4);
    if (o.interval_sec <= 0) o.interval_sec = 5;
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    SoakOptions opts;
    if (!ParseArgs(argc, argv, opts)) {
        return 1;
    }

    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::Warning;
    cfg.prefer_hardware_codecs = true;
    auto client = WebRtcClient::Create(cfg);
    if (!client || !client->Initialize().ok()) {
        std::cerr << "[Soak] WebRtcClient::Initialize() failed\n";
        return 1;
    }
    (void)client->SetUseExternalAudioInput(true);

    auto console_src = client->CreateVideoSource({.is_screencast = true}).value();
    auto console_track = client->CreateVideoTrack("soak-console-v", console_src).value();
    auto call_vsrc = client->CreateVideoSource({.is_screencast = false}).value();
    auto call_vtrack = client->CreateVideoTrack("soak-call-v", call_vsrc).value();
    auto call_asrc = client->CreateAudioSource({.echo_cancellation = false,
                                                .input_mode = AudioInputMode::ExternalPcm}).value();
    auto call_atrack = client->CreateAudioTrack("soak-call-a", call_asrc).value();

    std::vector<Pair> console_pairs(3);
    std::vector<Pair> call_pairs(3);
    for (int i = 0; i < 3; ++i) {
        auto& c = console_pairs[i];
        c.tx_obs = std::make_shared<SoakObserver>();
        c.rx_obs = std::make_shared<SoakObserver>();
        c.vsink = std::make_shared<SoakVideoSink>();
        c.rx_obs->vsink = c.vsink;
        c.tx = client->CreatePeerConnection(PeerConnectionConfig{}, c.tx_obs).value();
        c.rx = client->CreatePeerConnection(PeerConnectionConfig{}, c.rx_obs).value();
        c.tx_obs->remote = c.rx;
        c.rx_obs->remote = c.tx;
        (void)c.tx->CreateDataChannel("km");
        c.vsender = c.tx->AddTrack(console_track, {"rocc_console_stream"}).value();
        RtpEncodingConfig enc;
        enc.max_bitrate_bps = (i == 1) ? 800'000 : 4'000'000;
        enc.max_framerate = static_cast<double>(opts.console_fps);
        (void)c.vsender->SetEncodingConfig(enc);
        if (!Negotiate(c)) return 2;

        auto& a = call_pairs[i];
        a.tx_obs = std::make_shared<SoakObserver>();
        a.rx_obs = std::make_shared<SoakObserver>();
        a.vsink = std::make_shared<SoakVideoSink>();
        a.asink = std::make_shared<SoakAudioSink>();
        a.rx_obs->vsink = a.vsink;
        a.rx_obs->asink = a.asink;
        a.tx = client->CreatePeerConnection(PeerConnectionConfig{}, a.tx_obs).value();
        a.rx = client->CreatePeerConnection(PeerConnectionConfig{}, a.rx_obs).value();
        a.tx_obs->remote = a.rx;
        a.rx_obs->remote = a.tx;
        a.vsender = a.tx->AddTrack(call_vtrack, {"rocc_call_stream"}).value();
        (void)a.tx->AddTrack(call_atrack, {"rocc_call_stream"});
        if (!Negotiate(a)) return 2;
    }

    for (int i = 0; i < 3; ++i) {
        if (!console_pairs[i].tx_obs->WaitConnected(std::chrono::seconds(10)) ||
            !call_pairs[i].tx_obs->WaitConnected(std::chrono::seconds(10))) {
            std::cerr << "[Soak] Failed initial ICE connection for tech " << i << "\n";
            return 2;
        }
    }

    std::cout << "=== ROCC 6-PC Endurance Soak ===\n"
              << "tier=" << opts.tier << " duration=" << opts.duration_sec
              << "s warmup=" << opts.warmup_sec << "s console=" << opts.console_w << "x" << opts.console_h
              << "@" << opts.console_fps << "fps maxRssGrowth=" << opts.max_rss_growth_pct << "% / "
              << opts.max_rss_growth_mb << "MiB\n";

    auto console_buf = VideoFrameBuffer::CreateNV12(opts.console_w, opts.console_h);
    std::memset(console_buf->MutablePlaneY(), 0x50, console_buf->DataSize());
    auto call_buf = VideoFrameBuffer::CreateI420(640, 480);
    std::memset(call_buf->MutablePlaneY(), 0x64, call_buf->DataSize());
    std::vector<int16_t> pcm(480, 750);

    const auto start = Clock::now();
    auto last_report = start;
    auto last_ice_restart = start;
    double prev_cpu = GetProcessCpuSeconds();
    auto prev_wall = start;

    bool baseline_captured = false;
    uint64_t warmup_rss = 0;
    uint64_t prev_console_dec = 0;
    uint64_t prev_call_dec = 0;
    uint64_t ice_restarts = 0;
    int64_t tick = 0;
    int restart_idx = 0;
    int stalled_intervals = 0;
    bool failed = false;

    const int frame_period_ms = (std::max)(16, 1000 / (std::max)(1, opts.console_fps));
    while (true) {
        const auto now = Clock::now();
        const double elapsed_s = std::chrono::duration<double>(now - start).count();
        if (elapsed_s >= static_cast<double>(opts.duration_sec)) break;

        ++tick;
        const int64_t ts = tick * frame_period_ms * 1000LL;
        (void)console_src->PushFrame(console_buf, ts);
        (void)call_vsrc->PushFrame(call_buf, ts);
        (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
        if ((tick % 10) == 0) {
            for (int i = 0; i < 3; ++i) {
                (void)console_pairs[i].tx->SendData("km", "{\"soak\":true}");
            }
        }

        if (!baseline_captured && elapsed_s >= static_cast<double>(opts.warmup_sec)) {
            baseline_captured = true;
            warmup_rss = GetProcessRssBytes();
            for (int i = 0; i < 3; ++i) {
                prev_console_dec += console_pairs[i].vsink->Count();
                prev_call_dec += call_pairs[i].vsink->Count();
            }
        }

        if (opts.ice_restart_interval_sec > 0 &&
            std::chrono::duration<double>(now - last_ice_restart).count() >=
                static_cast<double>(opts.ice_restart_interval_sec)) {
            last_ice_restart = now;
            auto& target = console_pairs[restart_idx % 3];
            if (target.tx->RestartIce().ok() && Negotiate(target)) {
                ++ice_restarts;
            }
            ++restart_idx;
        }

        if (std::chrono::duration<double>(now - last_report).count() >=
            static_cast<double>(opts.interval_sec)) {
            last_report = now;
            const uint64_t rss = GetProcessRssBytes();
            const double cpu_now = GetProcessCpuSeconds();
            const double d_wall = std::chrono::duration<double>(now - prev_wall).count();
            const double cpu_pct = d_wall > 0.0 ? ((cpu_now - prev_cpu) / d_wall) * 100.0 : 0.0;
            prev_cpu = cpu_now;
            prev_wall = now;

            uint64_t c_dec = 0, a_dec = 0, a_aud = 0, dc_rx = 0, errs = 0;
            for (int i = 0; i < 3; ++i) {
                c_dec += console_pairs[i].vsink->Count();
                a_dec += call_pairs[i].vsink->Count();
                a_aud += call_pairs[i].asink->Count();
                dc_rx += console_pairs[i].rx_obs->dc_msgs.load();
                errs += console_pairs[i].tx_obs->errors.load() +
                        call_pairs[i].tx_obs->errors.load();
            }

            double growth_pct = 0.0;
            double growth_mb = 0.0;
            if (baseline_captured && warmup_rss > 0 && rss > warmup_rss) {
                growth_pct = 100.0 * static_cast<double>(rss - warmup_rss) / static_cast<double>(warmup_rss);
                growth_mb = static_cast<double>(rss - warmup_rss) / (1024.0 * 1024.0);
            }

            std::cout << "[Soak t=" << std::fixed << std::setprecision(1) << elapsed_s << "s]"
                      << " rss=" << std::setprecision(1) << (static_cast<double>(rss) / (1024.0 * 1024.0)) << "MiB"
                      << " growth=" << std::setprecision(1) << growth_pct << "% (" << growth_mb << "MiB)"
                      << " cpu=" << cpu_pct << "%"
                      << " consoleDec=" << c_dec
                      << " callDec=" << a_dec
                      << " audCb=" << a_aud
                      << " dcRx=" << dc_rx
                      << " iceRestarts=" << ice_restarts
                      << " errs=" << errs << "\n";

            // Request all receiver diagnostics concurrently so this report adds
            // at most one bounded wait rather than six serial waits.
            auto request_decoder_diag = [](const std::shared_ptr<PeerConnection>& pc) {
                auto promise = std::make_shared<std::promise<DiagnosticsSnapshot>>();
                auto future = promise->get_future();
                pc->GetDiagnostics([promise](const DiagnosticsSnapshot& snapshot) {
                    promise->set_value(snapshot);
                });
                return future;
            };
            std::vector<std::future<DiagnosticsSnapshot>> decoder_futures;
            decoder_futures.reserve(6);
            for (int i = 0; i < 3; ++i) {
                decoder_futures.push_back(request_decoder_diag(console_pairs[i].rx));
                decoder_futures.push_back(request_decoder_diag(call_pairs[i].rx));
            }
            std::cout << "  decoderImpls=";
            const auto diag_deadline = Clock::now() + std::chrono::seconds(1);
            for (size_t i = 0; i < decoder_futures.size(); ++i) {
                if (i != 0) std::cout << ",";
                if (decoder_futures[i].wait_until(diag_deadline) != std::future_status::ready) {
                    std::cout << "timeout";
                    continue;
                }
                const auto decoder_diag = decoder_futures[i].get();
                const std::string label = (i % 2 == 0)
                    ? ("console-" + std::to_string(i / 2))
                    : ("call-" + std::to_string(i / 2));
                if (decoder_diag.inbound_video.empty()) {
                    std::cout << label << ":n/a";
                } else {
                    const auto& inbound = decoder_diag.inbound_video[0];
                    std::cout << label << ":"
                              << (inbound.decoder_implementation.empty() ? "unknown" : inbound.decoder_implementation)
                              << "/" << (inbound.codec_name.empty() ? "unknown" : inbound.codec_name);
                }
            }
            std::cout << "\n";

            if (baseline_captured) {
                if (c_dec == prev_console_dec || a_dec == prev_call_dec) {
                    if (++stalled_intervals >= 2) {
                        std::cerr << "[Soak] FAIL: frame delivery stalled\n";
                        failed = true;
                        break;
                    }
                } else {
                    stalled_intervals = 0;
                }
                prev_console_dec = c_dec;
                prev_call_dec = a_dec;
                if (growth_pct > opts.max_rss_growth_pct && growth_mb > opts.max_rss_growth_mb) {
                    std::cerr << "[Soak] FAIL: RSS growth exceeded threshold ("
                              << growth_pct << "% / " << growth_mb << "MiB)\n";
                    failed = true;
                    break;
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(frame_period_ms));
    }

    for (int i = 0; i < 3; ++i) {
        console_pairs[i].tx->Close();
        console_pairs[i].rx->Close();
        call_pairs[i].tx->Close();
        call_pairs[i].rx->Close();
    }
    client->Shutdown();
    std::cout << "[Soak] " << (failed ? "FAILED" : "PASSED") << "\n";
    return failed ? 1 : 0;
}
