#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <string>

int main() {
    using namespace rocc::webrtc;

    for (int i = 0; i < 3; ++i) {
        std::atomic<int> logs{0};
        WebRtcClientConfig cfg;
        cfg.log.min_level = LogLevel::Debug;
        cfg.log.sink = [&](LogLevel, const std::string&) { ++logs; };

        auto client = WebRtcClient::Create(cfg);
        if (!client) {
            std::cerr << "WebRtcClient::Create returned null\n";
            return 1;
        }
        Error init_err = client->Initialize();
        if (!init_err.ok()) {
            std::cerr << "Initialize failed: " << init_err.message << "\n";
            return 2;
        }

        auto pc_res = client->CreatePeerConnection(PeerConnectionConfig{});
        if (!pc_res.ok()) {
            std::cerr << "CreatePeerConnection failed: " << pc_res.error().message << "\n";
            return 3;
        }
        auto pc = pc_res.value();
        Error dc_err = pc->CreateDataChannel("smoke");
        if (!dc_err.ok()) {
            std::cerr << "CreateDataChannel failed: " << dc_err.message << "\n";
            return 4;
        }

        std::promise<Result<SessionDescription>> offer_p;
        auto offer_f = offer_p.get_future();
        pc->CreateOffer([&](Result<SessionDescription> res) { offer_p.set_value(std::move(res)); });
        if (offer_f.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            std::cerr << "CreateOffer timed out\n";
            return 5;
        }
        auto offer = offer_f.get();
        if (!offer.ok() || offer.value().sdp.empty()) {
            std::cerr << "CreateOffer failed: " << offer.error().message << "\n";
            return 6;
        }

        pc->Close();
        client->Shutdown();
        if (logs.load() <= 0) {
            std::cerr << "Expected log callback invocations\n";
            return 7;
        }
    }

    return 0;
}
