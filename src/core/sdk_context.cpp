#include "core/sdk_context.h"
#include "media/media_internal.h"

#include <algorithm>
#include <utility>

namespace rocc::webrtc {
Result<std::shared_ptr<PeerConnection>> CreatePeerConnectionInstance(
    internal::RoccNativeFactory* factory,
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer);
}  // namespace rocc::webrtc

namespace rocc::webrtc::internal {
namespace {

void ForwardNativeLog(void* ctx, int level, const char* msg) {
    auto* logger = static_cast<SdkLogger*>(ctx);
    if (logger && msg) {
        logger->Log(static_cast<LogLevel>(level), msg);
    }
}

}  // namespace

SdkContext::SdkContext(WebRtcClientConfig config)
    : config_(std::move(config)),
      logger_(std::make_shared<SdkLogger>(config_.log)) {}

SdkContext::~SdkContext() {
    Shutdown();
}

Error SdkContext::Initialize() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (native_factory_) {
        return Error::Make(ErrorCode::AlreadyInitialized, "WebRtcClient already initialized");
    }

    char err_buf[512] = {0};
    native_factory_ = NativeFactory_Create(
        config_.enable_audio,
        config_.enable_video,
        config_.prefer_hardware_codecs,
        &ForwardNativeLog,
        logger_.get(),
        err_buf,
        sizeof(err_buf));

    if (!native_factory_) {
        return Error::Make(ErrorCode::InternalError, err_buf);
    }
    return Error::Ok();
}

void SdkContext::Shutdown() {
    std::vector<std::shared_ptr<PeerConnection>> active_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& wp : peers_) {
            if (auto sp = wp.lock()) {
                active_peers.push_back(std::move(sp));
            }
        }
        peers_.clear();
    }

    for (const auto& pc : active_peers) {
        if (pc) pc->Close();
    }
    active_peers.clear();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (native_factory_) {
        NativeFactory_Destroy(native_factory_);
        native_factory_ = nullptr;
    }
}

Result<std::shared_ptr<PeerConnection>> SdkContext::CreatePeerConnection(
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::shared_ptr<PeerConnection>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before CreatePeerConnection");
    }

    auto pc_res = CreatePeerConnectionInstance(native_factory_, config, std::move(observer));
    if (!pc_res.ok()) {
        return pc_res;
    }

    auto pc = pc_res.value();
    {
        std::lock_guard<std::mutex> peers_lock(peers_mutex_);
        peers_.erase(
            std::remove_if(peers_.begin(), peers_.end(), [](const std::weak_ptr<PeerConnection>& w) {
                auto s = w.lock();
                return !s || s->IsClosed();
            }),
            peers_.end());
        peers_.push_back(pc);
    }
    return Result<std::shared_ptr<PeerConnection>>::Ok(std::move(pc));
}

Result<std::shared_ptr<VideoSource>> SdkContext::CreateVideoSource(
    const VideoSourceConfig& config) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::shared_ptr<VideoSource>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before CreateVideoSource");
    }
    return CreateVideoSourceInstance(config);
}

Result<std::shared_ptr<VideoTrack>> SdkContext::CreateVideoTrack(
    const std::string& track_id,
    const std::shared_ptr<VideoSource>& source) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::shared_ptr<VideoTrack>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before CreateVideoTrack");
    }
    return CreateVideoTrackInstance(native_factory_, track_id, source);
}

Result<std::shared_ptr<AudioSource>> SdkContext::CreateAudioSource(
    const AudioSourceConfig& config) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::shared_ptr<AudioSource>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before CreateAudioSource");
    }
    return CreateAudioSourceInstance(native_factory_, config);
}

Result<std::shared_ptr<AudioTrack>> SdkContext::CreateAudioTrack(
    const std::string& track_id,
    const std::shared_ptr<AudioSource>& source) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::shared_ptr<AudioTrack>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before CreateAudioTrack");
    }
    return CreateAudioTrackInstance(native_factory_, track_id, source);
}

Result<std::vector<AudioDeviceInfo>> SdkContext::GetAudioDevices(AudioDeviceKind kind) const {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Result<std::vector<AudioDeviceInfo>>::Err(
            ErrorCode::NotInitialized,
            "WebRtcClient must be initialized before querying audio devices");
    }

    std::vector<AudioDeviceInfo> out;
    auto cb = [](void* ctx, const NativeAudioDeviceItem* item) {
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
    const int code = NativeFactory_ListAudioDevices(
        native_factory_,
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

Error SdkContext::SetAudioInputDevice(const std::string& device_id_or_index) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Error::Make(ErrorCode::NotInitialized,
                           "WebRtcClient must be initialized before selecting an audio input device");
    }
    char err_buf[512] = {0};
    const int code = NativeFactory_SetAudioInputDevice(
        native_factory_, device_id_or_index.c_str(), err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error SdkContext::SetAudioOutputDevice(const std::string& device_id_or_index) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Error::Make(ErrorCode::NotInitialized,
                           "WebRtcClient must be initialized before selecting an audio output device");
    }
    char err_buf[512] = {0};
    const int code = NativeFactory_SetAudioOutputDevice(
        native_factory_, device_id_or_index.c_str(), err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

Error SdkContext::SetUseExternalAudioInput(bool external_only) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!native_factory_) {
        return Error::Make(ErrorCode::NotInitialized,
                           "WebRtcClient must be initialized before changing audio input mode");
    }
    char err_buf[512] = {0};
    const int code = NativeFactory_SetExternalAudioInput(
        native_factory_, external_only, err_buf, sizeof(err_buf));
    return code == 0 ? Error::Ok() : Error::Make(static_cast<ErrorCode>(code), err_buf);
}

bool SdkContext::IsInitialized() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return native_factory_ != nullptr;
}

size_t SdkContext::ActivePeerConnectionCount() const noexcept {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    size_t count = 0;
    for (const auto& wp : peers_) {
        if (auto sp = wp.lock()) {
            if (!sp->IsClosed()) ++count;
        }
    }
    return count;
}

::webrtc::PeerConnectionFactoryInterface* SdkContext::NativeFactoryHandle() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return NativeFactory_Raw(native_factory_);
}

}  // namespace rocc::webrtc::internal
