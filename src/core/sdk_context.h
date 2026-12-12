#pragma once

#include "adapters/libwebrtc/native_bridge.h"
#include "common/logger.h"
#include "rocc/webrtc/media/audio_device.h"
#include "rocc/webrtc/media/audio_source.h"
#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/video_source.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/peer_connection.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "rocc/webrtc/peer/peer_connection_observer.h"
#include "rocc/webrtc/webrtc_config.h"
#include "rocc/webrtc/webrtc_error.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rocc::webrtc::internal {

class SdkContext {
public:
    explicit SdkContext(WebRtcClientConfig config);
    ~SdkContext();

    SdkContext(const SdkContext&) = delete;
    SdkContext& operator=(const SdkContext&) = delete;

    [[nodiscard]] Error Initialize();
    void Shutdown();

    [[nodiscard]] Result<std::shared_ptr<PeerConnection>> CreatePeerConnection(
        const PeerConnectionConfig& config,
        std::shared_ptr<PeerConnectionObserver> observer);

    [[nodiscard]] Result<std::shared_ptr<VideoSource>> CreateVideoSource(
        const VideoSourceConfig& config);
    [[nodiscard]] Result<std::shared_ptr<VideoTrack>> CreateVideoTrack(
        const std::string& track_id,
        const std::shared_ptr<VideoSource>& source);
    [[nodiscard]] Result<std::shared_ptr<AudioSource>> CreateAudioSource(
        const AudioSourceConfig& config);
    [[nodiscard]] Result<std::shared_ptr<AudioTrack>> CreateAudioTrack(
        const std::string& track_id,
        const std::shared_ptr<AudioSource>& source);

    [[nodiscard]] Result<std::vector<AudioDeviceInfo>> GetAudioDevices(AudioDeviceKind kind) const;
    [[nodiscard]] Error SetAudioInputDevice(const std::string& device_id_or_index);
    [[nodiscard]] Error SetAudioOutputDevice(const std::string& device_id_or_index);
    [[nodiscard]] Error SetUseExternalAudioInput(bool external_only);

    [[nodiscard]] bool IsInitialized() const noexcept;
    [[nodiscard]] size_t ActivePeerConnectionCount() const noexcept;
    [[nodiscard]] ::webrtc::PeerConnectionFactoryInterface* NativeFactoryHandle() const noexcept;

private:
    WebRtcClientConfig config_;
    std::shared_ptr<SdkLogger> logger_;

    mutable std::mutex lifecycle_mutex_;
    RoccNativeFactory* native_factory_{nullptr};

    mutable std::mutex peers_mutex_;
    std::vector<std::weak_ptr<PeerConnection>> peers_;
};

}  // namespace rocc::webrtc::internal
