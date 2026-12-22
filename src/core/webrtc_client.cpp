#include "rocc/webrtc/webrtc_client.h"
#include "adapters/libwebrtc/native_bridge.h"
#include "common/logger.h"
#include "core/native_access_internal.h"
#include "media/media_internal.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>

namespace rocc::webrtc {

Result<std::shared_ptr<PeerConnection>> CreatePeerConnectionInstance(
    internal::RoccNativeFactory* factory,
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer);

namespace {

void ForwardNativeLog(void* ctx, int level, const char* msg) {
    auto* logger = static_cast<internal::SdkLogger*>(ctx);
    if (logger && msg) {
        logger->Log(static_cast<LogLevel>(level), msg);
    }
}

}  // namespace

class WebRtcClient::Impl {
public:
    explicit Impl(WebRtcClientConfig cfg)
        : config(std::move(cfg)),
          logger(std::make_shared<internal::SdkLogger>(config.log)) {}

    ~Impl() { Shutdown(); }

    Error Initialize() {
        std::unique_lock<std::mutex> lock(lifecycle_mutex);
        lifecycle_cv.wait(lock, [this] { return !transitioning; });
        if (native_factory) {
            return Error::Make(ErrorCode::AlreadyInitialized, "WebRtcClient already initialized");
        }
        shutting_down.store(false, std::memory_order_release);
        transitioning = true;
        lock.unlock();

        char err_buf[512] = {0};
        auto* created = internal::NativeFactory_Create(
            config.enable_audio,
            config.enable_video,
            config.prefer_hardware_codecs,
            &ForwardNativeLog,
            logger.get(),
            err_buf,
            sizeof(err_buf));

        lock.lock();
        native_factory = created;
        transitioning = false;
        lifecycle_cv.notify_all();
        if (!native_factory) {
            return Error::Make(ErrorCode::InternalError, err_buf);
        }
        return Error::Ok();
    }

    Error TryShutdown() {
        std::vector<std::shared_ptr<PeerConnection>> active_peers;
        internal::RoccNativeFactory* factory_to_destroy = nullptr;
        {
            std::unique_lock<std::mutex> lock(lifecycle_mutex);
            if (internal::NativeFactory_IsOnLibWebRtcThread(native_factory) ||
                internal::NativeFactory_IsOnLibWebRtcThread(shutting_down_factory)) {
                const char* msg =
                    "Shutdown() called from a libwebrtc thread; refusing to avoid deadlock";
                if (logger) {
                    logger->Log(LogLevel::Error, msg);
                }
                return Error::Make(ErrorCode::InvalidState, msg);
            }
            lifecycle_cv.wait(lock, [this] { return !transitioning; });
            shutting_down.store(true, std::memory_order_release);
            factory_to_destroy = native_factory;
            native_factory = nullptr;
            shutting_down_factory = factory_to_destroy;
            {
                std::lock_guard<std::mutex> peers_lock(peers_mutex);
                for (const auto& wp : peers) {
                    if (auto sp = wp.lock()) {
                        active_peers.push_back(std::move(sp));
                    }
                }
                peers.clear();
            }
            if (!factory_to_destroy && active_peers.empty()) {
                shutting_down_factory = nullptr;
                return Error::Ok();
            }
            transitioning = true;
        }

        // Release lifecycle_mutex before closing PeerConnections or joining libwebrtc threads
        // so re-entrant observer callbacks calling IsInitialized()/Create* do not deadlock.
        for (const auto& pc : active_peers) {
            if (pc) pc->Close();
        }
        active_peers.clear();

        if (factory_to_destroy) {
            internal::NativeFactory_Destroy(factory_to_destroy);
        }

        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex);
            shutting_down_factory = nullptr;
            transitioning = false;
        }
        lifecycle_cv.notify_all();
        return Error::Ok();
    }

    void Shutdown() {
        (void)TryShutdown();
    }

    Result<std::shared_ptr<PeerConnection>> CreatePeerConnection(
        const PeerConnectionConfig& pc_config,
        std::shared_ptr<PeerConnectionObserver> observer) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::shared_ptr<PeerConnection>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before CreatePeerConnection");
        }

        auto pc_res = CreatePeerConnectionInstance(native_factory, pc_config, std::move(observer));
        if (!pc_res.ok()) {
            return pc_res;
        }

        auto pc = pc_res.value();
        {
            std::lock_guard<std::mutex> peers_lock(peers_mutex);
            peers.erase(
                std::remove_if(peers.begin(), peers.end(), [](const std::weak_ptr<PeerConnection>& w) {
                    auto s = w.lock();
                    return !s || s->IsClosed();
                }),
                peers.end());
            peers.push_back(pc);
        }
        return Result<std::shared_ptr<PeerConnection>>::Ok(std::move(pc));
    }

    Result<std::shared_ptr<VideoSource>> CreateVideoSource(const VideoSourceConfig& src_cfg) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::shared_ptr<VideoSource>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before CreateVideoSource");
        }
        return internal::CreateVideoSourceInstance(native_factory, src_cfg);
    }

    Result<std::shared_ptr<VideoTrack>> CreateVideoTrack(
        const std::string& track_id,
        const std::shared_ptr<VideoSource>& source) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::shared_ptr<VideoTrack>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before CreateVideoTrack");
        }
        return internal::CreateVideoTrackInstance(native_factory, track_id, source);
    }

    Result<std::shared_ptr<AudioSource>> CreateAudioSource(const AudioSourceConfig& src_cfg) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::shared_ptr<AudioSource>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before CreateAudioSource");
        }
        return internal::CreateAudioSourceInstance(native_factory, src_cfg);
    }

    Result<std::shared_ptr<AudioTrack>> CreateAudioTrack(
        const std::string& track_id,
        const std::shared_ptr<AudioSource>& source) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::shared_ptr<AudioTrack>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before CreateAudioTrack");
        }
        return internal::CreateAudioTrackInstance(native_factory, track_id, source);
    }

    Result<std::vector<AudioDeviceInfo>> GetAudioDevices(AudioDeviceKind kind) const {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::vector<AudioDeviceInfo>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before querying audio devices");
        }

        std::vector<AudioDeviceInfo> out;
        auto cb = [](void* ctx, const internal::NativeAudioDeviceItem* item) {
            if (!ctx || !item) return;
            auto* list = static_cast<std::vector<AudioDeviceInfo>*>(ctx);
            AudioDeviceInfo info;
            info.kind = (item->kind == 1) ? AudioDeviceKind::Speaker : AudioDeviceKind::Microphone;
            info.index = item->index;
            info.id = item->id ? item->id : "";
            info.name = item->name ? item->name : "";
            info.is_default = item->is_default;
            list->push_back(std::move(info));
        };

        char err_buf[512] = {0};
        const int code = internal::NativeFactory_ListAudioDevices(
            native_factory,
            kind == AudioDeviceKind::Speaker ? 1 : 0,
            cb,
            &out,
            err_buf,
            sizeof(err_buf));
        if (code != 0) {
            return Result<std::vector<AudioDeviceInfo>>::Err(
                static_cast<ErrorCode>(code),
                err_buf[0] != '\0' ? err_buf : "Failed to list audio devices");
        }
        return Result<std::vector<AudioDeviceInfo>>::Ok(std::move(out));
    }

    Error SetAudioInputDevice(const std::string& device_id_or_index) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Error::Make(ErrorCode::NotInitialized,
                               "WebRtcClient must be initialized before selecting an audio input device");
        }
        char err_buf[512] = {0};
        const int code = internal::NativeFactory_SetAudioInputDevice(
            native_factory, device_id_or_index.c_str(), err_buf, sizeof(err_buf));
        return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
    }

    Error SetAudioOutputDevice(const std::string& device_id_or_index) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Error::Make(ErrorCode::NotInitialized,
                               "WebRtcClient must be initialized before selecting an audio output device");
        }
        char err_buf[512] = {0};
        const int code = internal::NativeFactory_SetAudioOutputDevice(
            native_factory, device_id_or_index.c_str(), err_buf, sizeof(err_buf));
        return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
    }

    Error SetUseExternalAudioInput(bool external_only) {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Error::Make(ErrorCode::NotInitialized,
                               "WebRtcClient must be initialized before changing audio input mode");
        }
        char err_buf[512] = {0};
        const int code = internal::NativeFactory_SetExternalAudioInput(
            native_factory, external_only, err_buf, sizeof(err_buf));
        return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
    }

    Result<std::vector<RtpCodecCapabilityInfo>> GetRtpCapabilities(bool sender, MediaKind kind) const {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<std::vector<RtpCodecCapabilityInfo>>::Err(
                ErrorCode::NotInitialized,
                "WebRtcClient must be initialized before querying RTP capabilities");
        }
        std::vector<RtpCodecCapabilityInfo> out;
        auto collect = [](void* ctx,
                          const char* name,
                          const char* mime_type,
                          int clock_rate,
                          int channels,
                          const char* fmtp) {
            auto* list = static_cast<std::vector<RtpCodecCapabilityInfo>*>(ctx);
            RtpCodecCapabilityInfo info;
            info.name = name ? name : "";
            info.mime_type = mime_type ? mime_type : "";
            info.clock_rate = clock_rate;
            info.channels = channels;
            info.sdp_fmtp_line = fmtp ? fmtp : "";
            list->push_back(std::move(info));
        };
        char err_buf[512] = {0};
        const int code = internal::NativeFactory_GetRtpCapabilities(
            native_factory, sender, static_cast<int>(kind), collect, &out, err_buf, sizeof(err_buf));
        if (code != 0) {
            return Result<std::vector<RtpCodecCapabilityInfo>>::Err(
                static_cast<ErrorCode>(code),
                err_buf[0] != '\0' ? err_buf : "Failed to query RTP capabilities");
        }
        return Result<std::vector<RtpCodecCapabilityInfo>>::Ok(std::move(out));
    }

    Result<HardwareCodecSupport> GetHardwareCodecSupport() const {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        if (!native_factory || shutting_down.load(std::memory_order_acquire)) {
            return Result<HardwareCodecSupport>::Err(
                ErrorCode::NotInitialized, "WebRtcClient is not initialized");
        }
        HardwareCodecSupport out{};
        auto assign_adapter = [](void* ctx, const char* str) {
            if (ctx && str) {
                *static_cast<std::string*>(ctx) = str;
            }
        };
        char err_buf[512] = {0};
        const int code = internal::NativeFactory_GetHardwareCodecSupport(
            native_factory,
            &out.h264_hw_encode,
            &out.h264_hw_decode,
            &out.h265_hw_encode,
            &out.h265_hw_decode,
            &out.av1_hw_encode,
            &out.av1_hw_decode,
            assign_adapter,
            &out.adapter_name,
            err_buf,
            sizeof(err_buf));
        if (code != 0) {
            return Result<HardwareCodecSupport>::Err(
                static_cast<ErrorCode>(code),
                err_buf[0] != '\0' ? err_buf : "Failed to query hardware codec support");
        }
        return Result<HardwareCodecSupport>::Ok(std::move(out));
    }

    bool IsInitialized() const noexcept {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        return native_factory != nullptr && !shutting_down.load(std::memory_order_acquire);
    }

    size_t ActivePeerConnectionCount() const noexcept {
        std::lock_guard<std::mutex> lock(peers_mutex);
        size_t count = 0;
        for (const auto& wp : peers) {
            if (auto sp = wp.lock()) {
                if (!sp->IsClosed()) ++count;
            }
        }
        return count;
    }

    ::webrtc::PeerConnectionFactoryInterface* NativeFactoryHandle() const noexcept {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        return internal::NativeFactory_Raw(native_factory);
    }

    WebRtcClientConfig config;
    std::shared_ptr<internal::SdkLogger> logger;
    mutable std::mutex lifecycle_mutex;
    std::condition_variable lifecycle_cv;
    bool transitioning{false};
    std::atomic<bool> shutting_down{false};
    internal::RoccNativeFactory* native_factory{nullptr};
    internal::RoccNativeFactory* shutting_down_factory{nullptr};
    mutable std::mutex peers_mutex;
    std::vector<std::weak_ptr<PeerConnection>> peers;
};

std::unique_ptr<WebRtcClient> WebRtcClient::Create(const WebRtcClientConfig& config) {
    return std::unique_ptr<WebRtcClient>(new WebRtcClient(config));
}

WebRtcClient::WebRtcClient(const WebRtcClientConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

WebRtcClient::~WebRtcClient() = default;

Error WebRtcClient::Initialize() {
    return impl_->Initialize();
}

Error WebRtcClient::TryShutdown() {
    return impl_->TryShutdown();
}

void WebRtcClient::Shutdown() {
    impl_->Shutdown();
}

Result<std::shared_ptr<PeerConnection>> WebRtcClient::CreatePeerConnection(
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer) {
    return impl_->CreatePeerConnection(config, std::move(observer));
}

Result<std::shared_ptr<VideoSource>> WebRtcClient::CreateVideoSource(
    const VideoSourceConfig& config) {
    return impl_->CreateVideoSource(config);
}

Result<std::shared_ptr<VideoTrack>> WebRtcClient::CreateVideoTrack(
    const std::string& track_id,
    const std::shared_ptr<VideoSource>& source) {
    return impl_->CreateVideoTrack(track_id, source);
}

Result<std::shared_ptr<AudioSource>> WebRtcClient::CreateAudioSource(
    const AudioSourceConfig& config) {
    return impl_->CreateAudioSource(config);
}

Result<std::shared_ptr<AudioTrack>> WebRtcClient::CreateAudioTrack(
    const std::string& track_id,
    const std::shared_ptr<AudioSource>& source) {
    return impl_->CreateAudioTrack(track_id, source);
}

Result<std::vector<AudioDeviceInfo>> WebRtcClient::GetAudioInputDevices() const {
    return impl_->GetAudioDevices(AudioDeviceKind::Microphone);
}

Result<std::vector<AudioDeviceInfo>> WebRtcClient::GetAudioOutputDevices() const {
    return impl_->GetAudioDevices(AudioDeviceKind::Speaker);
}

Error WebRtcClient::SetAudioInputDevice(const std::string& device_id_or_index) {
    return impl_->SetAudioInputDevice(device_id_or_index);
}

Error WebRtcClient::SetAudioOutputDevice(const std::string& device_id_or_index) {
    return impl_->SetAudioOutputDevice(device_id_or_index);
}

Error WebRtcClient::SetUseExternalAudioInput(bool external_only) {
    return impl_->SetUseExternalAudioInput(external_only);
}

Result<std::vector<RtpCodecCapabilityInfo>> WebRtcClient::GetSenderCapabilities(
    MediaKind kind) const {
    return impl_->GetRtpCapabilities(true, kind);
}

Result<std::vector<RtpCodecCapabilityInfo>> WebRtcClient::GetReceiverCapabilities(
    MediaKind kind) const {
    return impl_->GetRtpCapabilities(false, kind);
}

Result<HardwareCodecSupport> WebRtcClient::GetHardwareCodecSupport() const {
    return impl_->GetHardwareCodecSupport();
}

bool WebRtcClient::IsInitialized() const noexcept {
    return impl_->IsInitialized();
}

size_t WebRtcClient::ActivePeerConnectionCount() const noexcept {
    return impl_->ActivePeerConnectionCount();
}

namespace internal {
::webrtc::PeerConnectionFactoryInterface* NativeHandleAccess::RawFactory(
    const WebRtcClient& client) noexcept {
    return client.impl_ ? client.impl_->NativeFactoryHandle() : nullptr;
}
}  // namespace internal

}  // namespace rocc::webrtc
