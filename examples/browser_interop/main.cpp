#include "rocc/webrtc/webrtc.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace rocc::webrtc;

std::string EscapeJson(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

std::string UnescapeJson(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\\' && i + 1 < input.size()) {
            const char next = input[++i];
            switch (next) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                default: out += next; break;
            }
        } else {
            out += input[i];
        }
    }
    return out;
}

std::string ExtractJsonStringField(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    auto kpos = json.find(needle);
    if (kpos == std::string::npos) return {};
    auto colon = json.find(':', kpos + needle.size());
    if (colon == std::string::npos) return {};
    auto q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return {};
    size_t i = q1 + 1;
    while (i < json.size()) {
        if (json[i] == '\\') {
            i += 2;
            continue;
        }
        if (json[i] == '"') {
            return UnescapeJson(json.substr(q1 + 1, i - (q1 + 1)));
        }
        ++i;
    }
    return {};
}

class InteropObserver : public PeerConnectionObserver {
public:
    void OnConnectionStateChanged(PeerConnectionState state) override {
        std::cout << "[SDK] Connection state -> " << ToString(state) << std::endl;
        {
            std::lock_guard<std::mutex> lock(mu_);
            connected_ = (state == PeerConnectionState::Connected);
        }
        cv_.notify_all();
    }

    void OnIceGatheringStateChanged(IceGatheringState state) override {
        if (state == IceGatheringState::Complete) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                gathering_complete_ = true;
            }
            cv_.notify_all();
        }
    }

    void OnIceCandidate(const IceCandidate& candidate) override {
        std::lock_guard<std::mutex> lock(mu_);
        candidates_.push_back(candidate);
    }

    void OnDataChannelStateChanged(const std::string& label, bool is_open) override {
        std::cout << "[DataChannel:" << label << "] state -> " << (is_open ? "open" : "closed")
                  << std::endl;
    }

    void OnDataChannelMessage(const std::string& label, const std::string& message) override {
        std::cout << "[DataChannel:" << label << "] Browser says: " << message << std::endl;
    }

    void OnError(const Error& error) override {
        std::cerr << "[SDK Error] " << ToString(error.code) << ": " << error.message << std::endl;
    }

    void WaitGathering(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, timeout, [&]() { return gathering_complete_; });
    }

    std::vector<IceCandidate> SnapshotCandidates() {
        std::lock_guard<std::mutex> lock(mu_);
        return candidates_;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool gathering_complete_{false};
    bool connected_{false};
    std::vector<IceCandidate> candidates_;
};

}  // namespace

int main() {
    std::cout << "=== rocc-webrtc-sdk Browser Interop Example ===" << std::endl;
    std::cout << "SDK Version: " << GetVersionString()
              << " (libwebrtc " << GetLibWebRtcVersionString() << ")" << std::endl;

    WebRtcClientConfig client_cfg;
    client_cfg.log.min_level = LogLevel::Info;
    auto client = WebRtcClient::Create(client_cfg);
    if (Error err = client->Initialize(); !err.ok()) {
        std::cerr << "Initialize failed: " << err.message << std::endl;
        return 1;
    }

    PeerConnectionConfig pc_cfg;
    pc_cfg.ice_servers.push_back(IceServer{{"stun:stun.l.google.com:19302"}, "", ""});
    auto observer = std::make_shared<InteropObserver>();
    auto pc_res = client->CreatePeerConnection(pc_cfg, observer);
    if (!pc_res.ok()) {
        std::cerr << "CreatePeerConnection failed: " << pc_res.error().message << std::endl;
        return 1;
    }
    auto pc = pc_res.value();

    if (Error dc_err = pc->CreateDataChannel("browser_interop"); !dc_err.ok()) {
        std::cerr << "CreateDataChannel failed: " << dc_err.message << std::endl;
        return 1;
    }

    std::promise<Result<SessionDescription>> offer_promise;
    auto offer_future = offer_promise.get_future();
    pc->CreateOffer([&](Result<SessionDescription> res) { offer_promise.set_value(std::move(res)); });
    auto offer_res = offer_future.get();
    if (!offer_res.ok()) {
        std::cerr << "CreateOffer failed: " << offer_res.error().message << std::endl;
        return 1;
    }

    std::promise<Error> local_promise;
    auto local_future = local_promise.get_future();
    pc->SetLocalDescription(offer_res.value(), [&](Error e) { local_promise.set_value(std::move(e)); });
    if (Error err = local_future.get(); !err.ok()) {
        std::cerr << "SetLocalDescription failed: " << err.message << std::endl;
        return 1;
    }

    observer->WaitGathering(std::chrono::seconds(3));
    const auto cands = observer->SnapshotCandidates();

    std::ostringstream bundle;
    bundle << "{\"type\":\"offer\",\"sdp\":\"" << EscapeJson(offer_res.value().sdp)
           << "\",\"candidates\":[";
    for (size_t i = 0; i < cands.size(); ++i) {
        if (i > 0) bundle << ",";
        bundle << "{\"sdpMid\":\"" << EscapeJson(cands[i].sdp_mid)
               << "\",\"sdpMLineIndex\":" << cands[i].sdp_mline_index
               << ",\"candidate\":\"" << EscapeJson(cands[i].candidate) << "\"}";
    }
    bundle << "]}";

    std::cout << "\n1. Open examples/browser_interop/browser.html in Chrome."
              << "\n2. Paste this Offer JSON into Chrome and copy Chrome's Answer JSON:\n\n"
              << bundle.str() << "\n\n3. Paste Chrome Answer JSON here and press Enter:\n";

    std::string answer_line;
    if (!std::getline(std::cin, answer_line) || answer_line.empty()) {
        client->Shutdown();
        return 0;
    }

    SessionDescription remote_answer{SdpType::Answer, ExtractJsonStringField(answer_line, "sdp")};
    std::promise<Error> remote_promise;
    auto remote_future = remote_promise.get_future();
    pc->SetRemoteDescription(remote_answer, [&](Error e) { remote_promise.set_value(std::move(e)); });
    if (Error err = remote_future.get(); !err.ok()) {
        std::cerr << "SetRemoteDescription failed: " << err.message << std::endl;
        client->Shutdown();
        return 1;
    }

    std::cout << "Connected loop active. Type a message (or 'quit' to exit):" << std::endl;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line == "quit") break;
        Error send_err = pc->SendData("browser_interop", line);
        if (!send_err.ok()) {
            std::cerr << "Send failed: " << send_err.message << std::endl;
        }
    }

    pc->Close();
    client->Shutdown();
    return 0;
}
