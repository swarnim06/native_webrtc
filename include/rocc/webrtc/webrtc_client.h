#pragma once

/**
 * @file webrtc_client.h
 * @brief Top-level SDK entry point managing shared WebRTC threads, factory, and PeerConnections.
 */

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
#include "rocc/webrtc/webrtc_export.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace webrtc {
class PeerConnectionFactoryInterface;
}  // namespace webrtc

namespace rocc::webrtc {

/**
 * @brief Owns the libwebrtc PeerConnectionFactory and internal execution threads.
 *
 * Typical lifecycle:
 *   auto client = WebRtcClient::Create(config);
 *   auto err = client->Initialize();
 *   auto pc = client->CreatePeerConnection(pc_cfg, observer);
 *   ...
 *   client->Shutdown();
 */
class ROCC_WEBRTC_API WebRtcClient {
public:
    class Impl;

    ~WebRtcClient();

    WebRtcClient(const WebRtcClient&) = delete;
    WebRtcClient& operator=(const WebRtcClient&) = delete;
    WebRtcClient(WebRtcClient&&) = delete;
    WebRtcClient& operator=(WebRtcClient&&) = delete;

    [[nodiscard]] static std::unique_ptr<WebRtcClient> Create(const WebRtcClientConfig& config = {});

    [[nodiscard]] Error Initialize();
    void Shutdown();

    [[nodiscard]] Result<std::shared_ptr<PeerConnection>> CreatePeerConnection(
        const PeerConnectionConfig& config,
        std::shared_ptr<PeerConnectionObserver> observer = nullptr);

    [[nodiscard]] Result<std::shared_ptr<VideoSource>> CreateVideoSource(
        const VideoSourceConfig& config = {});
    [[nodiscard]] Result<std::shared_ptr<VideoTrack>> CreateVideoTrack(
        const std::string& track_id,
        const std::shared_ptr<VideoSource>& source);

    [[nodiscard]] Result<std::shared_ptr<AudioSource>> CreateAudioSource(
        const AudioSourceConfig& config = {});
    [[nodiscard]] Result<std::shared_ptr<AudioTrack>> CreateAudioTrack(
        const std::string& track_id,
        const std::shared_ptr<AudioSource>& source = nullptr);

    [[nodiscard]] Result<std::vector<AudioDeviceInfo>> GetAudioInputDevices() const;
    [[nodiscard]] Result<std::vector<AudioDeviceInfo>> GetAudioOutputDevices() const;
    [[nodiscard]] Error SetAudioInputDevice(const std::string& device_id_or_index);
    [[nodiscard]] Error SetAudioOutputDevice(const std::string& device_id_or_index);
    [[nodiscard]] Error SetUseExternalAudioInput(bool external_only);

    [[nodiscard]] bool IsInitialized() const noexcept;
    [[nodiscard]] size_t ActivePeerConnectionCount() const noexcept;

    [[nodiscard]] ::webrtc::PeerConnectionFactoryInterface* NativeFactoryHandle() const noexcept;

private:
    explicit WebRtcClient(const WebRtcClientConfig& config);

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

}  // namespace rocc::webrtc
