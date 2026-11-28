#pragma once

#include "rocc_signaling_types.h"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace boost::asio {
class io_context;
}

namespace webrtc_demo {

class SignalingClient {
public:
    using OnConnectedCallback = std::function<void()>;
    using OnDisconnectedCallback = std::function<void(int close_code, const std::string& reason)>;
    using OnRoccAuthenticatedCallback = std::function<void(const rocc::AuthResponsePayload& auth)>;
    using OnRoccSdpCallback = std::function<void(const rocc::SdpMessagePayload& sdp)>;
    using OnRoccIceCallback = std::function<void(const rocc::IceMessagePayload& ice)>;
    using OnParticipantDisconnectedCallback = std::function<void(const std::string& participant_id)>;

    // Legacy non-ROCC demo callbacks (simple point-to-point signaling).
    using OnSdpCallback = std::function<void(const std::string& type, const std::string& sdp)>;
    using OnIceCandidateCallback = std::function<void(const std::string& mid, int mline_index, const std::string& candidate)>;

    SignalingClient();
    ~SignalingClient();

    void SetOnConnected(OnConnectedCallback cb) { on_connected_ = std::move(cb); }
    void SetOnDisconnected(OnDisconnectedCallback cb) { on_disconnected_ = std::move(cb); }
    void SetOnRoccAuthenticated(OnRoccAuthenticatedCallback cb) { on_rocc_authenticated_ = std::move(cb); }
    void SetOnRoccSdp(OnRoccSdpCallback cb) { on_rocc_sdp_ = std::move(cb); }
    void SetOnRoccIce(OnRoccIceCallback cb) { on_rocc_ice_ = std::move(cb); }
    void SetOnParticipantDisconnected(OnParticipantDisconnectedCallback cb) {
        on_participant_disconnected_ = std::move(cb);
    }

    // Legacy callbacks for non-ROCC test page mode.
    void SetOnSdp(OnSdpCallback cb) { on_sdp_ = std::move(cb); }
    void SetOnIceCandidate(OnIceCandidateCallback cb) { on_ice_candidate_ = std::move(cb); }

    // Configures ROCC protocol mode.
    void SetRoccAuth(const std::string& room_id,
                     const std::string& token,
                     const std::string& user_name = "WindowsNativeClient");

    void SetUseTls(bool use_tls) { use_tls_ = use_tls; }
    void SetInsecureTls(bool insecure) { insecure_tls_ = insecure; }
    void SetAutoReconnect(bool auto_reconnect) { auto_reconnect_ = auto_reconnect; }
    void SetOrigin(std::string origin) { origin_ = std::move(origin); }
    void AddCustomHeader(std::string name, std::string value) {
        custom_headers_.emplace_back(std::move(name), std::move(value));
    }

    bool Connect(const std::string& host,
                 const std::string& port,
                 const std::string& path = "/philips/rocc/mediaService/signaling");
    void Disconnect();

    bool IsConnected() const { return connected_.load(); }
    bool IsAuthenticated() const { return authenticated_.load(); }
    std::string GetMyUserId() const;
    std::string GetMySessionId() const;

    // Targeted ROCC messaging.
    void SendRoccSdp(rocc::SdpMessagePayload payload);
    void SendRoccIce(rocc::IceMessagePayload payload);

    // Legacy non-ROCC messaging.
    void SendSdp(const std::string& type, const std::string& sdp);
    void SendIceCandidate(const std::string& mid, int mline_index, const std::string& candidate);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    void RunConnectionLoop(const std::string& host, const std::string& port, const std::string& path);
    bool RunSingleSession(const std::string& host, const std::string& port, const std::string& path,
                          int& out_close_code, std::string& out_close_reason);
    void EnqueueRawText(std::string message);
    void SendRoccAuth();
    void DispatchIncomingMessage(const std::string& message);

    OnConnectedCallback on_connected_;
    OnDisconnectedCallback on_disconnected_;
    OnRoccAuthenticatedCallback on_rocc_authenticated_;
    OnRoccSdpCallback on_rocc_sdp_;
    OnRoccIceCallback on_rocc_ice_;
    OnParticipantDisconnectedCallback on_participant_disconnected_;

    OnSdpCallback on_sdp_;
    OnIceCandidateCallback on_ice_candidate_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> authenticated_{false};

    bool use_tls_{true};
    bool insecure_tls_{false};
    bool auto_reconnect_{true};
    std::string origin_;
    std::vector<std::pair<std::string, std::string>> custom_headers_;

    // ROCC Protocol state (protected by state_mutex_).
    mutable std::mutex state_mutex_;
    bool is_rocc_mode_{false};
    std::string room_id_;
    std::string token_;
    std::string user_name_{"WindowsNativeClient"};
    std::string my_user_id_;
    std::string my_session_id_;
    std::string legacy_target_id_;

    std::thread network_thread_;
};

} // namespace webrtc_demo
