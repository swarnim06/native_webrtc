#include "rocc/webrtc/webrtc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#include <mach/mach.h>
#include <sys/resource.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <cstdio>
#include <sys/resource.h>
#endif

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
    double p50_us{0.0};
    double p95_us{0.0};
    double p99_us{0.0};
    double allocs_per_op{0.0};
    double bytes_per_op{0.0};
};


struct E2ELatencyTracker {
    using TimePoint = Clock::time_point;

    void BeginMeasurement() {
        std::lock_guard<std::mutex> lock(mu_);
        measurement_start_ = Clock::now();
        measuring_ = true;
    }

    void MarkSubmitted(uint32_t sequence, TimePoint submitted_at) {
        std::lock_guard<std::mutex> lock(mu_);
        submitted_[sequence] = submitted_at;
    }

    bool RecordReceived(uint32_t sequence, TimePoint received_at, double& latency_ms) {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = submitted_.find(sequence);
        if (it == submitted_.end() || !measuring_) return false;
        latency_ms = std::chrono::duration<double, std::milli>(received_at - it->second).count();
        return true;
    }

    double TimeToFirstFrameMs(TimePoint received_at) const {
        std::lock_guard<std::mutex> lock(mu_);
        return std::chrono::duration<double, std::milli>(received_at - measurement_start_).count();
    }

private:
    friend class E2ELatencySink;
    mutable std::mutex mu_;
    std::unordered_map<uint32_t, TimePoint> submitted_;
    TimePoint measurement_start_{};
    bool measuring_{false};
};

struct E2ELatencySummary {
    size_t samples{0};
    double p50_ms{0.0};
    double p95_ms{0.0};
    double max_ms{0.0};
    double ttff_ms{-1.0};
    uint64_t marker_misses{0};
};

class E2ELatencySink final : public VideoSink {
public:
    explicit E2ELatencySink(std::shared_ptr<E2ELatencyTracker> tracker)
        : tracker_(std::move(tracker)) {}

    void OnFrame(const VideoFrame& frame) override {
        frames.fetch_add(1, std::memory_order_relaxed);
        const uint32_t sequence = DecodeSequence(frame);
        if (sequence == 0) return;  // Warm-up frames are intentionally unmarked.
        const auto received_at = Clock::now();
        double latency_ms = 0.0;
        if (!tracker_->RecordReceived(sequence, received_at, latency_ms)) {
            marker_misses_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> lock(mu_);
        samples_ms_.push_back(latency_ms);
        if (ttff_ms_ < 0.0) ttff_ms_ = tracker_->TimeToFirstFrameMs(received_at);
    }

    E2ELatencySummary Summary() const {
        std::lock_guard<std::mutex> lock(mu_);
        E2ELatencySummary out;
        out.samples = samples_ms_.size();
        out.ttff_ms = ttff_ms_;
        out.marker_misses = marker_misses_.load(std::memory_order_relaxed);
        if (samples_ms_.empty()) return out;
        auto sorted = samples_ms_;
        std::sort(sorted.begin(), sorted.end());
        const auto percentile = [&sorted](double p) {
            const size_t rank = static_cast<size_t>(std::ceil(p * static_cast<double>(sorted.size())));
            const size_t index = (std::min)(sorted.size() - 1, rank == 0 ? 0 : rank - 1);
            return sorted[index];
        };
        out.p50_ms = percentile(0.50);
        out.p95_ms = percentile(0.95);
        out.max_ms = sorted.back();
        return out;
    }

    std::atomic<uint64_t> frames{0};

private:
    static uint32_t DecodeSequence(const VideoFrame& frame) {
        constexpr int kBits = 32;
        constexpr int kCellWidth = 16;
        constexpr int kCellHeight = 16;
        const uint8_t* y = frame.PlaneY();
        const int stride = frame.stride_y;
        if (!y || stride < frame.width || frame.width < kBits * kCellWidth ||
            frame.height < kCellHeight) return 0;
        uint32_t sequence = 0;
        for (int bit = 0; bit < kBits; ++bit) {
            uint64_t sum = 0;
            for (int row = 4; row < 12; ++row) {
                for (int col = 4; col < 12; ++col) {
                    sum += y[static_cast<size_t>(row) * static_cast<size_t>(stride) +
                             static_cast<size_t>(bit * kCellWidth + col)];
                }
            }
            if ((sum / 64u) >= 128u) sequence |= (1u << bit);
        }
        return sequence;
    }

    std::shared_ptr<E2ELatencyTracker> tracker_;
    mutable std::mutex mu_;
    std::vector<double> samples_ms_;
    double ttff_ms_{-1.0};
    std::atomic<uint64_t> marker_misses_{0};
};

void StampSequence(VideoFrameBuffer& buffer, uint32_t sequence, uint8_t background) {
    std::memset(buffer.MutablePlaneY(), background, buffer.DataSize());
    constexpr int kBits = 32;
    constexpr int kCellWidth = 16;
    constexpr int kCellHeight = 16;
    uint8_t* y = buffer.MutablePlaneY();
    const int stride = buffer.stride_y();
    for (int bit = 0; bit < kBits; ++bit) {
        const uint8_t value = (sequence & (1u << bit)) ? 220u : 32u;
        for (int row = 0; row < kCellHeight; ++row) {
            std::memset(y + static_cast<size_t>(row) * static_cast<size_t>(stride) +
                            static_cast<size_t>(bit * kCellWidth),
                        value, kCellWidth);
        }
    }
}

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
    const auto percentile = [&samples](double p) {
        const size_t rank = static_cast<size_t>(std::ceil(p * static_cast<double>(samples.size())));
        const size_t index = (std::min)(samples.size() - 1, rank == 0 ? 0 : rank - 1);
        return samples[index];
    };
    out.p50_us = percentile(0.50);
    out.p95_us = percentile(0.95);
    out.p99_us = percentile(0.99);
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
              << "  p50=" << std::setw(8) << std::fixed << std::setprecision(1) << s.p50_us << " us"
              << "  p95=" << std::setw(8) << std::fixed << std::setprecision(1) << s.p95_us << " us"
              << "  p99=" << std::setw(8) << std::fixed << std::setprecision(1) << s.p99_us << " us"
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

#ifdef __APPLE__
BenchStats RunThreeConsoleMacGpuFanout(WebRtcClient& client, int width, int height, int warmup, int iters) {
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef iosurf = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurf);
    CFRelease(iosurf);
    CVPixelBufferRef px = nullptr;
    CVPixelBufferCreate(
        kCFAllocatorDefault, static_cast<size_t>(width), static_cast<size_t>(height),
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &px);
    CFRelease(attrs);
    auto gpu_buf = VideoFrameBuffer::FromCvPixelBuffer(px);
    if (px) CVPixelBufferRelease(px);

    std::vector<std::shared_ptr<VideoSource>> srcs;
    std::vector<std::shared_ptr<VideoTrack>> trks;
    std::vector<std::shared_ptr<NullSink>> sinks;
    for (int i = 0; i < 3; ++i) {
        auto s = client.CreateVideoSource({.is_screencast = true}).value();
        auto t = client.CreateVideoTrack("gpu-f" + std::to_string(i), s).value();
        auto k = std::make_shared<NullSink>();
        t->AddSink(k);
        srcs.push_back(std::move(s));
        trks.push_back(std::move(t));
        sinks.push_back(std::move(k));
    }

    for (int i = 0; i < warmup; ++i) {
        for (auto& s : srcs) (void)s->PushFrame(gpu_buf, static_cast<int64_t>(i + 1) * 16667);
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        const int64_t ts = static_cast<int64_t>(warmup + i + 1) * 16667;
        const auto t0 = Clock::now();
        for (auto& s : srcs) {
            (void)s->PushFrame(gpu_buf, ts);
        }
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    for (size_t i = 0; i < 3; ++i) trks[i]->RemoveSink(sinks[i]);
    return ComputeStats(samples,
                        g_alloc_calls.load(std::memory_order_relaxed),
                        g_alloc_bytes.load(std::memory_order_relaxed),
                        iters);
}

BenchStats RunActivePcVideoSubmit(WebRtcClient& client, bool use_gpu_cvpixel, int width, int height, int warmup, int iters) {
    struct BenchObs final : public PeerConnectionObserver {
        std::weak_ptr<PeerConnection> remote;
        std::mutex mu;
        std::condition_variable cv;
        bool connected{false};
        void OnIceCandidate(const IceCandidate& c) override {
            if (auto r = remote.lock()) (void)r->AddIceCandidate(c);
        }
        void OnConnectionStateChanged(PeerConnectionState s) override {
            std::lock_guard<std::mutex> lock(mu);
            if (s == PeerConnectionState::Connected) connected = true;
            cv.notify_all();
        }
        void WaitConnected() {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, std::chrono::seconds(5), [&] { return connected; });
        }
    };
    auto obs1 = std::make_shared<BenchObs>();
    auto obs2 = std::make_shared<BenchObs>();
    auto pc1 = client.CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client.CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->remote = pc2;
    obs2->remote = pc1;

    auto vsrc = client.CreateVideoSource({.is_screencast = true}).value();
    auto vtrack = client.CreateVideoTrack("gpu-bench", vsrc).value();
    (void)pc1->AddTrack(vtrack, {"bench-stream"});
    auto txs = pc1->GetTransceivers();
    if (!txs.empty()) {
        (void)txs[0]->SetCodecPreferences({"H264"});
    }
    {
        std::promise<Result<SessionDescription>> op;
        auto of = op.get_future();
        pc1->CreateOffer([&](Result<SessionDescription> r) { op.set_value(std::move(r)); });
        auto offer = of.get();
        if (offer.ok()) {
            std::promise<Error> p1, p2;
            auto f1 = p1.get_future();
            auto f2 = p2.get_future();
            pc1->SetLocalDescription(offer.value(), [&](Error e) { p1.set_value(std::move(e)); });
            pc2->SetRemoteDescription(offer.value(), [&](Error e) { p2.set_value(std::move(e)); });
            (void)f1.get();
            (void)f2.get();
            std::promise<Result<SessionDescription>> ap;
            auto af = ap.get_future();
            pc2->CreateAnswer([&](Result<SessionDescription> r) { ap.set_value(std::move(r)); });
            auto ans = af.get();
            if (ans.ok()) {
                std::promise<Error> p3, p4;
                auto f3 = p3.get_future();
                auto f4 = p4.get_future();
                pc2->SetLocalDescription(ans.value(), [&](Error e) { p3.set_value(std::move(e)); });
                pc1->SetRemoteDescription(ans.value(), [&](Error e) { p4.set_value(std::move(e)); });
                (void)f3.get();
                (void)f4.get();
            }
        }
    }
    obs1->WaitConnected();
    obs2->WaitConnected();

    std::shared_ptr<VideoFrameBuffer> buf;
    if (use_gpu_cvpixel) {
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFMutableDictionaryRef iosurf = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, iosurf);
        CFRelease(iosurf);
        CVPixelBufferRef px = nullptr;
        CVPixelBufferCreate(
            kCFAllocatorDefault, static_cast<size_t>(width), static_cast<size_t>(height),
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &px);
        CFRelease(attrs);
        buf = VideoFrameBuffer::FromCvPixelBuffer(px);
        if (px) CVPixelBufferRelease(px);
    } else {
        buf = VideoFrameBuffer::CreateNV12(width, height);
        std::memset(buf->MutablePlaneY(), 0x5A, buf->DataSize());
    }

    for (int i = 0; i < warmup; ++i) {
        (void)vsrc->PushFrame(buf, static_cast<int64_t>(i + 1) * 16667);
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        const int64_t ts = static_cast<int64_t>(warmup + i + 1) * 16667;
        const auto t0 = Clock::now();
        (void)vsrc->PushFrame(buf, ts);
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    pc1->Close();
    pc2->Close();
    return ComputeStats(samples,
                        g_alloc_calls.load(std::memory_order_relaxed),
                        g_alloc_bytes.load(std::memory_order_relaxed),
                        iters);
}
#endif

BenchStats RunSixPcRoccFanoutBenchmark(WebRtcClient& client,
                                        int console_w,
                                        int console_h,
                                        int call_w,
                                        int call_h,
                                        int warmup,
                                        int iters) {
    (void)client.SetUseExternalAudioInput(true);
    auto console_src = client.CreateVideoSource({.is_screencast = true}).value();
    auto console_track = client.CreateVideoTrack("bench-6pc-console-v", console_src).value();
    auto call_vsrc = client.CreateVideoSource({.is_screencast = false}).value();
    auto call_vtrack = client.CreateVideoTrack("bench-6pc-call-v", call_vsrc).value();
    auto call_asrc = client.CreateAudioSource({.echo_cancellation = false,
                                                .input_mode = AudioInputMode::ExternalPcm}).value();
    auto call_atrack = client.CreateAudioTrack("bench-6pc-call-a", call_asrc).value();

    std::vector<std::shared_ptr<PeerConnection>> pcs;
    pcs.reserve(6);
    for (int i = 0; i < 3; ++i) {
        auto c_pc = client.CreatePeerConnection(PeerConnectionConfig{}).value();
        (void)c_pc->CreateDataChannel("km");
        (void)c_pc->AddTrack(console_track, {"rocc_console_stream"});
        std::promise<Result<SessionDescription>> op;
        auto of = op.get_future();
        c_pc->CreateOffer([&](Result<SessionDescription> r) { op.set_value(std::move(r)); });
        auto offer = of.get();
        if (offer.ok()) {
            std::promise<Error> sp;
            auto sf = sp.get_future();
            c_pc->SetLocalDescription(offer.value(), [&](Error e) { sp.set_value(std::move(e)); });
            (void)sf.get();
        }
        pcs.push_back(std::move(c_pc));

        auto a_pc = client.CreatePeerConnection(PeerConnectionConfig{}).value();
        (void)a_pc->AddTrack(call_vtrack, {"rocc_call_stream"});
        (void)a_pc->AddTrack(call_atrack, {"rocc_call_stream"});
        std::promise<Result<SessionDescription>> op2;
        auto of2 = op2.get_future();
        a_pc->CreateOffer([&](Result<SessionDescription> r) { op2.set_value(std::move(r)); });
        auto offer2 = of2.get();
        if (offer2.ok()) {
            std::promise<Error> sp2;
            auto sf2 = sp2.get_future();
            a_pc->SetLocalDescription(offer2.value(), [&](Error e) { sp2.set_value(std::move(e)); });
            (void)sf2.get();
        }
        pcs.push_back(std::move(a_pc));
    }

    auto console_buf = VideoFrameBuffer::CreateNV12(console_w, console_h);
    std::memset(console_buf->MutablePlaneY(), 0x4C, console_buf->DataSize());
    auto call_buf = VideoFrameBuffer::CreateI420(call_w, call_h);
    std::memset(call_buf->MutablePlaneY(), 0x62, call_buf->DataSize());
    std::vector<int16_t> pcm(480, 1000);

    for (int i = 0; i < warmup; ++i) {
        const int64_t ts = static_cast<int64_t>(i + 1) * 16667;
        (void)console_src->PushFrame(console_buf, ts);
        (void)call_vsrc->PushFrame(call_buf, ts);
        (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
    }

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(iters));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < iters; ++i) {
        const int64_t ts = static_cast<int64_t>(warmup + i + 1) * 16667;
        const auto t0 = Clock::now();
        (void)console_src->PushFrame(console_buf, ts);
        (void)call_vsrc->PushFrame(call_buf, ts);
        (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }

    g_count_allocs.store(false, std::memory_order_release);
    for (auto& pc : pcs) {
        if (pc) pc->Close();
    }
    return ComputeStats(samples,
                        g_alloc_calls.load(std::memory_order_relaxed),
                        g_alloc_bytes.load(std::memory_order_relaxed),
                        iters);
}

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

std::string NormalizeCodecName(std::string name);
std::string ResolveVideoCodecName(const std::vector<RtpCodecCapabilityInfo>& caps,
                                  const std::string& requested_name);
bool ApplyVideoCodecPreference(const std::shared_ptr<RtpTransceiver>& transceiver,
                               const std::string& codec_name,
                               const char* label);

bool RunConnectedSixPcRoccBenchmark(WebRtcClient& client,
                                    int console_w,
                                    int console_h,
                                    int console_fps,
                                    int call_w,
                                    int call_h,
                                    int duration_ms,
                                    const std::string& codec_name,
                                    const std::string& codec_preference_name) {
    struct BenchObs final : public PeerConnectionObserver {
        std::weak_ptr<PeerConnection> remote;
        std::shared_ptr<E2ELatencySink> vsink;
        std::mutex mu;
        std::condition_variable cv;
        bool connected{false};
        Clock::time_point setup_started{};
        double setup_ms{-1.0};
        bool dc_open{false};
        std::atomic<uint64_t> dc_rx_msgs{0};
        std::atomic<uint64_t> dc_rx_bytes{0};
        std::vector<RemoteTrackInfo> retained_tracks;

        void OnIceCandidate(const IceCandidate& c) override {
            if (auto r = remote.lock()) (void)r->AddIceCandidate(c);
        }
        void OnConnectionStateChanged(PeerConnectionState s) override {
            std::lock_guard<std::mutex> lock(mu);
            if (s == PeerConnectionState::Connected && !connected) {
                connected = true;
                if (setup_started != Clock::time_point{}) {
                    setup_ms = std::chrono::duration<double, std::milli>(Clock::now() - setup_started).count();
                }
            }
            cv.notify_all();
        }
        void OnDataChannelStateChanged(const std::string& label, bool is_open) override {
            if (label == "km" && is_open) {
                std::lock_guard<std::mutex> lock(mu);
                dc_open = true;
                cv.notify_all();
            }
        }
        void OnDataChannelMessage(const std::string&, const std::string& msg) override {
            dc_rx_msgs.fetch_add(1, std::memory_order_relaxed);
            dc_rx_bytes.fetch_add(msg.size(), std::memory_order_relaxed);
        }
        void OnTrack(const RemoteTrackInfo& info) override {
            {
                std::lock_guard<std::mutex> lock(mu);
                retained_tracks.push_back(info);
            }
            if (info.video_track && vsink) info.video_track->AddSink(vsink);
        }
        bool WaitConnected() {
            std::unique_lock<std::mutex> lock(mu);
            return cv.wait_for(lock, std::chrono::seconds(10), [&] { return connected; });
        }
    };

    struct Pair {
        std::shared_ptr<PeerConnection> tx;
        std::shared_ptr<PeerConnection> rx;
        std::shared_ptr<BenchObs> tx_obs;
        std::shared_ptr<BenchObs> rx_obs;
        std::shared_ptr<E2ELatencySink> rx_vsink;
        std::shared_ptr<RtpSender> vsender;
    };

    auto negotiate = [](Pair& p) {
        std::promise<Result<SessionDescription>> op;
        auto of = op.get_future();
        p.tx->CreateOffer([&](Result<SessionDescription> r) { op.set_value(std::move(r)); });
        auto offer = of.get();
        if (!offer.ok()) return;
        {
            std::promise<Error> e1, e2;
            auto f1 = e1.get_future(), f2 = e2.get_future();
            p.tx->SetLocalDescription(offer.value(), [&](Error e) { e1.set_value(std::move(e)); });
            p.rx->SetRemoteDescription(offer.value(), [&](Error e) { e2.set_value(std::move(e)); });
            (void)f1.get();
            (void)f2.get();
        }
        std::promise<Result<SessionDescription>> ap;
        auto af = ap.get_future();
        p.rx->CreateAnswer([&](Result<SessionDescription> r) { ap.set_value(std::move(r)); });
        auto ans = af.get();
        if (!ans.ok()) return;
        {
            std::promise<Error> e1, e2;
            auto f1 = e1.get_future(), f2 = e2.get_future();
            p.rx->SetLocalDescription(ans.value(), [&](Error e) { e1.set_value(std::move(e)); });
            p.tx->SetRemoteDescription(ans.value(), [&](Error e) { e2.set_value(std::move(e)); });
            (void)f1.get();
            (void)f2.get();
        }
    };

    (void)client.SetUseExternalAudioInput(true);
    auto console_src = client.CreateVideoSource({.is_screencast = true}).value();
    auto console_track = client.CreateVideoTrack("conn-6pc-console-v", console_src).value();
    auto call_vsrc = client.CreateVideoSource({.is_screencast = false}).value();
    auto call_vtrack = client.CreateVideoTrack("conn-6pc-call-v", call_vsrc).value();
    auto call_asrc = client.CreateAudioSource({.echo_cancellation = false,
                                                .input_mode = AudioInputMode::ExternalPcm}).value();
    auto call_atrack = client.CreateAudioTrack("conn-6pc-call-a", call_asrc).value();

    auto latency_tracker = std::make_shared<E2ELatencyTracker>();
    std::vector<Pair> console_pairs(3);
    std::vector<Pair> call_pairs(3);
    for (int i = 0; i < 3; ++i) {
        auto& c = console_pairs[i];
        c.tx_obs = std::make_shared<BenchObs>();
        c.rx_obs = std::make_shared<BenchObs>();
        c.rx_vsink = std::make_shared<E2ELatencySink>(latency_tracker);
        c.rx_obs->vsink = c.rx_vsink;
        c.tx = client.CreatePeerConnection(PeerConnectionConfig{}, c.tx_obs).value();
        c.rx = client.CreatePeerConnection(PeerConnectionConfig{}, c.rx_obs).value();
        c.tx_obs->remote = c.rx;
        c.rx_obs->remote = c.tx;
        (void)c.tx->CreateDataChannel("km");
        c.vsender = c.tx->AddTrack(console_track, {"rocc_console_stream"}).value();
        c.tx_obs->setup_started = Clock::now();
        c.rx_obs->setup_started = c.tx_obs->setup_started;
        bool codec_pref_ok = true;
        for (const auto& tx : c.tx->GetTransceivers()) {
            codec_pref_ok &= ApplyVideoCodecPreference(tx, codec_preference_name, "console sender");
        }
        RtpEncodingConfig c_enc;
        c_enc.max_bitrate_bps = (i == 1) ? 500'000 : 4'000'000;
        c_enc.min_bitrate_bps = 150'000;
        c_enc.max_framerate = static_cast<double>(console_fps);
        (void)c.vsender->SetEncodingConfig(c_enc, DegradationPreference::MaintainResolution);
        negotiate(c);

        auto& a = call_pairs[i];
        a.tx_obs = std::make_shared<BenchObs>();
        a.rx_obs = std::make_shared<BenchObs>();
        a.rx_vsink = std::make_shared<E2ELatencySink>(latency_tracker);
        a.rx_obs->vsink = a.rx_vsink;
        a.tx = client.CreatePeerConnection(PeerConnectionConfig{}, a.tx_obs).value();
        a.rx = client.CreatePeerConnection(PeerConnectionConfig{}, a.rx_obs).value();
        a.tx_obs->remote = a.rx;
        a.rx_obs->remote = a.tx;
        a.vsender = a.tx->AddTrack(call_vtrack, {"rocc_call_stream"}).value();
        a.tx_obs->setup_started = Clock::now();
        a.rx_obs->setup_started = a.tx_obs->setup_started;
        (void)a.tx->AddTrack(call_atrack, {"rocc_call_stream"});
        for (const auto& tx : a.tx->GetTransceivers()) {
            codec_pref_ok &= ApplyVideoCodecPreference(tx, codec_preference_name, "call sender");
        }
        if (!codec_pref_ok) {
            return false;
        }
        RtpEncodingConfig a_enc;
        a_enc.max_bitrate_bps = 1'500'000;
        a_enc.max_framerate = 30.0;
        (void)a.vsender->SetEncodingConfig(a_enc, DegradationPreference::Balanced);
        negotiate(a);
    }

    bool all_connected = true;
    for (int i = 0; i < 3; ++i) {
        all_connected &= console_pairs[i].tx_obs->WaitConnected();
        all_connected &= console_pairs[i].rx_obs->WaitConnected();
        all_connected &= call_pairs[i].tx_obs->WaitConnected();
        all_connected &= call_pairs[i].rx_obs->WaitConnected();
    }

    auto console_buf = VideoFrameBuffer::CreateNV12(console_w, console_h);
    std::memset(console_buf->MutablePlaneY(), 0x52, console_buf->DataSize());
    auto call_buf = VideoFrameBuffer::CreateI420(call_w, call_h);
    std::memset(call_buf->MutablePlaneY(), 0x67, call_buf->DataSize());
    std::vector<int16_t> pcm(480, 900);

    // Warm up 5 ticks so encoders allocate initial state.
    for (int i = 1; i <= 5; ++i) {
        const int64_t ts = static_cast<int64_t>(i) * 33'333;
        (void)console_src->PushFrame(console_buf, ts);
        (void)call_vsrc->PushFrame(call_buf, ts);
        (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    const uint64_t rss_start = GetProcessRssBytes();
    const double cpu_start = GetProcessCpuSeconds();
    const auto wall_start = Clock::now();
    const int frame_period_us = 1'000'000 / (std::max)(1, console_fps);
    const int total_ticks = (std::max)(10, (duration_ms * (std::max)(1, console_fps)) / 1000);
    VideoFrameBufferPool console_frame_pool(16);
    VideoFrameBufferPool call_frame_pool(16);
    latency_tracker->BeginMeasurement();

    std::vector<double> tick_samples;
    tick_samples.reserve(static_cast<size_t>(total_ticks));
    g_alloc_calls.store(0, std::memory_order_relaxed);
    g_alloc_bytes.store(0, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_release);

    for (int i = 0; i < total_ticks; ++i) {
        const int64_t ts = static_cast<int64_t>(6 + i) * frame_period_us;
        const uint32_t sequence = static_cast<uint32_t>(i + 1);
        auto stamped_console = console_frame_pool.Acquire(PixelFormat::NV12, console_w, console_h);
        auto stamped_call = call_frame_pool.Acquire(PixelFormat::I420, call_w, call_h);
        StampSequence(*stamped_console, sequence, 0x52);
        StampSequence(*stamped_call, sequence, 0x67);
        const auto submitted_at = Clock::now();
        latency_tracker->MarkSubmitted(sequence, submitted_at);
        const auto t0 = submitted_at;
        (void)console_src->PushFrame(stamped_console, ts);
        (void)call_vsrc->PushFrame(stamped_call, ts);
        for (int a = 0; a < 3; ++a) {
            (void)call_asrc->PushPcm16(pcm.data(), 48000, 1, 480);
        }
        for (int c = 0; c < 3; ++c) {
            (void)console_pairs[c].tx->SendData("km", "{\"x\":10,\"y\":20}");
        }
        const auto t1 = Clock::now();
        tick_samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        std::this_thread::sleep_for(std::chrono::microseconds(frame_period_us));
    }
    g_count_allocs.store(false, std::memory_order_release);

    const double wall_sec = std::chrono::duration<double>(Clock::now() - wall_start).count();
    const double cpu_sec = GetProcessCpuSeconds() - cpu_start;
    const double cpu_pct = wall_sec > 0.0 ? (cpu_sec / wall_sec) * 100.0 : 0.0;
    const uint64_t rss_end = GetProcessRssBytes();
    const BenchStats tick_stats = ComputeStats(
        tick_samples,
        g_alloc_calls.load(std::memory_order_relaxed),
        g_alloc_bytes.load(std::memory_order_relaxed),
        total_ticks);

    std::cout << "Connected=" << (all_connected ? "YES" : "NO")
              << " wall=" << std::fixed << std::setprecision(2) << wall_sec << "s"
              << " cpuTime=" << cpu_sec << "s (" << std::setprecision(1) << cpu_pct << "% 1-core)"
              << " rss=" << (rss_end / (1024 * 1024)) << "MiB"
              << " (delta=" << (static_cast<int64_t>(rss_end) - static_cast<int64_t>(rss_start)) / 1024
              << "KiB)\n";
    std::cout << "Tick percentiles measure local six-peer source-submit loop duration, not encode/decode or end-to-end frame latency.\n";
    PrintRow("6-PC connected tick", tick_stats);

    auto print_pc_diag = [&codec_name](const char* label, Pair& p) {
        auto dp = std::make_shared<std::promise<DiagnosticsSnapshot>>();
        auto df = dp->get_future();
        p.tx->GetDiagnostics([dp](const DiagnosticsSnapshot& d) { dp->set_value(d); });
        if (df.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            std::cout << "  " << label << " sender-diagnostics=timeout\n";
            return;
        }
        const auto d = df.get();
        auto rx_dp = std::make_shared<std::promise<DiagnosticsSnapshot>>();
        auto rx_df = rx_dp->get_future();
        p.rx->GetDiagnostics([rx_dp](const DiagnosticsSnapshot& rx_d) { rx_dp->set_value(rx_d); });
        DiagnosticsSnapshot rx_d;
        const bool have_rx_diag = rx_df.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (have_rx_diag) rx_d = rx_df.get();
        uint32_t enc_frames = 0;
        double encode_time_sec = 0.0;
        uint64_t tx_bytes = 0;
        double target_bps = 0.0;
        double fps = 0.0;
        std::string impl = "?";
        bool hw = false;
        if (!d.outbound_video.empty()) {
            const auto& v = d.outbound_video[0];
            enc_frames = v.frames_encoded;
            encode_time_sec = v.total_encode_time_sec;
            tx_bytes = v.bytes_sent;
            target_bps = v.target_bitrate_bps;
            fps = v.frames_per_second;
            impl = v.encoder_implementation.empty() ? "?" : v.encoder_implementation;
            hw = v.is_hardware_encoder;
        }
        uint32_t dec_frames = 0;
        double decode_time_sec = 0.0;
        uint32_t dec_dropped = 0;
        uint32_t freeze_count = 0;
        std::string decoder_impl = have_rx_diag ? "?" : "diag-timeout";
        std::string decoder_codec = "?";
        std::string codec_match = "unknown";
        if (have_rx_diag && !rx_d.inbound_video.empty()) {
            const auto& v = rx_d.inbound_video[0];
            dec_frames = v.frames_decoded;
            decode_time_sec = v.total_decode_time_sec;
            dec_dropped = v.frames_dropped;
            freeze_count = v.freeze_count;
            decoder_impl = v.decoder_implementation.empty() ? "?" : v.decoder_implementation;
            decoder_codec = v.codec_name.empty() ? "?" : v.codec_name;
            codec_match = NormalizeCodecName(decoder_codec) == NormalizeCodecName(codec_name) ? "yes" : "NO";
        }
        // RTCStats encode/decode time values are cumulative seconds. Dividing by
        // completed frames yields mean codec processing time, not frame latency.
        const double encode_avg_ms = enc_frames > 0
            ? (encode_time_sec * 1000.0) / static_cast<double>(enc_frames) : 0.0;
        const double decode_avg_ms = dec_frames > 0
            ? (decode_time_sec * 1000.0) / static_cast<double>(dec_frames) : 0.0;
        uint64_t audio_bytes = d.audio.bytes_sent;
        double rtt_ms = d.transport.current_rtt_ms;
        std::cout << "  " << std::left << std::setw(11) << label
                  << " enc=" << std::setw(4) << enc_frames
                  << " dec=" << std::setw(4) << (dec_frames != 0 ? dec_frames : p.rx_vsink->frames.load())
                  << " fps=" << std::setw(5) << std::fixed << std::setprecision(1) << fps
                  << " txB=" << std::setw(8) << tx_bytes
                  << " targetKbps=" << std::setw(6) << static_cast<long>(target_bps / 1000.0)
                  << " audB=" << std::setw(6) << audio_bytes
                  << " dcRx=" << std::setw(3) << p.rx_obs->dc_rx_msgs.load()
                  << " rttMs=" << std::setw(5) << std::setprecision(2) << rtt_ms
                  << " encAvgMs=" << std::setprecision(3) << encode_avg_ms
                  << " decAvgMs=" << decode_avg_ms
                  << " encImpl=" << impl << " encHw=" << (hw ? 1 : 0)
                  << " decImpl=" << decoder_impl << " decCodec=" << decoder_codec
                  << " codecMatch=" << codec_match << " decDropped=" << dec_dropped
                  << " freezes=" << freeze_count
                  << " setupMs=" << std::fixed << std::setprecision(1) << p.tx_obs->setup_ms << "\n";
    };

    auto print_e2e = [](const char* label, const std::shared_ptr<E2ELatencySink>& sink) {
        const auto s = sink->Summary();
        std::cout << "  E2E " << std::left << std::setw(10) << label
                  << " e2eP50Ms=" << std::fixed << std::setprecision(2) << s.p50_ms
                  << " e2eP95Ms=" << s.p95_ms
                  << " e2eMaxMs=" << s.max_ms
                  << " ttffMs=" << s.ttff_ms
                  << " samples=" << s.samples
                  << " markerMisses=" << s.marker_misses << "\n";
    };
    for (int i = 0; i < 3; ++i) {
        print_pc_diag(("Console-" + std::to_string(i)).c_str(), console_pairs[i]);
        print_e2e(("Console-" + std::to_string(i)).c_str(), console_pairs[i].rx_vsink);
    }
    for (int i = 0; i < 3; ++i) {
        print_pc_diag(("Call-" + std::to_string(i)).c_str(), call_pairs[i]);
        print_e2e(("Call-" + std::to_string(i)).c_str(), call_pairs[i].rx_vsink);
    }

    for (int i = 0; i < 3; ++i) {
        console_pairs[i].tx->Close();
        console_pairs[i].rx->Close();
        call_pairs[i].tx->Close();
        call_pairs[i].rx->Close();
    }
    return all_connected;
}


std::string NormalizeCodecName(std::string name) {
    const auto slash = name.find('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    if (name == "HEVC" || name == "H.265" || name == "X265") return "H265";
    if (name == "H.264" || name == "AVC" || name == "X264") return "H264";
    return name;
}

std::string ResolveVideoCodecName(const std::vector<RtpCodecCapabilityInfo>& caps,
                                  const std::string& requested_name) {
    const std::string expected = NormalizeCodecName(requested_name);
    for (const auto& cap : caps) {
        if (NormalizeCodecName(cap.name) == expected && !cap.name.empty()) return cap.name;
        if (NormalizeCodecName(cap.mime_type) == expected) {
            const auto slash = cap.mime_type.find('/');
            return slash == std::string::npos ? cap.mime_type : cap.mime_type.substr(slash + 1);
        }
    }
    return requested_name;
}

bool HasVideoCodec(const std::vector<RtpCodecCapabilityInfo>& caps, const std::string& name) {
    const std::string expected = NormalizeCodecName(name);
    for (const auto& cap : caps) {
        if (NormalizeCodecName(cap.mime_type) == expected ||
            NormalizeCodecName(cap.name) == expected) return true;
    }
    return false;
}

bool ApplyVideoCodecPreference(const std::shared_ptr<RtpTransceiver>& transceiver,
                               const std::string& codec_name,
                               const char* label) {
    if (!transceiver || transceiver->Kind() != MediaKind::Video) return true;
    const Error err = transceiver->SetCodecPreferences({codec_name});
    if (!err.ok()) {
        std::cerr << "[CodecPreference] " << label << " codec=" << codec_name
                  << " failed: " << err.message << "\n";
        return false;
    }
    return true;
}

struct MatrixCase { const char* label; int width; int height; int fps; };

bool RunCodecBenchmarkMatrix(WebRtcClient& client, int duration_ms, int repeats,
                             const std::string& codec_filter,
                             const std::string& case_filter) {
    const auto send_caps = client.GetSenderCapabilities(MediaKind::Video);
    const auto recv_caps = client.GetReceiverCapabilities(MediaKind::Video);
    if (!send_caps.ok() || !recv_caps.ok()) {
        std::cerr << "[Matrix] Could not query sender/receiver video capabilities.\n";
        return false;
    }
    const auto hw = client.GetHardwareCodecSupport();
#if defined(_WIN32) && defined(_M_X64)
    const char* platform = "Windows x64";
#elif defined(_WIN32) && defined(_M_ARM64)
    const char* platform = "Windows ARM64";
#elif defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    const char* platform = "macOS ARM64";
#elif defined(__APPLE__) && defined(__x86_64__)
    const char* platform = "macOS x64";
#else
    const char* platform = "Unsupported/unknown platform architecture";
#endif
    const unsigned int logical_cpu_count = std::thread::hardware_concurrency();
    const std::string adapter_name = hw.ok() && !hw.value().adapter_name.empty()
        ? hw.value().adapter_name
        : "unknown";
    std::cout << "\n=== Codec Qualification Matrix ===\n"
              << "platform=" << platform
              << " logicalCpuCount=" << logical_cpu_count
              << " adapter=" << adapter_name
              << " durationMs=" << duration_ms
              << " repeatCount=" << repeats
              << " codecFilter=" << (codec_filter.empty() ? "all" : codec_filter)
              << " caseFilter=" << (case_filter.empty() ? "all" : case_filter) << "\n";

    const std::vector<std::string> codecs = {"H264", "H265", "VP8", "VP9", "AV1"};
    const std::vector<MatrixCase> cases = {
        {"720p30", 1280, 720, 30}, {"1080p30", 1920, 1080, 30},
        {"1080p60", 1920, 1080, 60}, {"1440p30", 2560, 1440, 30},
        {"1440p60", 2560, 1440, 60}, {"4K30", 3840, 2160, 30},
        {"4K60", 3840, 2160, 60},
    };
    size_t executed_cases = 0;
    bool all_cases_ok = true;
    const std::string normalized_codec_filter = NormalizeCodecName(codec_filter);
    for (const auto& codec : codecs) {
        if (!normalized_codec_filter.empty() && NormalizeCodecName(codec) != normalized_codec_filter) continue;
        const bool tx = HasVideoCodec(send_caps.value(), codec);
        const bool rx = HasVideoCodec(recv_caps.value(), codec);
        if (!tx || !rx) {
            std::cout << "[UNSUPPORTED] codec=" << codec << " sender=" << (tx ? "yes" : "no")
                      << " receiver=" << (rx ? "yes" : "no") << "\n";
            continue;
        }
        for (const auto& test : cases) {
            if (!case_filter.empty() && case_filter != test.label) continue;
            for (int repeat = 1; repeat <= repeats; ++repeat) {
                ++executed_cases;
                std::cout << "\n[RUN] codec=" << codec << " case=" << test.label
                          << " repeat=" << repeat << "/" << repeats
                          << " durationMs=" << duration_ms << "\n";
                const std::string codec_preference_name = ResolveVideoCodecName(send_caps.value(), codec);
                // Process CPU/RSS are sampled around the complete connected case.
                // This interval includes peer creation and SDP/ICE setup as well as
                // media flow; it is not a steady-state-only utilization measurement.
                const double cpu_start_sec = GetProcessCpuSeconds();
                const uint64_t rss_start_bytes = GetProcessRssBytes();
                const auto wall_start = Clock::now();
                const bool case_ok = RunConnectedSixPcRoccBenchmark(
                    client, test.width, test.height, test.fps,
                    640, 480, duration_ms, codec, codec_preference_name);
                all_cases_ok &= case_ok;
                const auto wall_end = Clock::now();
                const double cpu_end_sec = GetProcessCpuSeconds();
                const uint64_t rss_end_bytes = GetProcessRssBytes();
                const double wall_sec = std::chrono::duration<double>(wall_end - wall_start).count();
                const double cpu_cores = wall_sec > 0.0
                    ? (cpu_end_sec - cpu_start_sec) / wall_sec
                    : 0.0;
                const double rss_start_mb = static_cast<double>(rss_start_bytes) / (1024.0 * 1024.0);
                const double rss_end_mb = static_cast<double>(rss_end_bytes) / (1024.0 * 1024.0);
                std::cout << "[PROCESS] caseWallMs=" << std::fixed << std::setprecision(1)
                          << wall_sec * 1000.0
                          << " cpuCores=" << cpu_cores
                          << " rssStartMB=" << rss_start_mb
                          << " rssEndMB=" << rss_end_mb
                          << " rssDeltaMB=" << (rss_end_mb - rss_start_mb)
                          << " (includes peer/SDP/ICE setup)\n";
            }
        }
    }
    if (executed_cases == 0) {
        std::cerr << "[ERROR] No matching supported matrix cases. Check --codec, --case, and local codec capabilities.\n";
        return false;
    }
    return all_cases_ok;
}

}  // namespace

int main(int argc, char* argv[]) {
    bool run_matrix = false;
    int matrix_duration_ms = 1500;
    int matrix_repeats = 3;
    std::string matrix_codec_filter;
    std::string matrix_case_filter;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--matrix") run_matrix = true;
        else if (arg == "--duration-ms" && i + 1 < argc)
            matrix_duration_ms = std::max(100, std::atoi(argv[++i]));
        else if (arg == "--repeats" && i + 1 < argc)
            matrix_repeats = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--codec" && i + 1 < argc)
            matrix_codec_filter = argv[++i];
        else if (arg == "--case" && i + 1 < argc)
            matrix_case_filter = argv[++i];
        else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: rocc_media_benchmark [--matrix] [--duration-ms N] [--repeats N] [--codec NAME] [--case LABEL]\n"
                      << "  --matrix       Run supported codec x resolution x FPS connected matrix\n"
                      << "  --duration-ms  Duration per matrix combination (default 1500)\n"
                      << "  --repeats      Repetitions per combination (default 3)\n"
                      << "  --codec        Optional codec filter: H264, H265, VP8, VP9, AV1\n"
                      << "  --case         Optional case filter: 720p30, 1080p30, 1080p60, 1440p30, 1440p60, 4K30, 4K60\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        }
    }
    WebRtcClientConfig cfg;
    cfg.log.min_level = LogLevel::None;
    cfg.prefer_hardware_codecs = true;
    auto client = WebRtcClient::Create(cfg);
    auto init_err = client->Initialize();
    if (!init_err.ok()) {
        std::cerr << "Init failed: " << init_err.message << "\n";
        return 1;
    }

    if (run_matrix) {
        const bool ok = RunCodecBenchmarkMatrix(*client, matrix_duration_ms, matrix_repeats,
                                                matrix_codec_filter, matrix_case_filter);
        client->Shutdown();
        return ok ? 0 : 1;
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
#ifdef __APPLE__
    PrintRow("3x 1080p GPU CVPixelBuffer + CPU sink", RunThreeConsoleMacGpuFanout(*client, 1920, 1080, 5, 30));
    PrintRow("3x 2160p GPU CVPixelBuffer + CPU sink", RunThreeConsoleMacGpuFanout(*client, 3840, 2160, 3, 20));
    PrintRow("1080p CPU NV12 -> H264 PC", RunActivePcVideoSubmit(*client, false, 1920, 1080, 5, 60));
    PrintRow("1080p GPU CVPixel -> H264 PC", RunActivePcVideoSubmit(*client, true, 1920, 1080, 5, 60));
    PrintRow("2160p CPU NV12 -> H264 PC", RunActivePcVideoSubmit(*client, false, 3840, 2160, 5, 30));
    PrintRow("2160p GPU CVPixel -> H264 PC", RunActivePcVideoSubmit(*client, true, 3840, 2160, 5, 30));
#endif

    std::cout << "\n-- Audio ExternalPcm (unaligned 441 samples @ 48kHz) --\n";
    PrintRow("48kHz stereo unaligned (no PC)", RunAudioUnalignedPush(*client, 1000, false));
    PrintRow("48kHz stereo unaligned (active PC)", RunAudioUnalignedPush(*client, 1000, true));

    std::cout << "\n-- 6-PC Source Submit Only (no remote ICE transport) --\n";
    PrintRow("6-PC submit (console+call+audio)", RunSixPcRoccFanoutBenchmark(*client, 1920, 1080, 640, 480, 5, 40));

    std::cout << "\n-- 6-PC Connected ROCC Transport (3 Console 1080p@30 + 3 Call 480p+Audio + DC) --\n";
    RunConnectedSixPcRoccBenchmark(*client, 1920, 1080, 30, 640, 480, 1500, "H264", "H264");

    client->Shutdown();
    return 0;
}
