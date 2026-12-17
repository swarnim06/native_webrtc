#include "rocc/webrtc/webrtc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <numeric>
#include <string>
#include <vector>

namespace {

std::atomic<bool> g_count_allocs{false};
std::atomic<uint64_t> g_alloc_calls{0};
std::atomic<uint64_t> g_alloc_bytes{0};

}  // namespace

void* operator new(std::size_t sz) {
    if (g_count_allocs.load(std::memory_order_relaxed)) {
        g_alloc_calls.fetch_add(1, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(sz, std::memory_order_relaxed);
    }
    void* p = std::malloc(sz == 0 ? 1 : sz);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

void* operator new[](std::size_t sz) {
    return ::operator new(sz);
}

void operator delete[](void* p) noexcept {
    std::free(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    std::free(p);
}

namespace {

using namespace rocc::webrtc;
using Clock = std::chrono::steady_clock;

struct BenchStats {
    double mean_us{0.0};
    double p95_us{0.0};
    double allocs_per_op{0.0};
    double bytes_per_op{0.0};
};

class NullSink final : public VideoSink {
public:
    void OnFrame(const VideoFrame&) override {
        frames.fetch_add(1, std::memory_order_relaxed);
    }
    std::atomic<uint64_t> frames{0};
};

BenchStats ComputeStats(std::vector<double>& samples,
                        uint64_t alloc_calls,
                        uint64_t alloc_bytes,
                        int ops) {
    BenchStats out;
    if (samples.empty() || ops <= 0) return out;
    std::sort(samples.begin(), samples.end());
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    out.mean_us = sum / static_cast<double>(samples.size());
    const size_t p95_idx = std::min(samples.size() - 1, (samples.size() * 95) / 100);
    out.p95_us = samples[p95_idx];
    out.allocs_per_op = static_cast<double>(alloc_calls) / static_cast<double>(ops);
    out.bytes_per_op = static_cast<double>(alloc_bytes) / static_cast<double>(ops);
    return out;
}

VideoFrame MakePatternFrame(PixelFormat fmt, int width, int height) {
    VideoFrame frame = (fmt == PixelFormat::I420)
                           ? VideoFrame::CreateI420(width, height, 1000)
                           : (fmt == PixelFormat::NV12)
                                 ? VideoFrame::CreateNV12(width, height, 1000)
                                 : VideoFrame::CreatePacked(fmt, width, height, 1000);
    if (!frame.data.empty()) {
        std::memset(frame.data.data(), 0x5A, frame.data.size());
    }
    return frame;
}

void PrintRow(const std::string& label, const BenchStats& s) {
    std::cout << std::left << std::setw(42) << label
              << " mean=" << std::right << std::setw(8) << std::fixed << std::setprecision(1) << s.mean_us << " us"
              << "  p95=" << std::setw(8) << std::fixed << std::setprecision(1) << s.p95_us << " us"
              << "  allocs=" << std::setw(5) << std::fixed << std::setprecision(1) << s.allocs_per_op
              << "  bytes=" << std::setw(10) << std::fixed << std::setprecision(0) << s.bytes_per_op
              << "\n";
}

BenchStats RunSingleSourcePush(WebRtcClient& client,
                               PixelFormat fmt,
                               int width,
                               int height,
                               int warmup,
                               int iters,
                               bool attach_sink) {
    auto vsrc = client.CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client.CreateVideoTrack("bench-v", vsrc).value();
    auto sink = std::make_shared<NullSink>();
    if (attach_sink) {
        vtrack->AddSink(sink);
    }

    VideoFrame frame = MakePatternFrame(fmt, width, height);
    for (int i = 0; i < warmup; ++i) {
        frame.timestamp_us = static_cast<int64_t>(i + 1) * 16667;
        (void)vsrc->PushFrame(frame);
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        frame.timestamp_us = static_cast<int64_t>(warmup + i + 1) * 16667;
        const auto t0 = Clock::now();
        (void)vsrc->PushFrame(frame);
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    const uint64_t calls = g_alloc_calls.load(std::memory_order_relaxed);
    const uint64_t bytes = g_alloc_bytes.load(std::memory_order_relaxed);
    if (attach_sink) vtrack->RemoveSink(sink);
    return ComputeStats(samples, calls, bytes, iters);
}

BenchStats RunThreeConsoleFanout(WebRtcClient& client,
                                 PixelFormat fmt,
                                 int width,
                                 int height,
                                 int warmup,
                                 int iters,
                                 bool attach_sinks,
                                 bool use_shared_buffer) {
    std::vector<std::shared_ptr<VideoSource>> srcs;
    std::vector<std::shared_ptr<VideoTrack>> tracks;
    std::vector<std::shared_ptr<NullSink>> sinks;
    for (int i = 0; i < 3; ++i) {
        auto s = client.CreateVideoSource({.is_screencast = true}).value();
        auto t = client.CreateVideoTrack("console-" + std::to_string(i), s).value();
        if (attach_sinks) {
            auto sink = std::make_shared<NullSink>();
            t->AddSink(sink);
            sinks.push_back(std::move(sink));
        }
        srcs.push_back(std::move(s));
        tracks.push_back(std::move(t));
    }

    VideoFrame frame = MakePatternFrame(fmt, width, height);
    auto shared_buf = VideoFrameBuffer::CopyFrom(VideoFrameView::FromFrame(frame));
    for (int i = 0; i < warmup; ++i) {
        const int64_t ts = static_cast<int64_t>(i + 1) * 16667;
        frame.timestamp_us = ts;
        for (auto& s : srcs) {
            if (use_shared_buffer) {
                (void)s->PushFrame(shared_buf, ts);
            } else {
                (void)s->PushFrame(frame);
            }
        }
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        const int64_t ts = static_cast<int64_t>(warmup + i + 1) * 16667;
        frame.timestamp_us = ts;
        const auto t0 = Clock::now();
        for (auto& s : srcs) {
            if (use_shared_buffer) {
                (void)s->PushFrame(shared_buf, ts);
            } else {
                (void)s->PushFrame(frame);
            }
        }
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    for (size_t i = 0; i < tracks.size() && i < sinks.size(); ++i) {
        tracks[i]->RemoveSink(sinks[i]);
    }
    return ComputeStats(samples,
                        g_alloc_calls.load(std::memory_order_relaxed),
                        g_alloc_bytes.load(std::memory_order_relaxed),
                        iters);
}

BenchStats RunAudioUnalignedPush(WebRtcClient& client, int iters, bool active_pc_transport) {
    if (active_pc_transport) {
        (void)client.SetUseExternalAudioInput(true);
    }
    auto asrc = client.CreateAudioSource({.echo_cancellation = false, .input_mode = AudioInputMode::ExternalPcm}).value();
    auto atrack = client.CreateAudioTrack("bench-a", asrc).value();
    std::shared_ptr<PeerConnection> pc;
    if (active_pc_transport) {
        pc = client.CreatePeerConnection(PeerConnectionConfig{}).value();
        (void)pc->AddTrack(atrack, {"bench-audio"});
        std::promise<Result<SessionDescription>> offer_p;
        auto offer_f = offer_p.get_future();
        pc->CreateOffer([&](Result<SessionDescription> r) { offer_p.set_value(std::move(r)); });
        auto offer = offer_f.get();
        if (offer.ok()) {
            std::promise<Error> set_p;
            auto set_f = set_p.get_future();
            pc->SetLocalDescription(offer.value(), [&](Error e) { set_p.set_value(std::move(e)); });
            (void)set_f.get();
        }
    }
    // Use 441 frames (not a 10ms multiple at 48kHz=480) to stress accumulation path.
    std::vector<int16_t> pcm(441 * 2, 1200);
    for (int i = 0; i < 20; ++i) {
        (void)asrc->PushPcm16(pcm.data(), 48000, 2, 441);
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        const auto t0 = Clock::now();
        (void)asrc->PushPcm16(pcm.data(), 48000, 2, 441);
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    if (pc) pc->Close();
    return ComputeStats(samples,
                        g_alloc_calls.load(std::memory_order_relaxed),
                        g_alloc_bytes.load(std::memory_order_relaxed),
                        iters);
}

}  // namespace

int main() {
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    auto client = WebRtcClient::Create(cfg);
    auto init_err = client->Initialize();
    if (!init_err.ok()) {
        std::cerr << "Init failed: " << init_err.message << "\n";
        return 1;
    }

    std::cout << "=== ROCC Native WebRTC Media Pipeline Benchmark ===\n";
    struct Case {
        const char* name;
        PixelFormat fmt;
        int w;
        int h;
        int iters;
    };
    const std::vector<Case> cases = {
        {"720p  BGRA", PixelFormat::BGRA, 1280, 720, 60},
        {"720p  I420", PixelFormat::I420, 1280, 720, 60},
        {"720p  NV12", PixelFormat::NV12, 1280, 720, 60},
        {"1080p BGRA", PixelFormat::BGRA, 1920, 1080, 60},
        {"1080p RGBA", PixelFormat::RGBA, 1920, 1080, 60},
        {"1080p I420", PixelFormat::I420, 1920, 1080, 60},
        {"1080p NV12", PixelFormat::NV12, 1920, 1080, 60},
        {"2160p BGRA", PixelFormat::BGRA, 3840, 2160, 30},
        {"2160p I420", PixelFormat::I420, 3840, 2160, 30},
        {"2160p NV12", PixelFormat::NV12, 3840, 2160, 30},
    };

    std::cout << "\n-- Single VideoSource (no local sink -> lazy drop) --\n";
    for (const auto& c : cases) {
        PrintRow(c.name, RunSingleSourcePush(*client, c.fmt, c.w, c.h, 5, c.iters, false));
    }

    std::cout << "\n-- Single VideoSource (with local VideoSink) --\n";
    PrintRow("1080p BGRA + local sink", RunSingleSourcePush(*client, PixelFormat::BGRA, 1920, 1080, 5, 40, true));
    PrintRow("1080p RGBA + local sink", RunSingleSourcePush(*client, PixelFormat::RGBA, 1920, 1080, 5, 40, true));
    PrintRow("1080p I420 + local sink", RunSingleSourcePush(*client, PixelFormat::I420, 1920, 1080, 5, 40, true));
    PrintRow("1080p NV12 + local sink", RunSingleSourcePush(*client, PixelFormat::NV12, 1920, 1080, 5, 40, true));
    PrintRow("2160p BGRA + local sink", RunSingleSourcePush(*client, PixelFormat::BGRA, 3840, 2160, 3, 20, true));
    PrintRow("2160p NV12 + local sink", RunSingleSourcePush(*client, PixelFormat::NV12, 3840, 2160, 3, 20, true));

    std::cout << "\n-- 3-Console VideoSource Fan-Out (no sink vs active VideoFrame vs SharedBuf) --\n";
    PrintRow("3x 1080p NV12 fanout (no sink)", RunThreeConsoleFanout(*client, PixelFormat::NV12, 1920, 1080, 5, 30, false, false));
    PrintRow("3x 1080p BGRA fanout (active)", RunThreeConsoleFanout(*client, PixelFormat::BGRA, 1920, 1080, 5, 30, true, false));
    PrintRow("3x 1080p NV12 fanout (active Copy)", RunThreeConsoleFanout(*client, PixelFormat::NV12, 1920, 1080, 5, 30, true, false));
    PrintRow("3x 1080p NV12 fanout (SharedBuf)", RunThreeConsoleFanout(*client, PixelFormat::NV12, 1920, 1080, 5, 30, true, true));
    PrintRow("3x 1080p I420 fanout (SharedBuf)", RunThreeConsoleFanout(*client, PixelFormat::I420, 1920, 1080, 5, 30, true, true));
    PrintRow("3x 2160p NV12 fanout (active Copy)", RunThreeConsoleFanout(*client, PixelFormat::NV12, 3840, 2160, 3, 20, true, false));
    PrintRow("3x 2160p NV12 fanout (SharedBuf)", RunThreeConsoleFanout(*client, PixelFormat::NV12, 3840, 2160, 3, 20, true, true));

    std::cout << "\n-- Audio ExternalPcm (unaligned 441 samples @ 48kHz) --\n";
    PrintRow("48kHz stereo unaligned (no PC)", RunAudioUnalignedPush(*client, 1000, false));
    PrintRow("48kHz stereo unaligned (active PC)", RunAudioUnalignedPush(*client, 1000, true));

    client->Shutdown();
    return 0;
}
