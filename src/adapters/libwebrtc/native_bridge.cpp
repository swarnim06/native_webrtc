#include "adapters/libwebrtc/native_bridge.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"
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
#include <map>
#include <memory>
#include <mutex>
#include <string>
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
        cb(ctx_, false, static_cast<int>(ErrorCode::OperationFailed), error.message(), 0, "");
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

        for (const ::webrtc::RTCStats& stats : *report) {
            if (stats.type() == ::webrtc::RTCOutboundRtpStreamStats::kType) {
                const auto& s = stats.cast_to<::webrtc::RTCOutboundRtpStreamStats>();
                if (s.kind.has_value() && *s.kind == "video") {
                    if (s.bytes_sent) summary.bytes_sent = *s.bytes_sent;
                    if (s.frames_encoded) summary.frames_encoded = *s.frames_encoded;
                    if (s.frames_per_second) summary.frames_per_second = *s.frames_per_second;
                    if (s.frame_width) summary.frame_width = *s.frame_width;
                    if (s.frame_height) summary.frame_height = *s.frame_height;
                    if (s.quality_limitation_reason) qlr = *s.quality_limitation_reason;
                    if (s.encoder_implementation) impl = *s.encoder_implementation;
                    if (s.power_efficient_encoder) {
                        summary.is_hardware_encoder = *s.power_efficient_encoder;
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
        cb(ctx_, error.ok() ? 0 : static_cast<int>(ErrorCode::OperationFailed),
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
        cb(ctx_, error.ok() ? 0 : static_cast<int>(ErrorCode::OperationFailed),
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
    f->log_fn = log_fn;
    f->log_ctx = log_ctx;

    f->adm = enable_audio ? CreateSdkAudioDeviceModule() : nullptr;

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
        video_dec = CreateWinVideoDecoderFactory();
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

void NativeFactory_Destroy(RoccNativeFactory* f) {
    if (!f) return;
    if (f->registry) {
        f->registry->ReleaseAllBeforeThreadShutdown();
    }
    f->factory = nullptr;
#ifdef __APPLE__
    DestroyMacPeerConnectionFactory(f);
    f->worker_thread_raw = nullptr;
#else
    if (f->adm) {
        if (f->worker_thread) {
            f->worker_thread->BlockingCall([&] { (void)f->adm->Terminate(); });
        } else {
            (void)f->adm->Terminate();
        }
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
    std::weak_ptr<NativeDcRegistry> weak_dcs = native_pc->dc_registry;
    native_pc->bridge->SetDataChannelRegistrar(
        [weak_dcs = std::move(weak_dcs)](
            const ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>& dc) {
            auto dcs = weak_dcs.lock();
            if (!dc || !dcs) return;
            std::lock_guard<std::mutex> lock(dcs->mutex);
            if (!dcs->closed) {
                dcs->dcs[dc->label()] = dc;
            }
        });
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
        dcs->dcs.clear();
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

int NativePc_RestartIce(RoccNativePc* pc, char* err_buf, size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    snap.pc->RestartIce();
    return 0;
}

int NativePc_CreateDataChannelWithConfig(RoccNativePc* pc,
                                         const char* label,
                                         bool ordered,
                                         bool negotiated,
                                         int id,
                                         char* err_buf,
                                         size_t err_cap) {
    auto snap = LockNativePc(pc);
    if (!snap) {
        WriteErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!label || label[0] == '\0') {
        WriteErr(err_buf, err_cap, "DataChannel label must not be empty");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::DataChannelInit init;
    init.ordered = ordered;
    init.negotiated = negotiated;
    if (id >= 0) {
        init.id = id;
    }
    auto dc_or_err = snap.pc->CreateDataChannelOrError(label, &init);
    if (!dc_or_err.ok()) {
        WriteErr(err_buf, err_cap, dc_or_err.error().message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    auto dc = dc_or_err.MoveValue();
    snap.bridge->AttachDataChannel(dc);
    auto dcs = pc->dc_registry;
    if (dcs) {
        std::lock_guard<std::mutex> lock(dcs->mutex);
        if (dcs->closed || pc->closed.load(std::memory_order_acquire)) {
            dc->Close();
            WriteErr(err_buf, err_cap, "PeerConnection is closed");
            return static_cast<int>(ErrorCode::InvalidState);
        }
        dcs->dcs[label] = std::move(dc);
    }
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
        auto it = dcs->dcs.find(label);
        if (it != dcs->dcs.end()) dc = it->second;
    }
    if (!dc) {
        WriteErr(err_buf, err_cap, std::string("DataChannel not found: ") + label);
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::CopyOnWriteBuffer buf(data ? reinterpret_cast<const uint8_t*>(data) : nullptr, len);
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
        auto it = dcs->dcs.find(label);
        if (it != dcs->dcs.end()) dc = it->second;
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

}  // namespace rocc::webrtc::internal
