#include "rocc_protocol.h"
#include "signaling_client.h"
#include "video_renderer.h"
#include "webrtc_client.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#if ENABLE_WIN32_UI
#include "win32_window.h"
#endif
#elif defined(__APPLE__) && ENABLE_MAC_UI
#include "mac_window.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::atomic<bool> g_shutdown_requested{false};

void SignalHandler(int /* sig */) {
    g_shutdown_requested = true;
}

struct CliOptions {
    std::string host;
    std::string port;
    std::string path{"/philips/rocc/mediaService/signaling"};
    bool host_explicit{false};
    bool port_explicit{false};
    bool path_explicit{false};

    std::string room_id;
    std::string token;
    std::string user_name;
    bool user_explicit{false};

    bool headless{false};
    bool use_tls{true};
    bool tls_explicit{false};
    bool insecure_tls{false};
    bool caller{false};
    bool list_audio_devices{false};
    bool list_audio_devices_json{false};
    std::string origin;
    std::vector<std::pair<std::string, std::string>> custom_headers;

    webrtc_demo::WebRtcClientConfig rtc_config;
};

void PrintUsage(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "ROCC & Signaling options:\n"
        << "  --token <jwt>           ROCC room access JWT (auto-parses roomId, signalingUrl, user)\n"
        << "  --room <uuid>           Override ROCC roomId\n"
        << "  --user <name>           Override local participant uniqueName\n"
        << "  --host <host>           Signaling server host\n"
        << "  --port <port>           Signaling server port (default: 443 for wss, 8080 for ws)\n"
        << "  --path <path>           WebSocket signaling path\n"
        << "  --origin <url>          HTTP Origin header on WebSocket upgrade (for NGINX org routing)\n"
        << "  --header <Key:Value>    Extra WebSocket handshake header (repeatable)\n"
        << "  --no-tls                Use ws:// instead of wss://\n"
        << "  --insecure-tls          Skip TLS certificate verification (local dev only!)\n"
        << "  --caller                Legacy non-ROCC mode: initiate offer immediately\n"
        << "\nMedia & WebRTC options:\n"
        << "  --codec <name>          Preferred video codec: H264 (default), H265, AV1, VP9, VP8\n"
        << "  --width <px>            Capture width (default: 1920)\n"
        << "  --height <px>           Capture height (default: 1080)\n"
        << "  --fps <n>               Capture frame rate (default: 30)\n"
        << "  --max-bitrate <bps>     Max video bitrate bps (0 = ROCC auto ladder 10M/15M/20M)\n"
        << "  --track-name <name>     ROCC track metadata name (default: 'Display 1')\n"
        << "  --stats-interval <sec>  RTCStats print interval in seconds (0 = off, default: 5)\n"
        << "  --synthetic             Use synthetic high-contrast test pattern generator\n"
        << "  --screen                Capture desktop display (macOS ScreenCaptureKit)\n"
        << "  --display <index>       Display index for --screen (default: 0)\n"
        << "  --device <index>        Camera/capture device index (default: 0)\n"
        << "  --audio                 Publish a 440Hz PCM16 test audio track via SDK AudioSource\n"
        << "  --tone-hz <hz>          Audio test tone frequency in Hz (default: 440)\n"
        << "  --mic [id|name|index]   Publish hardware OS microphone audio track\n"
        << "  --speaker <id|name|idx> Select hardware OS speaker output device\n"
        << "  --list-audio-devices    List OS microphones and speakers and exit\n"
        << "  --stun <url>            Extra STUN server URL\n"
        << "  --turn <url>            Extra TURN server URL\n"
        << "  --turn-user <user>      Extra TURN username\n"
        << "  --turn-pass <pass>      Extra TURN credential\n"
        << "  --force-relay           Force ICE relay (TURN only)\n"
        << "  --split-sessions        Use separate Console + Call PeerConnections per peer (ROCC 6-PC mode)\n"
        << "  --call-video            Include local camera on Call PeerConnection (with --split-sessions)\n"
        << "  --call-camera <index>   Camera index for Call PeerConnection (default: 0)\n"
        << "  --headless              Run without UI window\n"
        << "  --help                  Show this help message\n";
}

bool ParseArgs(int argc, char* argv[], CliOptions& opts) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const std::string& flag) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << std::endl;
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return false;
        } else if (arg == "--host") {
            if (const char* v = need_val(arg)) { opts.host = v; opts.host_explicit = true; } else return false;
        } else if (arg == "--port") {
            if (const char* v = need_val(arg)) { opts.port = v; opts.port_explicit = true; } else return false;
        } else if (arg == "--path") {
            if (const char* v = need_val(arg)) { opts.path = v; opts.path_explicit = true; } else return false;
        } else if (arg == "--origin") {
            if (const char* v = need_val(arg)) { opts.origin = v; } else return false;
        } else if (arg == "--header") {
            if (const char* v = need_val(arg)) {
                const std::string hv = v;
                auto colon = hv.find(':');
                if (colon == std::string::npos || colon == 0) {
                    std::cerr << "Invalid --header format (expected Key:Value): " << hv << std::endl;
                    return false;
                }
                std::string key = hv.substr(0, colon);
                std::string val = hv.substr(colon + 1);
                auto first = val.find_first_not_of(" \t");
                val = (first == std::string::npos) ? "" : val.substr(first);
                opts.custom_headers.emplace_back(std::move(key), std::move(val));
            } else return false;
        } else if (arg == "--room") {
            if (const char* v = need_val(arg)) { opts.room_id = v; } else return false;
        } else if (arg == "--token") {
            if (const char* v = need_val(arg)) { opts.token = v; } else return false;
        } else if (arg == "--user") {
            if (const char* v = need_val(arg)) { opts.user_name = v; opts.user_explicit = true; } else return false;
        } else if (arg == "--headless") {
            opts.headless = true;
        } else if (arg == "--no-tls") {
            opts.use_tls = false;
            opts.tls_explicit = true;
        } else if (arg == "--insecure-tls") {
            opts.insecure_tls = true;
        } else if (arg == "--caller") {
            opts.caller = true;
        } else if (arg == "--codec") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.codec = v; } else return false;
        } else if (arg == "--width") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.width = std::stoi(v); } else return false;
        } else if (arg == "--height") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.height = std::stoi(v); } else return false;
        } else if (arg == "--fps") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.fps = std::stoi(v); } else return false;
        } else if (arg == "--max-bitrate") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.max_bitrate_bps = std::stoi(v); } else return false;
        } else if (arg == "--track-name") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.track_name = v; } else return false;
        } else if (arg == "--stats-interval") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stream.stats_interval_sec = std::stoi(v); } else return false;
        } else if (arg == "--synthetic") {
            opts.rtc_config.use_synthetic_capture = true;
            opts.rtc_config.use_screen_capture = false;
        } else if (arg == "--screen") {
            opts.rtc_config.use_screen_capture = true;
            opts.rtc_config.use_synthetic_capture = false;
        } else if (arg == "--display") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.screen_display_index = static_cast<size_t>(std::stoul(v));
                opts.rtc_config.use_screen_capture = true;
                opts.rtc_config.use_synthetic_capture = false;
            } else return false;
        } else if (arg == "--display2") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.secondary_display_index = static_cast<size_t>(std::stoul(v));
                opts.rtc_config.enable_secondary_display = true;
                opts.rtc_config.use_screen_capture = true;
                opts.rtc_config.use_synthetic_capture = false;
            } else return false;
        } else if (arg == "--display2-res") {
            if (const char* v = need_val(arg)) {
                const std::string s(v);
                const auto sep = s.find('x');
                if (sep == std::string::npos) return false;
                opts.rtc_config.secondary_stream.width = std::stoi(s.substr(0, sep));
                opts.rtc_config.secondary_stream.height = std::stoi(s.substr(sep + 1));
            } else return false;
        } else if (arg == "--display2-fps") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.secondary_stream.fps = std::stoi(v);
            } else return false;
        } else if (arg == "--display2-max-kbps") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.secondary_stream.max_bitrate_bps = std::stoi(v) * 1000;
            } else return false;
        } else if (arg == "--device") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.capture_device_index = static_cast<size_t>(std::stoul(v));
                opts.rtc_config.use_synthetic_capture = false;
                opts.rtc_config.use_screen_capture = false;
            } else return false;
        } else if (arg == "--audio") {
            opts.rtc_config.enable_audio_track = true;
        } else if (arg == "--tone-hz") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.audio_tone_hz = std::stoi(v);
                opts.rtc_config.enable_audio_track = true;
            } else return false;
        } else if (arg == "--mic") {
            opts.rtc_config.enable_audio_track = true;
            opts.rtc_config.use_hardware_mic = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                opts.rtc_config.mic_device = argv[++i];
            } else {
                opts.rtc_config.mic_device = "default";
            }
        } else if (arg == "--speaker") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.speaker_device = v;
            } else return false;
        } else if (arg == "--list-audio-devices") {
            opts.list_audio_devices = true;
        } else if (arg == "--list-audio-devices-json") {
            opts.list_audio_devices = true;
            opts.list_audio_devices_json = true;
        } else if (arg == "--stun") {
            if (const char* v = need_val(arg)) { opts.rtc_config.stun_url = v; } else return false;
        } else if (arg == "--turn") {
            if (const char* v = need_val(arg)) { opts.rtc_config.turn_url = v; } else return false;
        } else if (arg == "--turn-user") {
            if (const char* v = need_val(arg)) { opts.rtc_config.turn_user = v; } else return false;
        } else if (arg == "--turn-pass") {
            if (const char* v = need_val(arg)) { opts.rtc_config.turn_pass = v; } else return false;
        } else if (arg == "--force-relay") {
            opts.rtc_config.force_relay = true;
        } else if (arg == "--split-sessions") {
            opts.rtc_config.split_sessions = true;
        } else if (arg == "--call-video") {
            opts.rtc_config.enable_call_video = true;
        } else if (arg == "--call-camera") {
            if (const char* v = need_val(arg)) {
                opts.rtc_config.enable_call_video = true;
                opts.rtc_config.call_camera_index = static_cast<size_t>(std::stoul(v));
            } else return false;
        } else {
            std::cerr << "Unknown option: " << arg << std::endl;
            PrintUsage(argv[0]);
            return false;
        }
    }

    // Extract ROCC metadata automatically from JWT when provided.
    if (!opts.token.empty()) {
        if (auto claims = rocc::ParseRoccJwtClaims(opts.token)) {
            if (opts.room_id.empty() && !claims->room_id.empty()) {
                opts.room_id = claims->room_id;
            }
            if (!opts.user_explicit && !claims->user_unique_name.empty()) {
                opts.user_name = claims->user_unique_name;
            }
            if (!claims->user_id.empty()) {
                opts.rtc_config.my_user_id = claims->user_id;
            }
            if (!claims->signaling_url.empty()) {
                if (auto parsed_url = rocc::ParseSignalingUrl(claims->signaling_url)) {
                    if (!opts.host_explicit) opts.host = parsed_url->host;
                    if (!opts.port_explicit) opts.port = parsed_url->port;
                    if (!opts.path_explicit) opts.path = parsed_url->path;
                    if (!opts.tls_explicit) opts.use_tls = parsed_url->use_tls;
                }
            }
        } else {
            std::cerr << "[CLI] Warning: --token is not valid base64url JWT JSON payload." << std::endl;
        }
    }

    if (opts.user_name.empty()) {
#ifdef __APPLE__
        opts.user_name = "MacNativeClient";
#elif defined(_WIN32)
        opts.user_name = "WindowsNativeClient";
#else
        opts.user_name = "LinuxNativeClient";
#endif
    }
    opts.rtc_config.my_unique_name = opts.user_name;

    if (opts.host.empty()) {
        opts.host = "127.0.0.1";
    }
    if (opts.port.empty()) {
        opts.port = opts.use_tls ? "443" : "8080";
    }

    if (opts.rtc_config.stream.max_bitrate_bps <= 0) {
        opts.rtc_config.stream.max_bitrate_bps = rocc::ComputeTargetBitrateBps(
            opts.rtc_config.stream.width, opts.rtc_config.stream.height, 0);
    }

    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);

    CliOptions opts;
    if (!ParseArgs(argc, argv, opts)) {
        return 1;
    }

    if (opts.list_audio_devices) {
        rocc::webrtc::WebRtcClientConfig cfg;
        cfg.enable_audio = true;
        cfg.enable_video = false;
        cfg.log.min_level = rocc::webrtc::LogLevel::Error;
        auto client = rocc::webrtc::WebRtcClient::Create(cfg);
        if (!client || !client->Initialize().ok()) {
            std::cerr << "Failed to initialize WebRtcClient for audio device enumeration\n";
            return 1;
        }
        auto mics = client->GetAudioInputDevices();
        auto speakers = client->GetAudioOutputDevices();
        auto json_escape = [](const std::string& s) {
            std::string out;
            out.reserve(s.size() + 8);
            for (unsigned char c : s) {
                switch (c) {
                    case '\\': out += "\\\\"; break;
                    case '"': out += "\\\""; break;
                    case '\b': out += "\\b"; break;
                    case '\f': out += "\\f"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (c < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                            out += buf;
                        } else {
                            out.push_back(static_cast<char>(c));
                        }
                        break;
                }
            }
            return out;
        };
        if (opts.list_audio_devices_json) {
            std::cout << "{\"microphones\":[";
            if (mics.ok()) {
                for (size_t i = 0; i < mics.value().size(); ++i) {
                    const auto& d = mics.value()[i];
                    if (i > 0) std::cout << ",";
                    std::cout << "{\"index\":" << d.index
                              << ",\"id\":\"" << json_escape(d.id)
                              << "\",\"name\":\"" << json_escape(d.name)
                              << "\",\"isDefault\":" << (d.is_default ? "true" : "false") << "}";
                }
            }
            std::cout << "],\"speakers\":[";
            if (speakers.ok()) {
                for (size_t i = 0; i < speakers.value().size(); ++i) {
                    const auto& d = speakers.value()[i];
                    if (i > 0) std::cout << ",";
                    std::cout << "{\"index\":" << d.index
                              << ",\"id\":\"" << json_escape(d.id)
                              << "\",\"name\":\"" << json_escape(d.name)
                              << "\",\"isDefault\":" << (d.is_default ? "true" : "false") << "}";
                }
            }
            std::cout << "]}\n";
        } else {
            std::cout << "Microphones:\n";
            if (mics.ok()) {
                for (const auto& d : mics.value()) {
                    std::cout << "  [" << d.index << "] " << d.name
                              << " (id=" << d.id << (d.is_default ? ", default" : "") << ")\n";
                }
            }
            std::cout << "Speakers:\n";
            if (speakers.ok()) {
                for (const auto& d : speakers.value()) {
                    std::cout << "  [" << d.index << "] " << d.name
                              << " (id=" << d.id << (d.is_default ? ", default" : "") << ")\n";
                }
            }
        }
        client->Shutdown();
        return 0;
    }

    std::cout << "=== ROCC Native WebRTC Agent ===" << std::endl;
    std::cout << "Signaling: " << (opts.use_tls ? "wss://" : "ws://")
              << opts.host << ":" << opts.port << opts.path << std::endl;
    std::cout << "Mode: " << (!opts.token.empty() ? "ROCC (roomId=" + opts.room_id + ")" : "Legacy Demo")
              << " | User: " << opts.user_name << std::endl;

    webrtc_demo::SignalingClient signaling;
    signaling.SetUseTls(opts.use_tls);
    signaling.SetInsecureTls(opts.insecure_tls);
    if (!opts.origin.empty()) {
        signaling.SetOrigin(opts.origin);
    }
    for (const auto& [k, v] : opts.custom_headers) {
        signaling.AddCustomHeader(k, v);
    }
    if (!opts.token.empty()) {
        signaling.SetRoccAuth(opts.room_id, opts.token, opts.user_name);
    }

    std::shared_ptr<webrtc_demo::VideoRenderer> renderer;
    std::shared_ptr<webrtc_demo::VideoRenderer> local_renderer;
#if (defined(_WIN32) && ENABLE_WIN32_UI) || (defined(__APPLE__) && ENABLE_MAC_UI)
    if (!opts.headless) {
        renderer = std::make_shared<webrtc_demo::VideoRenderer>();
        local_renderer = std::make_shared<webrtc_demo::VideoRenderer>();
    }
#endif

    auto rtc_client = std::make_shared<webrtc_demo::WebRtcClient>(opts.rtc_config);
    if (!rtc_client->Initialize(&signaling, renderer, local_renderer)) {
        std::cerr << "[Main] Failed to initialize WebRtcClient" << std::endl;
        return 1;
    }

    std::thread([weak_client = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)]() {
        std::string line;
        while (!g_shutdown_requested && std::getline(std::cin, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.empty()) continue;
            auto c = weak_client.lock();
            if (!c) break;
            if (line == "video:on") {
                c->SetVideoEnabled(true);
            } else if (line == "video:off") {
                c->SetVideoEnabled(false);
            } else if (line == "audio:on") {
                c->SetAudioEnabled(true);
            } else if (line == "audio:off") {
                c->SetAudioEnabled(false);
            } else if (line == "audio:tone") {
                c->UseAudioToneInput();
            } else if (line.rfind("mic:", 0) == 0) {
                c->SetAudioInputDevice(line.substr(4));
            } else if (line.rfind("speaker:", 0) == 0) {
                c->SetAudioOutputDevice(line.substr(8));
            } else if (line == "source:synthetic") {
                c->SwitchVideoSource("synthetic", 0);
            } else if (line == "source:device") {
                c->SwitchVideoSource("device", 0);
            } else if (line == "source:screen") {
                c->SwitchVideoSource("screen", 0);
            } else if (line.rfind("bitrate:", 0) == 0) {
                try {
                    const int bps = std::stoi(line.substr(8));
                    c->SetLiveMaxBitrate(bps);
                } catch (...) {}
            } else if (line.rfind("console-bitrate:", 0) == 0) {
                try {
                    c->SetLiveMaxBitrate(std::stoi(line.substr(16)), rocc::RoccSessionRole::Console);
                } catch (...) {}
            } else if (line.rfind("call-bitrate:", 0) == 0) {
                try {
                    c->SetLiveMaxBitrate(std::stoi(line.substr(13)), rocc::RoccSessionRole::Call);
                } catch (...) {}
            } else if (line.rfind("mute-rx:", 0) == 0) {
                c->SetParticipantAudioMuted(line.substr(8), true);
            } else if (line.rfind("unmute-rx:", 0) == 0) {
                c->SetParticipantAudioMuted(line.substr(10), false);
            } else if (line.rfind("restart-ice:", 0) == 0) {
                const std::string spec = line.substr(12);
                const auto colon = spec.find(':');
                if (colon == std::string::npos) {
                    c->RestartIce(spec);
                } else {
                    c->RestartIce(spec.substr(0, colon),
                                  rocc::ParseSessionRole(spec.substr(colon + 1)));
                }
            }
        }
    }).detach();

    if (!opts.token.empty()) {
        signaling.SetOnRoccAuthenticated([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const rocc::AuthResponsePayload& auth) {
            if (auto c = weak.lock()) c->OnRoccAuthenticated(auth);
        });
        signaling.SetOnRoccSdp([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const rocc::SdpMessagePayload& sdp) {
            if (auto c = weak.lock()) c->OnRoccSdp(sdp);
        });
        signaling.SetOnRoccIce([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const rocc::IceMessagePayload& ice) {
            if (auto c = weak.lock()) c->OnRoccIce(ice);
        });
        signaling.SetOnParticipantDisconnected([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const std::string& pid) {
            if (auto c = weak.lock()) c->OnParticipantDisconnected(pid);
        });
    } else {
        signaling.SetOnConnected([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client), caller = opts.caller]() {
            if (caller) {
                if (auto c = weak.lock()) c->StartCall();
            }
        });
        signaling.SetOnSdp([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const std::string& type, const std::string& sdp) {
            if (auto c = weak.lock()) c->OnRemoteSdp(type, sdp);
        });
        signaling.SetOnIceCandidate([weak = std::weak_ptr<webrtc_demo::WebRtcClient>(rtc_client)](const std::string& mid, int mline, const std::string& cand) {
            if (auto c = weak.lock()) c->OnRemoteIceCandidate(mid, mline, cand);
        });
    }

    signaling.Connect(opts.host, opts.port, opts.path);

#if defined(_WIN32) && ENABLE_WIN32_UI
    if (!opts.headless && renderer) {
        webrtc_demo::Win32Window window(GetModuleHandleW(nullptr), 1280, 540);
        if (window.Create(L"ROCC Native WebRTC Agent")) {
            window.AttachLocalRenderer(local_renderer);
            window.AttachRemoteRenderer(renderer);
            window.Show(SW_SHOW);
            MSG msg{};
            while (!g_shutdown_requested) {
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        g_shutdown_requested = true;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        }
    } else
#elif defined(__APPLE__) && ENABLE_MAC_UI
    if (!opts.headless && renderer) {
        webrtc_demo::MacVideoWindow window(1280, 560);
        if (window.Create("ROCC Native WebRTC Agent (Local & Remote)")) {
            window.AttachLocalRenderer(local_renderer);
            window.AttachRemoteRenderer(renderer);
            while (!g_shutdown_requested && window.PollEventsAndRender()) {
            }
            g_shutdown_requested = true;
        }
    } else
#endif
    {
        std::cout << "[Main] Running headless loop. Press Ctrl+C to exit." << std::endl;
        while (!g_shutdown_requested) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    std::cout << "[Main] Shutting down cleanly..." << std::endl;
    signaling.Disconnect();
    rtc_client->Shutdown();
    return 0;
}
