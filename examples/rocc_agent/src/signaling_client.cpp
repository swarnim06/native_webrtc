#include "signaling_client.h"
#include "rocc_protocol.h"
#ifdef __APPLE__
#include "signaling_macos.h"
#elif defined(_WIN32)
#include "signaling_winhttp.h"
#endif

#include <boost/asio/connect.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#if !defined(__APPLE__) && !defined(_WIN32)
#include <boost/asio/ssl.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>
#endif

#include <algorithm>
#include <chrono>
#include <iostream>

namespace beast = boost::beast;
namespace websocket = beast::websocket;
namespace net = boost::asio;
#if !defined(__APPLE__) && !defined(_WIN32)
namespace ssl = boost::asio::ssl;
#endif
using tcp = boost::asio::ip::tcp;
using json = nlohmann::json;

namespace webrtc_demo {
namespace {

bool IsFatalRoccCloseCode(int code) {
    switch (code) {
        case static_cast<int>(rocc::RoccCloseCode::InvalidToken):
        case static_cast<int>(rocc::RoccCloseCode::MaxParticipants):
        case static_cast<int>(rocc::RoccCloseCode::DuplicateParticipant):
        case static_cast<int>(rocc::RoccCloseCode::ParticipantLeft):
        case static_cast<int>(rocc::RoccCloseCode::SessionLengthExceeded):
            return true;
        default:
            return false;
    }
}

#if !defined(__APPLE__) && !defined(_WIN32)
void LoadSystemRootCertificates(ssl::context& ctx) {
    boost::system::error_code ec;
    ctx.set_default_verify_paths(ec);
    if (ec) {
        std::cerr << "[Signaling] Warning: set_default_verify_paths failed: " << ec.message() << std::endl;
    }
}
#endif

} // namespace

struct SignalingClient::Impl {
    std::mutex ioc_mutex;
    net::io_context* active_ioc{nullptr};
    std::function<void(std::string)> send_fn;
    std::function<void()> close_fn;
    std::function<void()> ack_heartbeat_fn;
};

SignalingClient::SignalingClient() : impl_(std::make_unique<Impl>()) {}

SignalingClient::~SignalingClient() {
    Disconnect();
}

void SignalingClient::SetRoccAuth(const std::string& room_id,
                                  const std::string& token,
                                  const std::string& user_name) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    is_rocc_mode_ = true;
    room_id_ = room_id;
    token_ = token;
    if (!user_name.empty()) {
        user_name_ = user_name;
    }
}

std::string SignalingClient::GetMyUserId() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return my_user_id_;
}

std::string SignalingClient::GetMySessionId() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return my_session_id_;
}

bool SignalingClient::Connect(const std::string& host,
                              const std::string& port,
                              const std::string& path) {
    Disconnect();
    stop_requested_ = false;
    connected_ = false;
    authenticated_ = false;

    network_thread_ = std::thread([this, host, port, path]() {
        RunConnectionLoop(host, port, path);
    });
    return true;
}

void SignalingClient::Disconnect() {
    stop_requested_ = true;
    {
        std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
        if (impl_->close_fn) {
            impl_->close_fn();
        }
    }
    if (network_thread_.joinable()) {
        network_thread_.join();
    }
    connected_ = false;
    authenticated_ = false;
}

void SignalingClient::RunConnectionLoop(const std::string& host,
                                        const std::string& port,
                                        const std::string& path) {
    int attempt = 0;
    while (!stop_requested_) {
        int close_code = 0;
        std::string close_reason;
        bool clean_eof = RunSingleSession(host, port, path, close_code, close_reason);

        connected_ = false;
        authenticated_ = false;

        if (on_disconnected_) {
            on_disconnected_(close_code, close_reason);
        }

        if (stop_requested_ || !auto_reconnect_) {
            break;
        }
        if (close_code > 0 && IsFatalRoccCloseCode(close_code)) {
            std::cerr << "[Signaling] Fatal ROCC close code "
                      << rocc::DescribeCloseCode(close_code)
                      << " (" << close_reason << "); stopping reconnect loop." << std::endl;
            break;
        }

        (void)clean_eof;
        ++attempt;
        const int backoff_sec = std::min(15, 1 << std::min(attempt - 1, 4));
        std::cout << "[Signaling] Reconnecting in " << backoff_sec
                  << "s (attempt " << attempt << ")..." << std::endl;

        for (int i = 0; i < backoff_sec * 10 && !stop_requested_; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

bool SignalingClient::RunSingleSession(const std::string& host,
                                       const std::string& port,
                                       const std::string& path,
                                       int& out_close_code,
                                       std::string& out_close_reason) {
    out_close_code = 0;
    out_close_reason.clear();

#if defined(__APPLE__) || defined(_WIN32)
#ifdef __APPLE__
    if (use_tls_) {
        using NativeWsClient = MacWssClient;
        constexpr const char* kNativeLabel = "macOS WSS";
#else
    {
        using NativeWsClient = WinHttpWsClient;
        constexpr const char* kNativeLabel = "WinHTTP WS";
#endif
        struct NativeWsSessionState {
            explicit NativeWsSessionState(net::io_context& ioc)
                : work(net::make_work_guard(ioc)),
                  strand(net::make_strand(ioc)),
                  hb_interval_timer(strand),
                  hb_ack_timer(strand) {}

            net::executor_work_guard<net::io_context::executor_type> work;
            net::strand<net::io_context::executor_type> strand;
            net::steady_timer hb_interval_timer;
            net::steady_timer hb_ack_timer;
            bool awaiting_hb_ack{false};
            bool closing{false};
            int close_code{0};
            std::string close_reason;
            std::unique_ptr<NativeWsClient> native_ws;
        };

        net::io_context ioc;
        auto st = std::make_shared<NativeWsSessionState>(ioc);

        const bool default_port = port.empty() || (use_tls_ && port == "443") || (!use_tls_ && port == "80");
        const std::string full_url = std::string(use_tls_ ? "wss://" : "ws://") + host +
                                     (default_port ? "" : ":" + port) + path;
        if (use_tls_ && insecure_tls_) {
            std::cerr << "[Signaling] WARNING: TLS certificate verification DISABLED (--insecure-tls)" << std::endl;
        }

        auto initiate_close = [st]() {
            if (st->closing) return;
            st->closing = true;
            st->hb_interval_timer.cancel();
            st->hb_ack_timer.cancel();
            if (st->native_ws) {
                st->native_ws->Close(1000, "Client closing");
            }
            st->work.reset();
        };

        auto schedule_heartbeat = std::make_shared<std::function<void()>>();
        *schedule_heartbeat = [this, st, initiate_close, schedule_heartbeat]() {
            if (st->closing || stop_requested_) return;
            st->hb_interval_timer.expires_after(std::chrono::milliseconds(rocc::kHeartbeatIntervalMs));
            st->hb_interval_timer.async_wait(net::bind_executor(
                st->strand,
                [this, st, initiate_close, schedule_heartbeat](beast::error_code ec) {
                    if (ec || st->closing || stop_requested_) return;
                    if (is_rocc_mode_ && authenticated_ && st->native_ws) {
                        st->native_ws->SendText(rocc::BuildHeartbeatMessage());
                        st->awaiting_hb_ack = true;
                        st->hb_ack_timer.expires_after(std::chrono::milliseconds(rocc::kHeartbeatAckTimeoutMs));
                        st->hb_ack_timer.async_wait(net::bind_executor(
                            st->strand,
                            [this, st, initiate_close](beast::error_code ack_ec) {
                                if (ack_ec || st->closing || stop_requested_) return;
                                if (st->awaiting_hb_ack) {
                                    std::cerr << "[Signaling] Heartbeat ack timeout ("
                                              << rocc::kHeartbeatAckTimeoutMs
                                              << "ms) - closing socket for reconnect" << std::endl;
                                    initiate_close();
                                }
                            }));
                    }
                    (*schedule_heartbeat)();
                }));
        };

        auto on_open_cb = [this, st, full_url, schedule_heartbeat]() {
            net::post(st->strand, [this, st, full_url, schedule_heartbeat]() {
                if (st->closing || stop_requested_) return;
                std::cout << "[Signaling] Connected to " << full_url << std::endl;
                connected_ = true;
                if (is_rocc_mode_) {
                    SendRoccAuth();
                    (*schedule_heartbeat)();
                }
                if (on_connected_) {
                    on_connected_();
                }
            });
        };
        auto on_msg_cb = [this, st](const std::string& msg) {
            net::post(st->strand, [this, st, msg]() {
                if (!st->closing && !stop_requested_) {
                    DispatchIncomingMessage(msg);
                }
            });
        };
        auto on_close_cb = [this, st, kNativeLabel](
                               int code, const std::string& reason, const std::string& err) {
            net::post(st->strand, [this, st, kNativeLabel, code, reason, err]() {
                if (!err.empty() && !st->closing && !stop_requested_) {
                    std::cerr << "[Signaling] " << kNativeLabel << " error: " << err << std::endl;
                } else if (code > 0) {
                    st->close_code = code;
                    st->close_reason = reason;
                    std::cout << "[Signaling] Server closed WebSocket: "
                              << rocc::DescribeCloseCode(st->close_code)
                              << " reason='" << st->close_reason << "'" << std::endl;
                }
                st->closing = true;
                st->hb_interval_timer.cancel();
                st->hb_ack_timer.cancel();
                st->work.reset();
            });
        };

#ifdef __APPLE__
        st->native_ws = std::make_unique<MacWssClient>(
            full_url, origin_, custom_headers_, insecure_tls_,
            std::move(on_open_cb), std::move(on_msg_cb), std::move(on_close_cb));
#else
        int port_num = use_tls_ ? 443 : 80;
        if (!port.empty()) {
            try {
                port_num = std::stoi(port);
            } catch (...) {}
        }
        st->native_ws = std::make_unique<WinHttpWsClient>(
            host, port_num, path, use_tls_, origin_, custom_headers_, insecure_tls_,
            std::move(on_open_cb), std::move(on_msg_cb), std::move(on_close_cb));
#endif

        {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = &ioc;
            impl_->send_fn = [st](std::string msg) {
                net::post(st->strand, [msg = std::move(msg), st]() mutable {
                    if (st->closing || !st->native_ws) return;
                    if (rocc::ExceedsMaxWsFrame(msg)) {
                        std::cerr << "[Signaling] ERROR: Dropping outgoing frame (" << msg.size()
                                  << " bytes) exceeding ROCC limit (" << rocc::kMaxWsTextFrameBytes
                                  << " bytes)!" << std::endl;
                        return;
                    }
                    st->native_ws->SendText(msg);
                });
            };
            impl_->close_fn = [st, initiate_close]() {
                net::post(st->strand, [initiate_close]() { initiate_close(); });
            };
            impl_->ack_heartbeat_fn = [st]() {
                net::post(st->strand, [st]() {
                    st->awaiting_hb_ack = false;
                    st->hb_ack_timer.cancel();
                });
            };
        }

        st->native_ws->Start();
        ioc.run();
        if (st->native_ws) {
            st->native_ws->Close(1000, "Session ended");
        }
        out_close_code = st->close_code;
        out_close_reason = st->close_reason;

        {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = nullptr;
            impl_->send_fn = nullptr;
            impl_->close_fn = nullptr;
            impl_->ack_heartbeat_fn = nullptr;
        }
        return out_close_code == websocket::close_code::normal;
    }
#endif

#ifndef _WIN32
    try {
        net::io_context ioc;
#ifndef __APPLE__
        ssl::context ctx(ssl::context::tlsv12_client);

        if (use_tls_) {
            if (insecure_tls_) {
                std::cerr << "[Signaling] WARNING: TLS certificate verification DISABLED (--insecure-tls)" << std::endl;
                ctx.set_verify_mode(ssl::verify_none);
            } else {
                LoadSystemRootCertificates(ctx);
                ctx.set_verify_mode(ssl::verify_peer);
                ctx.set_verify_callback(ssl::host_name_verification(host));
            }
        }
#endif

        auto strand = net::make_strand(ioc);
        tcp::resolver resolver(strand);

        std::unique_ptr<websocket::stream<beast::tcp_stream>> plain_ws;
#ifndef __APPLE__
        std::unique_ptr<websocket::stream<beast::ssl_stream<beast::tcp_stream>>> tls_ws;

        if (use_tls_) {
            tls_ws = std::make_unique<websocket::stream<beast::ssl_stream<beast::tcp_stream>>>(strand, ctx);
        } else
#endif
        {
            plain_ws = std::make_unique<websocket::stream<beast::tcp_stream>>(strand);
        }

        auto format_host_header = [&host](unsigned short ep_port, bool tls) -> std::string {
            if ((tls && ep_port == 443) || (!tls && ep_port == 80)) {
                return host;
            }
            return host + ":" + std::to_string(ep_port);
        };

        auto apply_headers = [origin = origin_, headers = custom_headers_](websocket::request_type& req) {
            if (!origin.empty()) {
                req.set(beast::http::field::origin, origin);
            }
            for (const auto& [name, val] : headers) {
                req.set(name, val);
            }
        };

        // Register early cancellation hook before synchronous resolve/connect/handshake.
        {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = &ioc;
            impl_->close_fn = [&resolver, &plain_ws
#ifndef __APPLE__
                               , &tls_ws, this
#endif
            ]() {
                resolver.cancel();
                beast::error_code ec;
#ifndef __APPLE__
                if (use_tls_ && tls_ws) {
                    beast::get_lowest_layer(*tls_ws).socket().close(ec);
                } else
#endif
                if (plain_ws) {
                    beast::get_lowest_layer(*plain_ws).socket().close(ec);
                }
            };
        }

        // Synchronous connect setup on this dedicated IO thread, then async event loop.
        auto const results = resolver.resolve(host, port);
        if (stop_requested_) {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = nullptr;
            impl_->close_fn = nullptr;
            return false;
        }
#ifndef __APPLE__
        if (use_tls_) {
            beast::get_lowest_layer(*tls_ws).expires_after(std::chrono::seconds(15));
            auto ep = beast::get_lowest_layer(*tls_ws).connect(results);
            if (!SSL_set_tlsext_host_name(tls_ws->next_layer().native_handle(), host.c_str())) {
                throw beast::system_error(
                    beast::error_code(static_cast<int>(::ERR_get_error()), net::error::get_ssl_category()),
                    "SSL_set_tlsext_host_name failed");
            }
            tls_ws->next_layer().handshake(ssl::stream_base::client);
            beast::get_lowest_layer(*tls_ws).expires_never();
            tls_ws->set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
            if (!origin_.empty() || !custom_headers_.empty()) {
                tls_ws->set_option(websocket::stream_base::decorator(apply_headers));
            }
            tls_ws->handshake(format_host_header(ep.port(), true), path);
        } else
#endif
        {
            beast::get_lowest_layer(*plain_ws).expires_after(std::chrono::seconds(15));
            auto ep = beast::get_lowest_layer(*plain_ws).connect(results);
            beast::get_lowest_layer(*plain_ws).expires_never();
            plain_ws->set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
            if (!origin_.empty() || !custom_headers_.empty()) {
                plain_ws->set_option(websocket::stream_base::decorator(apply_headers));
            }
            plain_ws->handshake(format_host_header(ep.port(), false), path);
        }

        std::cout << "[Signaling] Connected to " << (use_tls_ ? "wss://" : "ws://")
                  << host << ":" << port << path << std::endl;
        connected_ = true;

        // Session state confined to strand.
        std::deque<std::string> write_queue;
        bool write_in_flight = false;
        bool closing = false;
        beast::flat_buffer read_buffer;
        net::steady_timer hb_interval_timer(strand);
        net::steady_timer hb_ack_timer(strand);
        bool awaiting_hb_ack = false;

        std::function<void()> do_write;
        std::function<void()> do_read;
        std::function<void()> schedule_heartbeat;
        std::function<void()> initiate_close;

        initiate_close = [&]() {
            if (closing) return;
            closing = true;
            hb_interval_timer.cancel();
            hb_ack_timer.cancel();
            auto on_closed = [](beast::error_code) {};
#ifndef __APPLE__
            if (use_tls_ && tls_ws) {
                tls_ws->async_close(websocket::close_code::normal, on_closed);
            } else
#endif
            if (plain_ws) {
                plain_ws->async_close(websocket::close_code::normal, on_closed);
            }
        };

        do_write = [&]() {
            if (closing || write_in_flight || write_queue.empty()) {
                return;
            }
            write_in_flight = true;
            const std::string& front = write_queue.front();
            auto on_write = [&](beast::error_code ec, std::size_t) {
                write_in_flight = false;
                if (!write_queue.empty()) {
                    write_queue.pop_front();
                }
                if (ec) {
                    if (!closing && !stop_requested_) {
                        std::cerr << "[Signaling] Write error: " << ec.message() << std::endl;
                    }
                    initiate_close();
                    return;
                }
                do_write();
            };

#ifndef __APPLE__
            if (use_tls_) {
                tls_ws->text(true);
                tls_ws->async_write(net::buffer(front), net::bind_executor(strand, on_write));
            } else
#endif
            {
                plain_ws->text(true);
                plain_ws->async_write(net::buffer(front), net::bind_executor(strand, on_write));
            }
        };

        schedule_heartbeat = [&]() {
            if (closing || stop_requested_) return;
            hb_interval_timer.expires_after(std::chrono::milliseconds(rocc::kHeartbeatIntervalMs));
            hb_interval_timer.async_wait(net::bind_executor(strand, [&](beast::error_code ec) {
                if (ec || closing || stop_requested_) return;
                if (is_rocc_mode_ && authenticated_) {
                    write_queue.push_back(rocc::BuildHeartbeatMessage());
                    do_write();
                    awaiting_hb_ack = true;
                    hb_ack_timer.expires_after(std::chrono::milliseconds(rocc::kHeartbeatAckTimeoutMs));
                    hb_ack_timer.async_wait(net::bind_executor(strand, [&](beast::error_code ack_ec) {
                        if (ack_ec || closing || stop_requested_) return;
                        if (awaiting_hb_ack) {
                            std::cerr << "[Signaling] Heartbeat ack timeout ("
                                      << rocc::kHeartbeatAckTimeoutMs
                                      << "ms) - closing socket for reconnect" << std::endl;
                            initiate_close();
                        }
                    }));
                }
                schedule_heartbeat();
            }));
        };

        do_read = [&]() {
            auto on_read = [&](beast::error_code ec, std::size_t) {
                if (ec) {
                    if (ec == websocket::error::closed) {
#ifndef __APPLE__
                        if (use_tls_ && tls_ws) {
                            out_close_code = tls_ws->reason().code;
                            out_close_reason = std::string(tls_ws->reason().reason);
                        } else
#endif
                        if (plain_ws) {
                            out_close_code = plain_ws->reason().code;
                            out_close_reason = std::string(plain_ws->reason().reason);
                        }
                        std::cout << "[Signaling] Server closed WebSocket: "
                                  << rocc::DescribeCloseCode(out_close_code)
                                  << " reason='" << out_close_reason << "'" << std::endl;
                    } else if (!closing && !stop_requested_) {
                        std::cerr << "[Signaling] Read error: " << ec.message() << std::endl;
                    }
                    hb_interval_timer.cancel();
                    hb_ack_timer.cancel();
                    closing = true;
                    return;
                }

                std::string msg = beast::buffers_to_string(read_buffer.data());
                read_buffer.consume(read_buffer.size());
                DispatchIncomingMessage(msg);
                do_read();
            };

#ifndef __APPLE__
            if (use_tls_) {
                tls_ws->async_read(read_buffer, net::bind_executor(strand, on_read));
            } else
#endif
            {
                plain_ws->async_read(read_buffer, net::bind_executor(strand, on_read));
            }
        };

        {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = &ioc;
            impl_->send_fn = [&ioc, strand, &write_queue, &do_write, &closing](std::string msg) {
                net::post(strand, [msg = std::move(msg), &write_queue, &do_write, &closing]() mutable {
                    if (closing) return;
                    if (rocc::ExceedsMaxWsFrame(msg)) {
                        std::cerr << "[Signaling] ERROR: Outgoing frame (" << msg.size()
                                  << " bytes) exceeds ROCC limit (" << rocc::kMaxWsTextFrameBytes
                                  << " bytes); dropping frame!" << std::endl;
                        return;
                    }
                    write_queue.push_back(std::move(msg));
                    do_write();
                });
            };
            impl_->close_fn = [strand, &initiate_close]() {
                net::post(strand, [&initiate_close]() {
                    initiate_close();
                });
            };
            impl_->ack_heartbeat_fn = [strand, &awaiting_hb_ack, &hb_ack_timer]() {
                net::post(strand, [&awaiting_hb_ack, &hb_ack_timer]() {
                    awaiting_hb_ack = false;
                    hb_ack_timer.cancel();
                });
            };
        }

        if (is_rocc_mode_) {
            SendRoccAuth();
            schedule_heartbeat();
        }
        if (on_connected_) {
            on_connected_();
        }

        do_read();
        ioc.run();

        {
            std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
            impl_->active_ioc = nullptr;
            impl_->send_fn = nullptr;
            impl_->close_fn = nullptr;
            impl_->ack_heartbeat_fn = nullptr;
        }
        return out_close_code == websocket::close_code::normal;
    } catch (const std::exception& e) {
        std::cerr << "[Signaling] Session exception: " << e.what() << std::endl;
        std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
        impl_->active_ioc = nullptr;
        impl_->send_fn = nullptr;
        impl_->close_fn = nullptr;
        impl_->ack_heartbeat_fn = nullptr;
        return false;
    }
#endif  // !_WIN32
}

void SignalingClient::EnqueueRawText(std::string message) {
    std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
    if (impl_->send_fn) {
        impl_->send_fn(std::move(message));
    }
}

void SignalingClient::SendRoccAuth() {
    std::string room_id;
    std::string token;
    std::string session_id;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        room_id = room_id_;
        token = token_;
        session_id = my_session_id_;
    }

    std::cout << "[Signaling] Sending AUTH (roomId=" << room_id
              << ", token=" << rocc::RedactToken(token)
              << (session_id.empty() ? ", fresh session" : ", resume sessionId=" + session_id)
              << ")" << std::endl;
    EnqueueRawText(rocc::BuildAuthMessage(room_id, token, session_id));
}

void SignalingClient::SendRoccSdp(rocc::SdpMessagePayload payload) {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (payload.sender.id.empty()) {
            payload.sender.id = my_user_id_;
        }
        if (payload.sender.unique_name.empty()) {
            payload.sender.unique_name = user_name_;
        }
    }
    std::string serialized = rocc::BuildSdpMessage(payload);
    std::cout << "[Signaling] -> SDP type=" << payload.type
              << " to=" << payload.receiver_id
              << " tracks=" << payload.tracks.size()
              << " bytes=" << serialized.size() << std::endl;
    EnqueueRawText(std::move(serialized));
}

void SignalingClient::SendRoccIce(rocc::IceMessagePayload payload) {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (payload.sender.id.empty()) {
            payload.sender.id = my_user_id_;
        }
        if (payload.sender.unique_name.empty()) {
            payload.sender.unique_name = user_name_;
        }
    }
    EnqueueRawText(rocc::BuildIceMessage(payload));
}

void SignalingClient::SendSdp(const std::string& type, const std::string& sdp) {
    if (is_rocc_mode_) {
        rocc::SdpMessagePayload payload;
        payload.type = type;
        payload.sdp = sdp;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            payload.receiver_id = legacy_target_id_;
        }
        SendRoccSdp(std::move(payload));
        return;
    }

    json j = {{"type", type}, {"sdp", sdp}};
    EnqueueRawText(j.dump());
}

void SignalingClient::SendIceCandidate(const std::string& mid, int mline_index, const std::string& candidate) {
    if (is_rocc_mode_) {
        rocc::IceMessagePayload payload;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            payload.receiver_id = legacy_target_id_;
        }
        payload.ice_candidate.sdp_mid = mid;
        payload.ice_candidate.sdp_mline_index = mline_index;
        payload.ice_candidate.candidate = candidate;
        SendRoccIce(std::move(payload));
        return;
    }

    json j = {
        {"type", "candidate"},
        {"candidate", {{"candidate", candidate}, {"sdpMid", mid}, {"sdpMLineIndex", mline_index}}}
    };
    EnqueueRawText(j.dump());
}

void SignalingClient::DispatchIncomingMessage(const std::string& message) {
    json j = json::parse(message, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        std::cerr << "[Signaling] Ignoring malformed JSON (" << message.size() << "B)" << std::endl;
        return;
    }

    if (!is_rocc_mode_) {
        const std::string type =
            (j.contains("type") && j.at("type").is_string()) ? j.at("type").get<std::string>() : "";
        if ((type == "offer" || type == "answer") && j.contains("sdp") && j.at("sdp").is_string() &&
            on_sdp_) {
            on_sdp_(type, j.at("sdp").get<std::string>());
        } else if (type == "candidate" && j.contains("candidate") && j.at("candidate").is_object() &&
                   on_ice_candidate_) {
            const auto& c = j.at("candidate");
            const std::string mid =
                (c.contains("sdpMid") && c.at("sdpMid").is_string())
                    ? c.at("sdpMid").get<std::string>()
                    : "";
            const int mline =
                (c.contains("sdpMLineIndex") && c.at("sdpMLineIndex").is_number_integer())
                    ? c.at("sdpMLineIndex").get<int>()
                    : 0;
            const std::string cand =
                (c.contains("candidate") && c.at("candidate").is_string())
                    ? c.at("candidate").get<std::string>()
                    : "";
            on_ice_candidate_(mid, mline, cand);
        }
        return;
    }

    const rocc::RoccMessageType msg_type = rocc::ParseMessageType(j);
    if (msg_type == rocc::RoccMessageType::Heartbeat) {
        std::lock_guard<std::mutex> lock(impl_->ioc_mutex);
        if (impl_->ack_heartbeat_fn) {
            impl_->ack_heartbeat_fn();
        }
        return;
    }

    std::cout << "[Signaling] <- " << rocc::SummarizeSignalForLog(j) << std::endl;

    switch (msg_type) {
        case rocc::RoccMessageType::Auth: {
            auto auth = rocc::ParseAuthResponse(j);
            if (!auth) {
                std::cerr << "[Signaling] Invalid AUTH response payload" << std::endl;
                return;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                if (!auth->session_id.empty()) {
                    my_session_id_ = auth->session_id;
                }
                if (!auth->user_id.empty()) {
                    my_user_id_ = auth->user_id;
                }
                if (!auth->participants.empty()) {
                    legacy_target_id_ = auth->participants.front().id;
                }
            }
            authenticated_ = true;
            if (on_rocc_authenticated_) {
                on_rocc_authenticated_(*auth);
            }
            break;
        }
        case rocc::RoccMessageType::Sdp: {
            auto sdp = rocc::ParseSdpMessage(j);
            if (!sdp) {
                std::cerr << "[Signaling] Invalid SDP message payload" << std::endl;
                return;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                legacy_target_id_ = sdp->sender.id;
            }
            if (on_rocc_sdp_) {
                on_rocc_sdp_(*sdp);
            } else if (on_sdp_) {
                on_sdp_(sdp->type, sdp->sdp);
            }
            break;
        }
        case rocc::RoccMessageType::Ice: {
            auto ice = rocc::ParseIceMessage(j);
            if (!ice) {
                std::cerr << "[Signaling] Invalid ICE message payload" << std::endl;
                return;
            }
            if (on_rocc_ice_) {
                on_rocc_ice_(*ice);
            } else if (on_ice_candidate_) {
                on_ice_candidate_(ice->ice_candidate.sdp_mid,
                                  ice->ice_candidate.sdp_mline_index,
                                  ice->ice_candidate.candidate);
            }
            break;
        }
        case rocc::RoccMessageType::Disconnect: {
            auto disc = rocc::ParseDisconnectMessage(j);
            if (disc && on_participant_disconnected_) {
                on_participant_disconnected_(disc->participant_id);
            }
            break;
        }
        default:
            std::cerr << "[Signaling] Unknown ROCC message type: "
                      << j.value("type", "") << std::endl;
            break;
    }
}

} // namespace webrtc_demo
