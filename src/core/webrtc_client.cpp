#include "rocc/webrtc/webrtc_client.h"
#include "core/sdk_context.h"

#include <utility>

namespace rocc::webrtc {

class WebRtcClient::Impl {
public:
    explicit Impl(const WebRtcClientConfig& config) : context(config) {}
    internal::SdkContext context;
};

std::unique_ptr<WebRtcClient> WebRtcClient::Create(const WebRtcClientConfig& config) {
    return std::unique_ptr<WebRtcClient>(new WebRtcClient(config));
}

WebRtcClient::WebRtcClient(const WebRtcClientConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

WebRtcClient::~WebRtcClient() = default;

Error WebRtcClient::Initialize() {
    return impl_->context.Initialize();
}

void WebRtcClient::Shutdown() {
    impl_->context.Shutdown();
}

Result<std::shared_ptr<PeerConnection>> WebRtcClient::CreatePeerConnection(
    const PeerConnectionConfig& config,
    std::shared_ptr<PeerConnectionObserver> observer) {
    return impl_->context.CreatePeerConnection(config, std::move(observer));
}

Result<std::shared_ptr<VideoSource>> WebRtcClient::CreateVideoSource(
    const VideoSourceConfig& config) {
    return impl_->context.CreateVideoSource(config);
}

Result<std::shared_ptr<VideoTrack>> WebRtcClient::CreateVideoTrack(
    const std::string& track_id,
    const std::shared_ptr<VideoSource>& source) {
    return impl_->context.CreateVideoTrack(track_id, source);
}

Result<std::shared_ptr<AudioSource>> WebRtcClient::CreateAudioSource(
    const AudioSourceConfig& config) {
    return impl_->context.CreateAudioSource(config);
}

Result<std::shared_ptr<AudioTrack>> WebRtcClient::CreateAudioTrack(
    const std::string& track_id,
    const std::shared_ptr<AudioSource>& source) {
    return impl_->context.CreateAudioTrack(track_id, source);
}

Result<std::vector<AudioDeviceInfo>> WebRtcClient::GetAudioInputDevices() const {
    return impl_->context.GetAudioDevices(AudioDeviceKind::Microphone);
}

Result<std::vector<AudioDeviceInfo>> WebRtcClient::GetAudioOutputDevices() const {
    return impl_->context.GetAudioDevices(AudioDeviceKind::Speaker);
}

Error WebRtcClient::SetAudioInputDevice(const std::string& device_id_or_index) {
    return impl_->context.SetAudioInputDevice(device_id_or_index);
}

Error WebRtcClient::SetAudioOutputDevice(const std::string& device_id_or_index) {
    return impl_->context.SetAudioOutputDevice(device_id_or_index);
}

Error WebRtcClient::SetUseExternalAudioInput(bool external_only) {
    return impl_->context.SetUseExternalAudioInput(external_only);
}

bool WebRtcClient::IsInitialized() const noexcept {
    return impl_->context.IsInitialized();
}

size_t WebRtcClient::ActivePeerConnectionCount() const noexcept {
    return impl_->context.ActivePeerConnectionCount();
}

::webrtc::PeerConnectionFactoryInterface* WebRtcClient::NativeFactoryHandle() const noexcept {
    return impl_->context.NativeFactoryHandle();
}

}  // namespace rocc::webrtc
