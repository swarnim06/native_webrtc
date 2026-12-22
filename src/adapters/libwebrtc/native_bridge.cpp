#include "adapters/libwebrtc/native_bridge.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "adapters/libwebrtc/native_rtc_error.h"
#include "adapters/libwebrtc/peer/native_observer_bridge.h"
#include "signaling/sdp_ice_utils.h"

#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_peerconnection_factory.h"
#include "api/data_channel_interface.h"
#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "rtc_base/copy_on_write_buffer.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/thread.h"

#ifdef __APPLE__
#include "platform/macos/mac_codec_factory.h"
#elif defined(_WIN32)
#include "platform/windows/win_codec_factory.h"
#endif

#ifdef WEBRTC_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <objbase.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace rocc::webrtc::internal {
namespace {

using ErrorCode = NativeErrorCode;
using LogLevel = NativeLogLevel;

void WriteErr(char* buf, size_t cap, const std::string& msg) {
    WriteNativeErr(buf, cap, msg);
}

class BridgeCreateSdpObserver : public ::webrtc::CreateSessionDescriptionObserver {
public:
    BridgeCreateSdpObserver(std::weak_ptr<NativeObserverBridge> bridge,
                            NativeSdpResultFn cb,
                            void* ctx)
        : bridge_(std::move(bridge)), cb_(cb), ctx_(ctx) {}

    ~BridgeCreateSdpObserver() override {
        if (cb_) {
            cb_(ctx_, false, static_cast<int>(ErrorCode::OperationFailed), "Cancelled", 0, "");
            cb_ = nullptr;
        }
    }

    void OnSuccess(::webrtc::SessionDescriptionInterface* desc) override {
        std::unique_ptr<::webrtc::SessionDescriptionInterface> owned(desc);
        auto cb = cb_;
        cb_ = nullptr;
        auto bridge = bridge_.lock();
        if (!cb) return;
        if (!bridge || bridge->IsClosed()) {
            cb(ctx_, false, static_cast<int>(ErrorCode::InvalidState), "PeerConnection closed", 0, "");
            return;
        }
        if (!owned) {
            cb(ctx_, false, static_cast<int>(ErrorCode::InternalError), "Null SessionDescription", 0, "");
            return;
        }
        std::string sdp_str;
        if (!owned->ToString(&sdp_str)) {
            cb(ctx_, false, static_cast<int>(ErrorCode::OperationFailed), "SDP ToString failed", 0, "");
            return;
        }
        cb(ctx_, true, 0, "", static_cast<int>(FromNativeSdpType(owned->GetType())), sdp_str.c_str());
    }

    void OnFailure(::webrtc::RTCError error) override {
        auto cb = cb_;
        cb_ = nullptr;
        if (!cb) return;
        cb(ctx_, false, FromNativeRtcErrorType(error.type()), error.message(), 0, "");
    }

private:
    std::weak_ptr<NativeObserverBridge> bridge_;
    NativeSdpResultFn cb_{nullptr};
    void* ctx_{nullptr};
};

class BridgeStatsSummaryObserver : public ::webrtc::RTCStatsCollectorCallback {
public:
    BridgeStatsSummaryObserver(std::weak_ptr<NativeObserverBridge> bridge,
                               NativeStatsSummaryFn cb,
                               void* ctx)
        : bridge_(std::move(bridge)), cb_(cb), ctx_(ctx) {}

    ~BridgeStatsSummaryObserver() override {
        if (cb_) {
            cb_(ctx_, nullptr);
            cb_ = nullptr;
        }
    }

    void OnStatsDelivered(
        const ::webrtc::scoped_refptr<const ::webrtc::RTCStatsReport>& report) override {
        auto cb = cb_;
        cb_ = nullptr;
        if (!cb) return;
        auto bridge = bridge_.lock();
        if (!bridge || bridge->IsClosed() || !report) {
            cb(ctx_, nullptr);
            return;
        }

        NativeStatsSummary summary{};
        std::string qlr;
        std::string impl;
        uint32_t best_video_bytes = 0;

        for (const ::webrtc::RTCStats& stats : *report) {
            if (stats.type() == ::webrtc::RTCOutboundRtpStreamStats::kType) {
                const auto& s = stats.cast_to<::webrtc::RTCOutboundRtpStreamStats>();
                if (s.kind.has_value() && *s.kind == "video") {
                    if (s.bytes_sent) summary.bytes_sent += *s.bytes_sent;
                    if (s.frames_encoded) summary.frames_encoded += *s.frames_encoded;
                    const uint64_t stream_bytes = s.bytes_sent.value_or(0);
                    if (stream_bytes >= best_video_bytes || impl.empty()) {
                        best_video_bytes = static_cast<uint32_t>(
                            (std::min<uint64_t>)(stream_bytes, UINT32_MAX));
                        if (s.frames_per_second) summary.frames_per_second = *s.frames_per_second;
                        if (s.frame_width) summary.frame_width = *s.frame_width;
                        if (s.frame_height) summary.frame_height = *s.frame_height;
                        if (s.quality_limitation_reason) qlr = *s.quality_limitation_reason;
                        if (s.encoder_implementation) impl = *s.encoder_implementation;
                        if (s.power_efficient_encoder) {
                            summary.is_hardware_encoder = *s.power_efficient_encoder;
                        }
                    }
                } else if (s.kind.has_value() && *s.kind == "audio") {
                    if (s.bytes_sent) summary.audio_bytes_sent += *s.bytes_sent;
                    if (s.packets_sent) summary.audio_packets_sent += *s.packets_sent;
                }
            } else if (stats.type() == ::webrtc::RTCInboundRtpStreamStats::kType) {
                const auto& in = stats.cast_to<::webrtc::RTCInboundRtpStreamStats>();
                if (in.kind.has_value() && *in.kind == "audio") {
                    if (in.bytes_received) summary.audio_bytes_received += *in.bytes_received;
                    if (in.packets_received) {
                        summary.audio_packets_received += static_cast<uint64_t>(*in.packets_received);
                    }
                }
            } else if (stats.type() == ::webrtc::RTCIceCandidatePairStats::kType) {
                const auto& pair = stats.cast_to<::webrtc::RTCIceCandidatePairStats>();
                if (pair.nominated.value_or(false) ||
                    (pair.state.has_value() && *pair.state == "succeeded")) {
                    if (pair.current_round_trip_time) {
                        summary.current_rtt_ms = (*pair.current_round_trip_time) * 1000.0;
                    }
                    if (pair.available_outgoing_bitrate) {
                        summary.available_outgoing_bitrate_bps = *pair.available_outgoing_bitrate;
                    }
                }
            } else if (stats.type() == ::webrtc::RTCRemoteInboundRtpStreamStats::kType) {
                const auto& remote_in = stats.cast_to<::webrtc::RTCRemoteInboundRtpStreamStats>();
                if (remote_in.packets_lost.has_value() && *remote_in.packets_lost > 0) {
                    summary.packets_lost += static_cast<uint64_t>(*remote_in.packets_lost);
                }
            }
        }
        summary.quality_limitation_reason = qlr.c_str();
        summary.encoder_implementation = impl.c_str();
        cb(ctx_, &summary);
    }

private:
    std::weak_ptr<NativeObserverBridge> bridge_;
    NativeStatsSummaryFn cb_{nullptr};
    void* ctx_{nullptr};
};

int MapIceCandidateTypeStr(const std::string& type_str) {
    if (type_str == "host") return 1;
    if (type_str == "srflx") return 2;
    if (type_str == "prflx") return 3;
    if (type_str == "relay") return 4;
    return 0;
}

int MapDcStatsStateStr(const std::string& s) {
    if (s == "connecting") return 0;
    if (s == "open") return 1;
    if (s == "closing") return 2;
    if (s == "closed") return 3;
    return 0;
}

std::string ShortCodecName(const std::string& mime) {
    const auto slash = mime.find('/');
    return (slash != std::string::npos && slash + 1 < mime.size()) ? mime.substr(slash + 1) : mime;
}

class BridgeDiagnosticsObserver : public ::webrtc::RTCStatsCollectorCallback {
public:
    BridgeDiagnosticsObserver(std::weak_ptr<NativeObserverBridge> bridge,
                              NativeDiagnosticsFn cb,
                              void* ctx)
        : bridge_(std::move(bridge)), cb_(cb), ctx_(ctx) {}

    ~BridgeDiagnosticsObserver() override {
        if (cb_) {
            cb_(ctx_, nullptr);
            cb_ = nullptr;
        }
    }

    void OnStatsDelivered(
        const ::webrtc::scoped_refptr<const ::webrtc::RTCStatsReport>& report) override {
        auto cb = cb_;
        cb_ = nullptr;
        if (!cb) return;
        auto bridge = bridge_.lock();
        if (!bridge || bridge->IsClosed() || !report) {
            cb(ctx_, nullptr);
            return;
        }

        std::deque<std::string> str_pool;
        auto intern = [&](const std::string& s) -> const char* {
            str_pool.push_back(s);
            return str_pool.back().c_str();
        };

        std::unordered_map<std::string, std::string> codec_by_id;
        std::unordered_map<std::string, int> cand_type_by_id;
        std::unordered_map<std::string, std::string> cand_proto_by_id;
        std::unordered_map<std::string, std::string> source_track_by_id;
        std::unordered_map<uint32_t, uint64_t> remote_lost_by_ssrc;

        NativeDiagnosticsSnapshot snap{};
        snap.timestamp_us = report->timestamp().us();

        std::string selected_pair_id;
        std::string transport_local_proto;

        for (const ::webrtc::RTCStats& stats : *report) {
            if (stats.type() == ::webrtc::RTCCodecStats::kType) {
                const auto& c = stats.cast_to<::webrtc::RTCCodecStats>();
                if (c.mime_type) codec_by_id[c.id()] = ShortCodecName(*c.mime_type);
            } else if (stats.type() == ::webrtc::RTCLocalIceCandidateStats::kType) {
                const auto& lc = stats.cast_to<::webrtc::RTCLocalIceCandidateStats>();
                if (lc.candidate_type) cand_type_by_id[lc.id()] = MapIceCandidateTypeStr(*lc.candidate_type);
                if (lc.protocol) cand_proto_by_id[lc.id()] = *lc.protocol;
            } else if (stats.type() == ::webrtc::RTCRemoteIceCandidateStats::kType) {
                const auto& rc = stats.cast_to<::webrtc::RTCRemoteIceCandidateStats>();
                if (rc.candidate_type) cand_type_by_id[rc.id()] = MapIceCandidateTypeStr(*rc.candidate_type);
            } else if (stats.type() == ::webrtc::RTCTransportStats::kType) {
                const auto& tr = stats.cast_to<::webrtc::RTCTransportStats>();
                if (tr.selected_candidate_pair_id) selected_pair_id = *tr.selected_candidate_pair_id;
                if (tr.bytes_sent) snap.total_bytes_sent += *tr.bytes_sent;
                if (tr.bytes_received) snap.total_bytes_received += *tr.bytes_received;
            } else if (stats.type() == ::webrtc::RTCVideoSourceStats::kType) {
                const auto& vs = stats.cast_to<::webrtc::RTCVideoSourceStats>();
                if (vs.track_identifier) source_track_by_id[vs.id()] = *vs.track_identifier;
            } else if (stats.type() == ::webrtc::RTCAudioSourceStats::kType) {
                const auto& as = stats.cast_to<::webrtc::RTCAudioSourceStats>();
                if (as.track_identifier) source_track_by_id[as.id()] = *as.track_identifier;
                if (as.audio_level) snap.input_audio_level = (std::max)(snap.input_audio_level, *as.audio_level);
            } else if (stats.type() == ::webrtc::RTCRemoteInboundRtpStreamStats::kType) {
                const auto& ri = stats.cast_to<::webrtc::RTCRemoteInboundRtpStreamStats>();
                if (ri.ssrc && ri.packets_lost && *ri.packets_lost > 0) {
                    remote_lost_by_ssrc[*ri.ssrc] += static_cast<uint64_t>(*ri.packets_lost);
                }
                if (ri.kind && *ri.kind == "audio" && ri.packets_lost && *ri.packets_lost > 0) {
                    snap.audio_packets_lost += static_cast<uint64_t>(*ri.packets_lost);
                }
            }
        }

        std::vector<NativeOutboundVideoStats> out_videos;
        std::vector<NativeInboundVideoStats> in_videos;
        std::vector<NativeDataChannelStatsEntry> dc_entries;

        for (const ::webrtc::RTCStats& stats : *report) {
            if (stats.type() == ::webrtc::RTCOutboundRtpStreamStats::kType) {
                const auto& s = stats.cast_to<::webrtc::RTCOutboundRtpStreamStats>();
                if (s.kind && *s.kind == "video") {
                    NativeOutboundVideoStats v{};
                    v.ssrc = s.ssrc.value_or(0);
                    v.mid = intern(s.mid.value_or(""));
                    std::string tid;
                    if (s.media_source_id) {
                        auto it = source_track_by_id.find(*s.media_source_id);
                        if (it != source_track_by_id.end()) tid = it->second;
                    }
                    v.track_id = intern(tid);
                    v.bytes_sent = s.bytes_sent.value_or(0);
                    v.packets_sent = s.packets_sent.value_or(0);
                    v.frames_encoded = s.frames_encoded.value_or(0);
                    v.frames_per_second = s.frames_per_second.value_or(0.0);
                    v.frame_width = s.frame_width.value_or(0);
                    v.frame_height = s.frame_height.value_or(0);
                    v.encoder_implementation = intern(s.encoder_implementation.value_or(""));
                    v.is_hardware_encoder = s.power_efficient_encoder.value_or(false);
                    std::string cname;
                    if (s.codec_id) {
                        auto it = codec_by_id.find(*s.codec_id);
                        if (it != codec_by_id.end()) cname = it->second;
                    }
                    v.codec_name = intern(cname);
                    v.quality_limitation_reason = intern(s.quality_limitation_reason.value_or(""));
                    if (auto lit = remote_lost_by_ssrc.find(v.ssrc); lit != remote_lost_by_ssrc.end()) {
                        v.packets_lost = lit->second;
                    }
                    v.target_bitrate_bps = s.target_bitrate.value_or(0.0);
                    v.total_encode_time_sec = s.total_encode_time.value_or(0.0);
                    out_videos.push_back(v);
                } else if (s.kind && *s.kind == "audio") {
                    snap.audio_bytes_sent += s.bytes_sent.value_or(0);
                    snap.audio_packets_sent += s.packets_sent.value_or(0);
                }
            } else if (stats.type() == ::webrtc::RTCInboundRtpStreamStats::kType) {
                const auto& in = stats.cast_to<::webrtc::RTCInboundRtpStreamStats>();
                if (in.kind && *in.kind == "video") {
                    NativeInboundVideoStats v{};
                    v.ssrc = in.ssrc.value_or(0);
                    v.mid = intern(in.mid.value_or(""));
                    v.track_id = intern(in.track_identifier.value_or(""));
                    v.bytes_received = in.bytes_received.value_or(0);
                    v.packets_received = in.packets_received.value_or(0);
                    if (in.packets_lost && *in.packets_lost > 0) {
                        v.packets_lost = static_cast<uint64_t>(*in.packets_lost);
                    }
                    v.frames_decoded = in.frames_decoded.value_or(0);
                    v.frames_dropped = in.frames_dropped.value_or(0);
                    v.frames_per_second = in.frames_per_second.value_or(0.0);
                    v.frame_width = in.frame_width.value_or(0);
                    v.frame_height = in.frame_height.value_or(0);
                    v.jitter_ms = in.jitter.value_or(0.0) * 1000.0;
                    v.freeze_count = in.freeze_count.value_or(0);
                    v.total_freezes_duration_sec = in.total_freezes_duration.value_or(0.0);
                    v.total_decode_time_sec = in.total_decode_time.value_or(0.0);
                    v.decoder_implementation = intern(in.decoder_implementation.value_or(""));
                    std::string cname;
                    if (in.codec_id) {
                        auto it = codec_by_id.find(*in.codec_id);
                        if (it != codec_by_id.end()) cname = it->second;
                    }
                    v.codec_name = intern(cname);
                    in_videos.push_back(v);
                } else if (in.kind && *in.kind == "audio") {
                    snap.audio_bytes_received += in.bytes_received.value_or(0);
                    snap.audio_packets_received += in.packets_received.value_or(0);
                    if (in.packets_lost && *in.packets_lost > 0) {
                        snap.audio_packets_lost += static_cast<uint64_t>(*in.packets_lost);
                    }
                    if (in.jitter) {
                        snap.audio_jitter_ms = (std::max)(snap.audio_jitter_ms, (*in.jitter) * 1000.0);
                    }
                    if (in.audio_level) {
                        snap.output_audio_level = (std::max)(snap.output_audio_level, *in.audio_level);
                    }
                }
            } else if (stats.type() == ::webrtc::RTCIceCandidatePairStats::kType) {
                const auto& pair = stats.cast_to<::webrtc::RTCIceCandidatePairStats>();
                const bool is_selected = (!selected_pair_id.empty() && pair.id() == selected_pair_id) ||
                                         pair.nominated.value_or(false) ||
                                         (pair.state && *pair.state == "succeeded");
                if (is_selected) {
                    if (pair.current_round_trip_time) {
                        snap.current_rtt_ms = (*pair.current_round_trip_time) * 1000.0;
                    }
                    if (pair.available_outgoing_bitrate) {
                        snap.available_outgoing_bitrate_bps = *pair.available_outgoing_bitrate;
                    }
                    if (pair.local_candidate_id) {
                        if (auto it = cand_type_by_id.find(*pair.local_candidate_id);
                            it != cand_type_by_id.end()) {
                            snap.local_candidate_type = it->second;
                        }
                        if (auto pit = cand_proto_by_id.find(*pair.local_candidate_id);
                            pit != cand_proto_by_id.end()) {
                            transport_local_proto = pit->second;
                        }
                    }
                    if (pair.remote_candidate_id) {
                        if (auto it = cand_type_by_id.find(*pair.remote_candidate_id);
                            it != cand_type_by_id.end()) {
                            snap.remote_candidate_type = it->second;
                        }
                    }
                }
            } else if (stats.type() == ::webrtc::RTCDataChannelStats::kType) {
                const auto& dc = stats.cast_to<::webrtc::RTCDataChannelStats>();
                NativeDataChannelStatsEntry entry{};
                entry.label = intern(dc.label.value_or(""));
                entry.id = dc.data_channel_identifier.value_or(-1);
                entry.state = MapDcStatsStateStr(dc.state.value_or("connecting"));
                entry.messages_sent = dc.messages_sent.value_or(0);
                entry.bytes_sent = dc.bytes_sent.value_or(0);
                entry.messages_received = dc.messages_received.value_or(0);
                entry.bytes_received = dc.bytes_received.value_or(0);
                dc_entries.push_back(entry);
            }
        }

        snap.outbound_video = out_videos.empty() ? nullptr : out_videos.data();
        snap.outbound_video_count = out_videos.size();
        snap.inbound_video = in_videos.empty() ? nullptr : in_videos.data();
        snap.inbound_video_count = in_videos.size();
        snap.local_protocol = intern(transport_local_proto);
        snap.data_channels = dc_entries.empty() ? nullptr : dc_entries.data();
        snap.data_channel_count = dc_entries.size();
        cb(ctx_, &snap);
    }

private:
    std::weak_ptr<NativeObserverBridge> bridge_;
    NativeDiagnosticsFn cb_{nullptr};
    void* ctx_{nullptr};
};

class BridgeSetLocalObserver : public ::webrtc::SetLocalDescriptionObserverInterface {
public:
    BridgeSetLocalObserver(std::weak_ptr<NativeObserverBridge> bridge,
                           NativeCompletionFn cb,
                           void* ctx)
        : bridge_(std::move(bridge)), cb_(cb), ctx_(ctx) {}

    ~BridgeSetLocalObserver() override {
        if (cb_) {
            cb_(ctx_, static_cast<int>(ErrorCode::OperationFailed), "Cancelled");
            cb_ = nullptr;
        }
    }

    void OnSetLocalDescriptionComplete(::webrtc::RTCError error) override {
        auto cb = cb_;
        cb_ = nullptr;
        if (!cb) return;
        auto bridge = bridge_.lock();
        if (!bridge || bridge->IsClosed()) {
            cb(ctx_, static_cast<int>(ErrorCode::InvalidState), "PeerConnection closed");
            return;
        }
        cb(ctx_, error.ok() ? 0 : FromNativeRtcErrorType(error.type()),
           error.ok() ? "" : error.message());
    }

private:
    std::weak_ptr<NativeObserverBridge> bridge_;
    NativeCompletionFn cb_{nullptr};
    void* ctx_{nullptr};
};

class BridgeSetRemoteObserver : public ::webrtc::SetRemoteDescriptionObserverInterface {
public:
    BridgeSetRemoteObserver(std::weak_ptr<NativeObserverBridge> bridge,
                            NativeCompletionFn cb,
                            void* ctx)
        : bridge_(std::move(bridge)), cb_(cb), ctx_(ctx) {}

    ~BridgeSetRemoteObserver() override {
        if (cb_) {
            cb_(ctx_, static_cast<int>(ErrorCode::OperationFailed), "Cancelled");
            cb_ = nullptr;
        }
    }

    void OnSetRemoteDescriptionComplete(::webrtc::RTCError error) override {
        auto cb = cb_;
        cb_ = nullptr;
        if (!cb) return;
        auto bridge = bridge_.lock();
        if (!bridge || bridge->IsClosed()) {
            cb(ctx_, static_cast<int>(ErrorCode::InvalidState), "PeerConnection closed");
            return;
        }
        cb(ctx_, error.ok() ? 0 : FromNativeRtcErrorType(error.type()),
           error.ok() ? "" : error.message());
    }

private:
    std::weak_ptr<NativeObserverBridge> bridge_;
    NativeCompletionFn cb_{nullptr};
    void* ctx_{nullptr};
};

}  // namespace

#ifdef WEBRTC_WIN
namespace {
bool EnsureWinsockInitialized(char* err_buf, size_t err_cap) {
    static std::once_flag once;
    static int wsa_err = 0;
    std::call_once(once, []() {
        WSADATA wsa_data{};
        wsa_err = WSAStartup(MAKEWORD(2, 2), &wsa_data);
    });
    if (wsa_err != 0) {
        WriteErr(err_buf, err_cap, "WSAStartup(2.2) failed");
        return false;
    }
    return true;
}

// libwebrtc's Windows audio device module loads COM in-proc servers (e.g. the
// mfwmaaec.dll AEC DMO). If the last COM apartment in the process is torn down
// during factory shutdown, COM unloads those DLLs while libwebrtc may still touch
// them, crashing intermittently. Pin the MTA for the process lifetime.
bool EnsureComMtaPinned(char* err_buf, size_t err_cap) {
    static std::once_flag once;
    static HRESULT hr = S_OK;
    std::call_once(once, []() {
        CO_MTA_USAGE_COOKIE cookie = nullptr;
        hr = CoIncrementMTAUsage(&cookie);
    });
    if (FAILED(hr)) {
        WriteErr(err_buf, err_cap, "CoIncrementMTAUsage failed");
        return false;
    }
    return true;
}
}  // namespace
#endif

RoccNativeFactory* NativeFactory_Create(bool enable_audio,
                                        bool enable_video,
                                        bool prefer_hw_codecs,
                                        NativeLogFn log_fn,
                                        void* log_ctx,
                                        char* err_buf,
                                        size_t err_cap) {
#ifdef WEBRTC_WIN
    if (!EnsureWinsockInitialized(err_buf, err_cap) || !EnsureComMtaPinned(err_buf, err_cap)) {
        return nullptr;
    }
#endif

    auto* f = new RoccNativeFactory();
    f->registry = std::make_shared<FactoryResourceRegistry>();
    f->prefer_hw_codecs = prefer_hw_codecs;
    f->log_fn = log_fn;
    f->log_ctx = log_ctx;

    f->adm = enable_audio ? CreateSdkAudioDeviceModule(log_fn, log_ctx) : nullptr;

#ifdef __APPLE__
    if (!CreateMacPeerConnectionFactory(f, enable_video, prefer_hw_codecs)) {
        f->log_fn = nullptr;
        WriteErr(err_buf, err_cap, "CreateMacPeerConnectionFactory failed");
        NativeFactory_Destroy(f);
        return nullptr;
    }
#else
    ::webrtc::InitializeSSL();

    f->network_thread = ::webrtc::Thread::CreateWithSocketServer();
    if (!f->network_thread || !f->network_thread->SetName("rocc_webrtc_net", nullptr) ||
        !f->network_thread->Start()) {
        f->network_thread.reset();
        f->log_fn = nullptr;
        WriteErr(err_buf, err_cap, "Failed to start WebRTC network thread");
        NativeFactory_Destroy(f);
        return nullptr;
    }

    f->signaling_thread = ::webrtc::Thread::Create();
    if (!f->signaling_thread || !f->signaling_thread->SetName("rocc_webrtc_sig", nullptr) ||
        !f->signaling_thread->Start()) {
        f->signaling_thread.reset();
        f->log_fn = nullptr;
        WriteErr(err_buf, err_cap, "Failed to start WebRTC signaling thread");
        NativeFactory_Destroy(f);
        return nullptr;
    }

    std::unique_ptr<::webrtc::VideoEncoderFactory> video_enc;
    std::unique_ptr<::webrtc::VideoDecoderFactory> video_dec;
    if (enable_video) {
#if defined(_WIN32)
        video_enc = CreateWinVideoEncoderFactory(prefer_hw_codecs);
        video_dec = CreateWinVideoDecoderFactory(prefer_hw_codecs);
#else
        (void)prefer_hw_codecs;
        video_enc = ::webrtc::CreateBuiltinVideoEncoderFactory();
        video_dec = ::webrtc::CreateBuiltinVideoDecoderFactory();
#endif
    }

    auto create_pc_factory = [f]<typename ThreadPtr>(
                                 ThreadPtr net_thread,
                                 ThreadPtr sig_thread,
                                 ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm,
                                 ::webrtc::scoped_refptr<::webrtc::AudioEncoderFactory> a_enc,
                                 ::webrtc::scoped_refptr<::webrtc::AudioDecoderFactory> a_dec,
                                 std::unique_ptr<::webrtc::VideoEncoderFactory> v_enc,
                                 std::unique_ptr<::webrtc::VideoDecoderFactory> v_dec)
        -> ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> {
        ::webrtc::scoped_refptr<::webrtc::AudioProcessing> apm =
            adm ? CreateSdkAudioProcessing() : nullptr;
        if constexpr (requires(ThreadPtr t) {
                          ::webrtc::CreatePeerConnectionFactory(
                              t,
                              t,
                              adm,
                              a_enc,
                              a_dec,
                              std::move(v_enc),
                              std::move(v_dec),
                              nullptr,
                              apm);
                      }) {
            // M156+ removed the dedicated worker thread; dispatch ADM calls via networkThread.
            f->worker_thread_raw = net_thread;
            return ::webrtc::CreatePeerConnectionFactory(
                net_thread,
                sig_thread,
                std::move(adm),
                std::move(a_enc),
                std::move(a_dec),
                std::move(v_enc),
                std::move(v_dec),
                nullptr,
                std::move(apm));
        } else {
            f->worker_thread = ::webrtc::Thread::Create();
            if (!f->worker_thread || !f->worker_thread->SetName("rocc_webrtc_wrk", nullptr) ||
                !f->worker_thread->Start()) {
                f->worker_thread.reset();
                return nullptr;
            }
            f->worker_thread_raw = f->worker_thread.get();
            return ::webrtc::CreatePeerConnectionFactory(
                net_thread,
                f->worker_thread.get(),
                sig_thread,
                std::move(adm),
                std::move(a_enc),
                std::move(a_dec),
                std::move(v_enc),
                std::move(v_dec),
                nullptr,
                std::move(apm));
        }
    };

    f->factory = create_pc_factory(
        f->network_thread.get(),
        f->signaling_thread.get(),
        f->adm,
        ::webrtc::CreateBuiltinAudioEncoderFactory(),
        ::webrtc::CreateBuiltinAudioDecoderFactory(),
        std::move(video_enc),
        std::move(video_dec));

    if (!f->factory) {
        f->log_fn = nullptr;
        WriteErr(err_buf, err_cap, "webrtc::CreatePeerConnectionFactory returned null");
        NativeFactory_Destroy(f);
        return nullptr;
    }

    // Drain any async initialization tasks posted onto WebRTC threads before returning
    // so an immediate Shutdown() cannot race with startup.
    if (f->network_thread) f->network_thread->BlockingCall([] {});
    if (f->worker_thread) f->worker_thread->BlockingCall([] {});
    if (f->signaling_thread) f->signaling_thread->BlockingCall([] {});
#endif

    if (f->log_fn) {
        f->log_fn(f->log_ctx, static_cast<int>(LogLevel::Info), "PeerConnectionFactory initialized");
    }
    return f;
}

bool NativeFactory_IsOnLibWebRtcThread(RoccNativeFactory* f) {
    if (!f) return false;
#ifdef __APPLE__
    return MacIsOnLibWebRtcThread(f->objc_factory);
#else
    if (f->signaling_thread && f->signaling_thread->IsCurrent()) return true;
    if (f->worker_thread && f->worker_thread->IsCurrent()) return true;
    if (f->network_thread && f->network_thread->IsCurrent()) return true;
    if (f->worker_thread_raw && f->worker_thread_raw->IsCurrent()) return true;
    return false;
#endif
}

void NativeFactory_Destroy(RoccNativeFactory* f) {
    if (!f) return;
    if (NativeFactory_IsOnLibWebRtcThread(f)) {
        const char* msg =
            "NativeFactory_Destroy called from a libwebrtc thread; refusing to avoid deadlock";
        if (f->log_fn) {
            f->log_fn(f->log_ctx, static_cast<int>(LogLevel::Error), msg);
        } else {
            std::fprintf(stderr, "[rocc-webrtc][ERROR] %s\n", msg);
        }
        return;
    }
    if (f->registry) {
        f->registry->ReleaseAllBeforeThreadShutdown();
    }
    f->factory = nullptr;
#ifdef __APPLE__
    DestroyMacPeerConnectionFactory(f);
    f->worker_thread_raw = nullptr;
#else
    if (f->adm) {
        if (f->worker_thread_raw) {
            f->worker_thread_raw->BlockingCall([&] { (void)f->adm->Terminate(); });
        } else {
            (void)f->adm->Terminate();
        }
        ClearSdkAudioDeviceModuleLog(f->adm.get());
        f->adm = nullptr;
    }
    f->worker_thread_raw = nullptr;
    if (f->signaling_thread) {
        f->signaling_thread->BlockingCall([] {});
        f->signaling_thread->Stop();
        f->signaling_thread.reset();
    }
    if (f->worker_thread) {
        f->worker_thread->BlockingCall([] {});
        f->worker_thread->Stop();
        f->worker_thread.reset();
    }
    if (f->network_thread) {
        f->network_thread->BlockingCall([] {});
        f->network_thread->Stop();
        f->network_thread.reset();
    }
#endif
    if (f->log_fn) {
        f->log_fn(f->log_ctx, static_cast<int>(LogLevel::Debug), "FactoryManager shut down");
    }
    delete f;
}

::webrtc::PeerConnectionFactoryInterface* NativeFactory_Raw(RoccNativeFactory* f) {
    return f ? f->factory.get() : nullptr;
}

int NativeFactory_GetRtpCapabilities(RoccNativeFactory* factory,
                                     bool sender,
                                     int kind,
                                     NativeCodecCapabilityFn cb,
                                     void* ctx,
                                     char* err_buf,
                                     size_t err_cap) {
    if (!factory || !factory->factory) {
        WriteErr(err_buf, err_cap, "Factory is not initialized");
        return static_cast<int>(ErrorCode::NotInitialized);
    }
    if (!cb) return 0;
#ifdef __APPLE__
    return MacForEachRtpCapability(
        factory->objc_factory, sender, kind, cb, ctx, err_buf, err_cap);
#else
    const auto media_type = (static_cast<NativeMediaKind>(kind) == NativeMediaKind::Audio)
        ? ::webrtc::MediaType::AUDIO
        : ::webrtc::MediaType::VIDEO;
    const ::webrtc::RtpCapabilities caps = sender
        ? factory->factory->GetRtpSenderCapabilities(media_type)
        : factory->factory->GetRtpReceiverCapabilities(media_type);
    for (const auto& c : caps.codecs) {
        std::string fmtp;
        for (const auto& kv : c.parameters) {
            if (!fmtp.empty()) fmtp += ";";
            fmtp += kv.first;
            if (!kv.second.empty()) {
                fmtp += "=" + kv.second;
            }
        }
        cb(ctx,
           c.name.c_str(),
           c.mime_type().c_str(),
           c.clock_rate.value_or(0),
           c.num_channels.value_or(0),
           fmtp.c_str());
    }
    return 0;
#endif
}

int NativeFactory_GetHardwareCodecSupport(RoccNativeFactory* factory,
                                          bool* h264_enc,
                                          bool* h264_dec,
                                          bool* h265_enc,
                                          bool* h265_dec,
                                          bool* av1_enc,
                                          bool* av1_dec,
                                          NativeStringItemFn adapter_cb,
                                          void* adapter_ctx,
                                          char* err_buf,
                                          size_t err_cap) {
    if (!factory || !factory->factory) {
        WriteErr(err_buf, err_cap, "Factory is not initialized");
        return static_cast<int>(ErrorCode::NotInitialized);
    }
    bool h264e = false, h264d = false, h265e = false, h265d = false, av1e = false, av1d = false;
    std::string adapter;
#ifdef __APPLE__
    if (factory->prefer_hw_codecs) {
        MacProbeHardwareCodecSupport(
            factory->objc_factory, &h264e, &h264d, &h265e, &h265d, &av1e, &av1d, adapter);
    } else {
        adapter = "Software Codec Factory";
    }
#elif defined(_WIN32)
    WinProbeHardwareCodecSupport(
        factory->prefer_hw_codecs, &h264e, &h264d, &h265e, &h265d, &av1e, &av1d, adapter);
#else
    adapter = "libwebrtc Builtin Software";
#endif
    if (h264_enc) *h264_enc = h264e;
    if (h264_dec) *h264_dec = h264d;
    if (h265_enc) *h265_enc = h265e;
    if (h265_dec) *h265_dec = h265d;
    if (av1_enc) *av1_enc = av1e;
    if (av1_dec) *av1_dec = av1d;
    if (adapter_cb) adapter_cb(adapter_ctx, adapter.c_str());
    return 0;
}

RoccNativePc* NativePc_Create(RoccNativeFactory* factory,
                              const NativePcConfig* config,
                              const NativePcCallbacks* callbacks,
                              int* out_err_code,
                              char* err_buf,
                              size_t err_cap) {
    // Unconditionally take ownership of callbacks->user_data until NativeObserverBridge
    // successfully assumes ownership, ensuring zero leaks or double-frees on failure paths.
    struct ScopedUserDataGuard {
        const NativePcCallbacks* cbs{nullptr};
        ~ScopedUserDataGuard() {
            if (cbs && cbs->release_user_data && cbs->user_data) {
                cbs->release_user_data(cbs->user_data);
            }
        }
        void Release() noexcept { cbs = nullptr; }
    } user_data_guard{callbacks};

    if (!factory || !factory->factory || !config || !callbacks) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::NotInitialized);
        WriteErr(err_buf, err_cap, "Factory or config is null");
        return nullptr;
    }

    NativeStatus val_err = ValidateNativePcConfig(*config);
    if (!val_err.ok()) {
        if (out_err_code) *out_err_code = val_err.code;
        WriteErr(err_buf, err_cap, val_err.message);
        return nullptr;
    }

#ifdef __APPLE__
    auto bridge = std::make_shared<NativeObserverBridge>(
        *callbacks, factory->factory, factory->registry, factory->objc_factory);
#else
    auto bridge = std::make_shared<NativeObserverBridge>(
        *callbacks, factory->factory, factory->registry, nullptr);
#endif
    // Bridge destructor now owns callbacks->user_data via release_user_data.
    user_data_guard.Release();
    auto rtc_cfg = BuildNativeRtcConfig(*config);
    // Out-of-line RTCConfiguration::~RTCConfiguration() lives inside libwebrtc.a and expects
    // Chromium std::vector layout ({begin, size, cap}); keep rtc_cfg in Chromium layout until
    // destruction rather than converting back to Apple layout.
    ConvertRtcConfigToChromium(rtc_cfg);
    ::webrtc::PeerConnectionDependencies deps(bridge.get());
    auto pc_or_err = factory->factory->CreatePeerConnectionOrError(rtc_cfg, std::move(deps));

    if (!pc_or_err.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteErr(err_buf, err_cap, pc_or_err.error().message());
        return nullptr;
    }

    auto* native_pc = new RoccNativePc();
    native_pc->registry = factory->registry;
    native_pc->factory = factory->factory;
#ifdef __APPLE__
    native_pc->objc_factory = factory->objc_factory;
#endif
    native_pc->bridge = std::move(bridge);
    native_pc->pc = pc_or_err.MoveValue();
    native_pc->bridge->SetDcRegistry(native_pc->dc_registry);
    if (native_pc->registry) {
        native_pc->registry->Register(native_pc, [](void* p) {
            NativePc_Close(static_cast<RoccNativePc*>(p));
        });
    }
    return native_pc;
}

void NativePc_Close(RoccNativePc* pc) {
    if (!pc) return;
    if (pc->closed.exchange(true, std::memory_order_acq_rel)) return;

    ::webrtc::scoped_refptr<::webrtc::PeerConnectionInterface> native_pc;
    std::shared_ptr<NativeObserverBridge> bridge;
    std::shared_ptr<NativeDcRegistry> dcs;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        native_pc = std::move(pc->pc);
        bridge = std::move(pc->bridge);
        dcs = pc->dc_registry;
        pc->factory = nullptr;
        pc->objc_factory = nullptr;
    }

    if (bridge) {
        bridge->MarkClosed();
    }
    if (dcs) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        dcs->closed = true;
        dcs->entries.clear();
    }
    if (bridge) {
        bridge->DetachAllDataChannels();
    }
    if (native_pc) {
        native_pc->Close();
        native_pc = nullptr;
    }
    if (bridge) {
        bridge->ReleaseFactory();
    }
}

void NativePc_Destroy(RoccNativePc* pc) {
    if (!pc) return;
    auto registry = pc->registry;
    if (registry) {
        registry->DestroyHandle(pc, [](void* p) { NativePc_Close(static_cast<RoccNativePc*>(p)); });
        return;
    }
    NativePc_Close(pc);
    delete pc;
}

void NativePc_CreateOffer(RoccNativePc* pc, bool ice_restart, NativeSdpResultFn cb, void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, false, static_cast<int>(ErrorCode::InvalidState), "PeerConnection is closed", 0, "");
        return;
    }
    ::webrtc::PeerConnectionInterface::RTCOfferAnswerOptions opts;
    opts.ice_restart = ice_restart;
    auto obs = ::webrtc::make_ref_counted<BridgeCreateSdpObserver>(snap.bridge, cb, ctx);
    snap.pc->CreateOffer(obs.get(), opts);
}

void NativePc_CreateAnswer(RoccNativePc* pc, NativeSdpResultFn cb, void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, false, static_cast<int>(ErrorCode::InvalidState), "PeerConnection is closed", 0, "");
        return;
    }
    auto obs = ::webrtc::make_ref_counted<BridgeCreateSdpObserver>(snap.bridge, cb, ctx);
    snap.pc->CreateAnswer(obs.get(), ::webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
}

void NativePc_SetLocalDescription(RoccNativePc* pc,
                                  int sdp_type,
                                  const char* sdp,
                                  NativeCompletionFn cb,
                                  void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, static_cast<int>(ErrorCode::InvalidState), "PeerConnection is closed");
        return;
    }
    NativeStatus err;
    auto native_desc = CreateNativeSessionDescription(sdp_type, sdp, &err);
    if (!native_desc) {
        if (cb) cb(ctx, err.code, err.message.c_str());
        return;
    }
    auto obs = ::webrtc::make_ref_counted<BridgeSetLocalObserver>(snap.bridge, cb, ctx);
    snap.pc->SetLocalDescription(std::move(native_desc), std::move(obs));
}

void NativePc_SetRemoteDescription(RoccNativePc* pc,
                                   int sdp_type,
                                   const char* sdp,
                                   NativeCompletionFn cb,
                                   void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, static_cast<int>(ErrorCode::InvalidState), "PeerConnection is closed");
        return;
    }
    NativeStatus err;
    auto native_desc = CreateNativeSessionDescription(sdp_type, sdp, &err);
    if (!native_desc) {
        if (cb) cb(ctx, err.code, err.message.c_str());
        return;
    }
    auto obs = ::webrtc::make_ref_counted<BridgeSetRemoteObserver>(snap.bridge, cb, ctx);
    snap.pc->SetRemoteDescription(std::move(native_desc), std::move(obs));
}

int NativePc_AddIceCandidate(RoccNativePc* pc,
                             const char* mid,
                             int mline,
                             const char* cand,
                             char* err_buf,
                             size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    NativeStatus err;
    auto native_cand = CreateNativeIceCandidate(mid, mline, cand, &err);
    if (!native_cand) {
        WriteErr(err_buf, err_cap, err.message);
        return err.code;
    }
    if (!snap.pc->AddIceCandidate(native_cand.get())) {
        WriteErr(err_buf, err_cap, "libwebrtc AddIceCandidate returned false");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

namespace {

void ReleaseDataChannelResources(void* raw) {
    auto* handle = static_cast<RoccNativeDataChannel*>(raw);
    if (!handle) return;
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> dc;
    std::shared_ptr<NativeDcSharedState> state;
    uint64_t lid = 0;
    {
        std::lock_guard<std::mutex> lock(handle->mutex);
        dc = std::move(handle->dc);
        state = std::move(handle->state);
        lid = handle->listener_id;
        handle->listener_id = 0;
    }
    if (state && lid != 0) {
        state->UpsertListener(&lid, nullptr);
    }
}

::webrtc::scoped_refptr<::webrtc::DataChannelInterface> CopyDcRef(
    RoccNativeDataChannel* handle,
    std::shared_ptr<NativeDcSharedState>* out_state = nullptr) {
    if (!handle) return nullptr;
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (out_state) *out_state = handle->state;
    return handle->dc;
}

::webrtc::scoped_refptr<::webrtc::DataChannelInterface> FindActiveDcByLabelLocked(
    const NativeDcRegistry& reg,
    const char* label) {
    if (!label) return nullptr;
    for (auto it = reg.entries.rbegin(); it != reg.entries.rend(); ++it) {
        if (it->dc &&
            it->dc->state() != ::webrtc::DataChannelInterface::DataState::kClosed &&
            it->dc->label() == label) {
            return it->dc;
        }
    }
    return nullptr;
}

int MapNativeDcState(::webrtc::DataChannelInterface::DataState s) {
    switch (s) {
        case ::webrtc::DataChannelInterface::DataState::kConnecting:
            return 0;
        case ::webrtc::DataChannelInterface::DataState::kOpen:
            return 1;
        case ::webrtc::DataChannelInterface::DataState::kClosing:
            return 2;
        case ::webrtc::DataChannelInterface::DataState::kClosed:
            return 3;
    }
    return 3;
}

}  // namespace

int NativePc_RestartIce(RoccNativePc* pc, char* err_buf, size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    snap.pc->RestartIce();
    return 0;
}

int NativePc_SetConfiguration(RoccNativePc* pc,
                              const NativePcConfig* config,
                              char* err_buf,
                              size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!config) {
        WriteErr(err_buf, err_cap, "Configuration is null");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    NativeStatus val_err = ValidateNativePcConfig(*config);
    if (!val_err.ok()) {
        WriteErr(err_buf, err_cap, val_err.message);
        return val_err.code;
    }
    auto rtc_cfg = BuildNativeRtcConfig(*config);
    ConvertRtcConfigToChromium(rtc_cfg);
    ::webrtc::RTCError rtc_err = snap.pc->SetConfiguration(rtc_cfg);
    if (!rtc_err.ok()) {
        WriteErr(err_buf, err_cap, rtc_err.message());
        return FromNativeRtcErrorType(rtc_err.type());
    }
    return 0;
}

RoccNativeDataChannel* NativePc_OpenDataChannel(RoccNativePc* pc,
                                                const char* label,
                                                bool ordered,
                                                bool negotiated,
                                                int id,
                                                int max_retransmits,
                                                bool has_max_retransmits,
                                                int max_packet_life_time_ms,
                                                bool has_max_packet_life_time,
                                                const char* protocol,
                                                int* out_err_code,
                                                char* err_buf,
                                                size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    if (!label || label[0] == '\0') {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidArgument);
        WriteErr(err_buf, err_cap, "DataChannel label must not be empty");
        return nullptr;
    }
    ::webrtc::DataChannelInit init;
    init.ordered = ordered;
    init.negotiated = negotiated;
    if (id >= 0) {
        init.id = id;
    }
    if (has_max_retransmits) {
        init.maxRetransmits = max_retransmits;
    }
    if (has_max_packet_life_time) {
        init.maxRetransmitTime = max_packet_life_time_ms;
    }
    if (protocol && protocol[0] != '\0') {
        init.protocol = protocol;
    }
    auto dc_or_err = snap.pc->CreateDataChannelOrError(label, &init);
    if (!dc_or_err.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteErr(err_buf, err_cap, dc_or_err.error().message());
        return nullptr;
    }
    auto dc = dc_or_err.MoveValue();
    auto state = snap.bridge->AttachDataChannel(dc);
    if (!state) {
        dc->Close();
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    auto dcs = pc->dc_registry;
    if (dcs) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        if (dcs->closed || pc->closed.load(std::memory_order_acquire)) {
            dc->Close();
            if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
            WriteErr(err_buf, err_cap, "PeerConnection is closed");
            return nullptr;
        }
        dcs->entries.push_back(NativeDcRegistry::Entry{dc, state});
    }
    auto* handle = new RoccNativeDataChannel();
    handle->registry = pc->registry;
    handle->dc = std::move(dc);
    handle->state = std::move(state);
    if (handle->registry) {
        handle->registry->Register(handle, &ReleaseDataChannelResources);
    }
    return handle;
}

int NativePc_CreateDataChannelWithConfig(RoccNativePc* pc,
                                         const char* label,
                                         bool ordered,
                                         bool negotiated,
                                         int id,
                                         char* err_buf,
                                         size_t err_cap) {
    int err_code = 0;
    auto* handle = NativePc_OpenDataChannel(
        pc, label, ordered, negotiated, id, 0, false, 0, false, nullptr,
        &err_code, err_buf, err_cap);
    if (!handle) {
        return err_code != 0 ? err_code : static_cast<int>(ErrorCode::OperationFailed);
    }
    NativeDataChannel_Destroy(handle);
    return 0;
}

void NativePc_ForEachDataChannel(RoccNativePc* pc,
                                 void (*cb)(void* ctx, RoccNativeDataChannel*),
                                 void* ctx) {
    if (!cb || !pc) return;
    auto snap = LockNativePc(pc);
    if (!snap) return;
    std::vector<NativeDcRegistry::Entry> active;
    if (auto dcs = pc->dc_registry) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        for (const auto& e : dcs->entries) {
            if (e.dc && e.dc->state() != ::webrtc::DataChannelInterface::DataState::kClosed) {
                active.push_back(e);
            }
        }
    }
    for (auto& e : active) {
        auto* handle = new RoccNativeDataChannel();
        handle->registry = pc->registry;
        handle->dc = std::move(e.dc);
        handle->state = std::move(e.state);
        if (handle->registry) {
            handle->registry->Register(handle, &ReleaseDataChannelResources);
        }
        cb(ctx, handle);
    }
}

int NativePc_CloseDataChannel(RoccNativePc* pc,
                              const char* label,
                              char* err_buf,
                              size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!label) {
        WriteErr(err_buf, err_cap, "DataChannel label is null");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> dc;
    if (auto dcs = pc->dc_registry) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        dc = FindActiveDcByLabelLocked(*dcs, label);
    }
    if (!dc) {
        WriteErr(err_buf, err_cap, std::string("DataChannel not found: ") + label);
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    dc->Close();
    return 0;
}

int NativePc_SendData(RoccNativePc* pc,
                      const char* label,
                      const char* data,
                      size_t len,
                      bool binary,
                      char* err_buf,
                      size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!label) {
        WriteErr(err_buf, err_cap, "DataChannel label is null");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> dc;
    if (auto dcs = pc->dc_registry) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        dc = FindActiveDcByLabelLocked(*dcs, label);
    }
    if (!dc) {
        WriteErr(err_buf, err_cap, std::string("DataChannel not found: ") + label);
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::CopyOnWriteBuffer buf = (data && len > 0)
        ? ::webrtc::CopyOnWriteBuffer(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data), len))
        : ::webrtc::CopyOnWriteBuffer();
    if (!dc->Send(::webrtc::DataBuffer(std::move(buf), binary))) {
        WriteErr(err_buf, err_cap, "DataChannel Send failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

int64_t NativePc_DataChannelBufferedAmount(RoccNativePc* pc, const char* label) {
    auto snap = LockNativePc(pc);
    if (!snap || !label) {
        return -1;
    }
    ::webrtc::scoped_refptr<::webrtc::DataChannelInterface> dc;
    if (auto dcs = pc->dc_registry) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        dc = FindActiveDcByLabelLocked(*dcs, label);
    }
    return dc ? static_cast<int64_t>(dc->buffered_amount()) : -1;
}

::webrtc::PeerConnectionInterface* NativePc_Raw(RoccNativePc* pc) {
    return LockNativePc(pc).pc.get();
}

void NativePc_GetStatsSummary(RoccNativePc* pc, NativeStatsSummaryFn cb, void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, nullptr);
        return;
    }
    auto obs = ::webrtc::make_ref_counted<BridgeStatsSummaryObserver>(snap.bridge, cb, ctx);
    snap.pc->GetStats(obs.get());
}

void NativePc_GetDiagnostics(RoccNativePc* pc, NativeDiagnosticsFn cb, void* ctx) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        if (cb) cb(ctx, nullptr);
        return;
    }
    auto obs = ::webrtc::make_ref_counted<BridgeDiagnosticsObserver>(snap.bridge, cb, ctx);
    snap.pc->GetStats(obs.get());
}

void NativeDataChannel_Destroy(RoccNativeDataChannel* dc) {
    if (!dc) return;
    auto reg = dc->registry;
    if (reg) {
        reg->DestroyHandle(dc, &ReleaseDataChannelResources);
        return;
    }
    ReleaseDataChannelResources(dc);
    delete dc;
}

void NativeDataChannel_SetCallbacks(RoccNativeDataChannel* dc,
                                    const NativeDcCallbacks* callbacks) {
    std::shared_ptr<NativeDcSharedState> state;
    uint64_t lid = 0;
    if (dc) {
        std::lock_guard<std::mutex> lock(dc->mutex);
        if (dc->dc && dc->state) {
            state = dc->state;
            state->UpsertListener(&dc->listener_id, callbacks);
            return;
        }
        lid = dc->listener_id;
        dc->listener_id = 0;
        (void)lid;
    }
    if (callbacks && callbacks->release_user_data && callbacks->user_data) {
        callbacks->release_user_data(callbacks->user_data);
    }
}

void NativeDataChannel_Label(RoccNativeDataChannel* dc, NativeStringItemFn cb, void* ctx) {
    if (!cb) return;
    if (auto ref = CopyDcRef(dc)) {
        const std::string l = ref->label();
        cb(ctx, l.c_str());
    }
}

int NativeDataChannel_Id(RoccNativeDataChannel* dc) {
    auto ref = CopyDcRef(dc);
    return ref ? ref->id() : -1;
}

bool NativeDataChannel_Ordered(RoccNativeDataChannel* dc) {
    auto ref = CopyDcRef(dc);
    return ref ? ref->ordered() : true;
}

bool NativeDataChannel_Negotiated(RoccNativeDataChannel* dc) {
    auto ref = CopyDcRef(dc);
    return ref ? ref->negotiated() : false;
}

void NativeDataChannel_Protocol(RoccNativeDataChannel* dc, NativeStringItemFn cb, void* ctx) {
    if (!cb) return;
    if (auto ref = CopyDcRef(dc)) {
        const std::string p = ref->protocol();
        cb(ctx, p.c_str());
    }
}

int NativeDataChannel_State(RoccNativeDataChannel* dc) {
    auto ref = CopyDcRef(dc);
    return ref ? MapNativeDcState(ref->state()) : 3;
}

uint64_t NativeDataChannel_BufferedAmount(RoccNativeDataChannel* dc) {
    auto ref = CopyDcRef(dc);
    return ref ? ref->buffered_amount() : 0;
}

int NativeDataChannel_Send(RoccNativeDataChannel* dc,
                           const uint8_t* data,
                           size_t len,
                           bool binary,
                           char* err_buf,
                           size_t err_cap) {
    auto ref = CopyDcRef(dc);
    if (!ref) {
        WriteErr(err_buf, err_cap, "DataChannel is closed or null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    ::webrtc::CopyOnWriteBuffer buf = (data && len > 0)
        ? ::webrtc::CopyOnWriteBuffer(std::span<const uint8_t>(data, len))
        : ::webrtc::CopyOnWriteBuffer();
    if (!ref->Send(::webrtc::DataBuffer(std::move(buf), binary))) {
        WriteErr(err_buf, err_cap, "DataChannel Send failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

void NativeDataChannel_Close(RoccNativeDataChannel* dc) {
    if (auto ref = CopyDcRef(dc)) {
        ref->Close();
    }
}

}  // namespace rocc::webrtc::internal
