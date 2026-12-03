#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace rocc::webrtc;

namespace {

class RemoteVideoSink final : public VideoSink {
public:
    void OnFrame(const VideoFrame& frame) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++frames_;
            width_ = frame.width;
            height_ = frame.height;
        }
        cv_.notify_all();
    }

    bool WaitFrames(int min_frames, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&] { return frames_ >= min_frames; });
    }

    int Count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return frames_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int frames_{0};
    int width_{0};
    int height_{0};
};

class LoopbackPeerObserver final : public PeerConnectionObserver {
public:
    void SetRemote(std::weak_ptr<PeerConnection> remote) {
        std::lock_guard<std::mutex> lock(mu_);
        remote_ = std::move(remote);
    }

    void MarkRemoteReady() {
        std::shared_ptr<PeerConnection> peer;
        std::vector<IceCandidate> flush;
        {
            std::lock_guard<std::mutex> lock(mu_);
            remote_ready_ = true;
            peer = remote_.lock();
            flush.swap(pending_);
        }
        if (peer) {
            for (const auto& c : flush) (void)peer->AddIceCandidate(c);
        }
    }

    void OnIceCandidate(const IceCandidate& candidate) override {
        std::shared_ptr<PeerConnection> peer;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!remote_ready_) {
                pending_.push_back(candidate);
                return;
            }
            peer = remote_.lock();
        }
        if (peer) (void)peer->AddIceCandidate(candidate);
    }

    void OnConnectionStateChanged(PeerConnectionState state) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            connected_ = (state == PeerConnectionState::Connected);
        }
        cv_.notify_all();
    }

    void OnTrack(const RemoteTrackInfo& info) override {
        if (info.video_track && sink_) {
            info.video_track->AddSink(sink_);
        }
        std::lock_guard<std::mutex> lock(mu_);
        tracks_.push_back(info);
        cv_.notify_all();
    }

    void AttachRemoteSink(std::shared_ptr<RemoteVideoSink> sink) { sink_ = std::move(sink); }

    bool WaitConnected(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [&] { return connected_; });
    }

private:
    std::shared_ptr<RemoteVideoSink> sink_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::weak_ptr<PeerConnection> remote_;
    bool remote_ready_{false};
    bool connected_{false};
    std::vector<IceCandidate> pending_;
    std::vector<RemoteTrackInfo> tracks_;
};

}  // namespace

int main() {
    auto client = WebRtcClient::Create();
    if (auto err = client->Initialize(); !err.ok()) {
        std::cerr << "Initialize failed: " << err.message << "\n";
        return 1;
    }

    auto obs1 = std::make_shared<LoopbackPeerObserver>();
    auto obs2 = std::make_shared<LoopbackPeerObserver>();
    auto remote_sink = std::make_shared<RemoteVideoSink>();
    obs2->AttachRemoteSink(remote_sink);

    auto pc1 = client->CreatePeerConnection(PeerConnectionConfig{}, obs1).value();
    auto pc2 = client->CreatePeerConnection(PeerConnectionConfig{}, obs2).value();
    obs1->SetRemote(pc2);
    obs2->SetRemote(pc1);

    auto vsrc = client->CreateVideoSource().value();
    auto vtrack = client->CreateVideoTrack("demo-cam", vsrc).value();
    auto asrc = client->CreateAudioSource().value();
    auto atrack = client->CreateAudioTrack("demo-mic", asrc).value();

    (void)pc1->AddTrack(vtrack, {"demo-stream"});
    (void)pc1->AddTrack(atrack, {"demo-stream"});

    std::promise<Result<SessionDescription>> offer_p;
    auto offer_f = offer_p.get_future();
    pc1->CreateOffer([&](Result<SessionDescription> r) { offer_p.set_value(std::move(r)); });
    auto offer = offer_f.get().value();

    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future(), f2 = p2.get_future();
        pc1->SetLocalDescription(offer, [&](Error e) { p1.set_value(std::move(e)); });
        pc2->SetRemoteDescription(offer, [&](Error e) { p2.set_value(std::move(e)); });
        (void)f1.get();
        (void)f2.get();
        obs1->MarkRemoteReady();
    }

    std::promise<Result<SessionDescription>> ans_p;
    auto ans_f = ans_p.get_future();
    pc2->CreateAnswer([&](Result<SessionDescription> r) { ans_p.set_value(std::move(r)); });
    auto answer = ans_f.get().value();

    {
        std::promise<Error> p1, p2;
        auto f1 = p1.get_future(), f2 = p2.get_future();
        pc2->SetLocalDescription(answer, [&](Error e) { p2.set_value(std::move(e)); });
        pc1->SetRemoteDescription(answer, [&](Error e) { p1.set_value(std::move(e)); });
        (void)f2.get();
        (void)f1.get();
        obs2->MarkRemoteReady();
    }

    if (!obs1->WaitConnected(std::chrono::seconds(10)) ||
        !obs2->WaitConnected(std::chrono::seconds(10))) {
        std::cerr << "Loopback connection timed out\n";
        return 2;
    }

    auto frame = VideoFrame::CreatePacked(PixelFormat::BGRA, 160, 120, 0);
    for (int i = 1; i <= 90 && remote_sink->Count() < 3; ++i) {
        frame.timestamp_us = static_cast<int64_t>(i) * 33'000;
        uint8_t* px = frame.MutablePlaneY();
        for (int p = 0; p < frame.width * frame.height; ++p) {
            px[p * 4 + 0] = static_cast<uint8_t>((p + i * 7) % 255);
            px[p * 4 + 1] = static_cast<uint8_t>((p / 160 + i * 5) % 255);
            px[p * 4 + 2] = 180;
            px[p * 4 + 3] = 255;
        }
        (void)vsrc->PushFrame(frame);
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    (void)remote_sink->WaitFrames(1, std::chrono::seconds(3));

    std::cout << "Delivered video frames: " << vsrc->DeliveredFrames()
              << ", Remote decoded frames: " << remote_sink->Count() << "\n";

    pc1->Close();
    pc2->Close();
    client->Shutdown();
    return remote_sink->Count() >= 1 ? 0 : 3;
}
