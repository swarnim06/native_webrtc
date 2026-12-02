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
