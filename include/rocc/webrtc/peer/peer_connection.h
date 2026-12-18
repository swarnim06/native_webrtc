#pragma once

/**
 * @file peer_connection.h
 * @brief RAII PImpl wrapper over a single RTCPeerConnection session.
 */

#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/peer/data_channel.h"
#include "rocc/webrtc/peer/peer_connection_config.h"
#include "rocc/webrtc/peer/peer_connection_observer.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/signaling/ice_candidate.h"
#include "rocc/webrtc/signaling/session_description.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"
#include "rocc/webrtc/webrtc_types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rocc::webrtc {

namespace internal {
struct NativeHandleAccess;
}  // namespace internal

enum class IceCandidateType {
    Unknown,
    Host,
    ServerReflexive,
    PeerReflexive,
    Relay
};

struct OutboundVideoTrackStats {
    std::string track_id;
    std::string mid;
    uint32_t ssrc{0};
    uint64_t bytes_sent{0};
    uint64_t packets_sent{0};
    uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    std::string encoder_implementation;
    bool is_hardware_encoder{false};
    std::string codec_name;
    std::string quality_limitation_reason;
    uint64_t packets_lost{0};
    double target_bitrate_bps{0.0};
    // Cumulative libwebrtc RTCStats time in seconds for all encoded frames.
    double total_encode_time_sec{0.0};
};

struct InboundVideoTrackStats {
    std::string track_id;
    std::string mid;
    uint32_t ssrc{0};
    uint64_t bytes_received{0};
    uint64_t packets_received{0};
    uint64_t packets_lost{0};
    uint32_t frames_decoded{0};
    uint32_t frames_dropped{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    double jitter_ms{0.0};
    uint32_t freeze_count{0};
    double total_freezes_duration_sec{0.0};
    std::string decoder_implementation;
    std::string codec_name;
    // Cumulative libwebrtc RTCStats time in seconds for all decoded frames.
    double total_decode_time_sec{0.0};
};

struct AudioStatsSnapshot {
    uint64_t bytes_sent{0};
    uint64_t packets_sent{0};
    uint64_t bytes_received{0};
    uint64_t packets_received{0};
    uint64_t packets_lost{0};
    double jitter_ms{0.0};
    double input_audio_level{0.0};
    double output_audio_level{0.0};
};

struct TransportDiagnostics {
    IceCandidateType local_candidate_type{IceCandidateType::Unknown};
    IceCandidateType remote_candidate_type{IceCandidateType::Unknown};
    std::string local_protocol;
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    uint64_t total_bytes_sent{0};
    uint64_t total_bytes_received{0};
};

struct DataChannelStatsEntry {
    std::string label;
    int id{-1};
    DataChannelState state{DataChannelState::Connecting};
    uint64_t messages_sent{0};
    uint64_t bytes_sent{0};
    uint64_t messages_received{0};
    uint64_t bytes_received{0};
};

struct PeerStatsSummary {
    uint64_t bytes_sent{0};
    uint32_t frames_encoded{0};
    double frames_per_second{0.0};
    uint32_t frame_width{0};
    uint32_t frame_height{0};
    std::string quality_limitation_reason;
    std::string encoder_implementation;
    bool is_hardware_encoder{false};
    double current_rtt_ms{-1.0};
    double available_outgoing_bitrate_bps{0.0};
    uint64_t packets_lost{0};
    uint64_t audio_bytes_sent{0};
    uint64_t audio_packets_sent{0};
    uint64_t audio_bytes_received{0};
    uint64_t audio_packets_received{0};
};

struct DiagnosticsSnapshot {
    int64_t timestamp_us{0};
    std::vector<OutboundVideoTrackStats> outbound_video;
    std::vector<InboundVideoTrackStats> inbound_video;
    AudioStatsSnapshot audio;
    TransportDiagnostics transport;
    std::vector<DataChannelStatsEntry> data_channels;
};

using StatsSummaryCallback = std::function<void(const PeerStatsSummary&)>;
using DiagnosticsCallback = std::function<void(const DiagnosticsSnapshot&)>;

/**
 * @brief Thread-safe asynchronous PeerConnection facade.
 *
 * Destroyed cleanly via RAII or explicit Close(). Must be created through
 * WebRtcClient::CreatePeerConnection() and closed/released before WebRtcClient::Shutdown().
 */
class ROCC_WEBRTC_API PeerConnection {
public:
    class Impl;

    explicit PeerConnection(std::unique_ptr<Impl> impl);
    ~PeerConnection();

    PeerConnection(const PeerConnection&) = delete;
    PeerConnection& operator=(const PeerConnection&) = delete;
    PeerConnection(PeerConnection&&) = delete;
    PeerConnection& operator=(PeerConnection&&) = delete;

    void SetObserver(std::shared_ptr<PeerConnectionObserver> observer);
    void ClearObserver();

    void CreateOffer(CreateSdpCallback callback, bool ice_restart = false);
    void CreateAnswer(CreateSdpCallback callback);

    void SetLocalDescription(const SessionDescription& description, CompletionCallback callback);
    void SetRemoteDescription(const SessionDescription& description, CompletionCallback callback);

    [[nodiscard]] Error AddIceCandidate(const IceCandidate& candidate);
    [[nodiscard]] Error RestartIce();
    [[nodiscard]] Error SetConfiguration(const PeerConnectionConfig& config);

    [[nodiscard]] Result<std::shared_ptr<RtpSender>> AddTrack(
        const std::shared_ptr<MediaTrack>& track,
        const std::vector<std::string>& stream_ids = {});
    [[nodiscard]] Error RemoveTrack(const std::shared_ptr<RtpSender>& sender);

    [[nodiscard]] Result<std::shared_ptr<RtpTransceiver>> AddTransceiver(
        MediaKind kind,
        const RtpTransceiverInit& init = {});
    [[nodiscard]] Result<std::shared_ptr<RtpTransceiver>> AddTransceiver(
        const std::shared_ptr<MediaTrack>& track,
        const RtpTransceiverInit& init = {});

    [[nodiscard]] std::vector<std::shared_ptr<RtpSender>> GetSenders() const;
    [[nodiscard]] std::vector<std::shared_ptr<RtpReceiver>> GetReceivers() const;
    [[nodiscard]] std::vector<std::shared_ptr<RtpTransceiver>> GetTransceivers() const;

    [[nodiscard]] Result<std::shared_ptr<DataChannel>> OpenDataChannel(
        const std::string& label,
        const DataChannelConfig& config = {});
    [[nodiscard]] Error CreateDataChannel(const std::string& label, bool ordered = true);
    [[nodiscard]] Error CreateDataChannel(const std::string& label, const DataChannelConfig& config);
    [[nodiscard]] std::vector<std::shared_ptr<DataChannel>> GetDataChannels() const;
    [[nodiscard]] Error CloseDataChannel(const std::string& label);
    [[nodiscard]] Error SendData(const std::string& label,
                                 const std::string& payload,
                                 bool binary = false);
    [[nodiscard]] int64_t GetDataChannelBufferedAmount(const std::string& label) const;
    void GetStatsSummary(StatsSummaryCallback callback);
    void GetDiagnostics(DiagnosticsCallback callback);

    void Close();

    [[nodiscard]] SignalingState GetSignalingState() const noexcept;
    [[nodiscard]] IceConnectionState GetIceConnectionState() const noexcept;
    [[nodiscard]] IceGatheringState GetIceGatheringState() const noexcept;
    [[nodiscard]] PeerConnectionState GetConnectionState() const noexcept;
    [[nodiscard]] bool IsClosed() const noexcept;

private:
    friend struct internal::NativeHandleAccess;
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
