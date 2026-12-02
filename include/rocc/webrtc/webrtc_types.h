#pragma once

/**
 * @file webrtc_types.h
 * @brief Core enumerations and callback signatures exposed by rocc-webrtc-sdk.
 */

#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"

#include <functional>
#include <string>

namespace rocc::webrtc {

struct SessionDescription;

enum class SdpType {
    Offer,
    PrAnswer,
    Answer,
    Rollback
};

enum class SignalingState {
    Stable,
    HaveLocalOffer,
    HaveLocalPrAnswer,
    HaveRemoteOffer,
    HaveRemotePrAnswer,
    Closed
};

enum class IceConnectionState {
    New,
    Checking,
    Connected,
    Completed,
    Failed,
    Disconnected,
    Closed
};

enum class IceGatheringState {
    New,
    Gathering,
    Complete
};

enum class PeerConnectionState {
    New,
    Connecting,
    Connected,
    Disconnected,
    Failed,
    Closed
};

enum class IceTransportPolicy {
    All,
    Relay,
    NoHost
};

enum class BundlePolicy {
    Balanced,
    MaxBundle,
    MaxCompat
};

enum class RtcpMuxPolicy {
    Negotiate,
    Require
};

enum class MediaKind {
    Audio,
    Video
};

enum class LogLevel {
    Trace = 0,
    Debug,
    Info,
    Warning,
    Error,
    None
};

ROCC_WEBRTC_API const char* ToString(SdpType type) noexcept;
ROCC_WEBRTC_API const char* ToString(SignalingState state) noexcept;
ROCC_WEBRTC_API const char* ToString(IceConnectionState state) noexcept;
ROCC_WEBRTC_API const char* ToString(IceGatheringState state) noexcept;
ROCC_WEBRTC_API const char* ToString(PeerConnectionState state) noexcept;
ROCC_WEBRTC_API const char* ToString(LogLevel level) noexcept;

/**
 * @brief Invoked asynchronously upon CreateOffer / CreateAnswer completion.
 * @note Executed on libwebrtc's signaling thread; implementations must not block.
 */
using CreateSdpCallback = std::function<void(Result<SessionDescription>)>;

/**
 * @brief Invoked asynchronously upon SetLocalDescription / SetRemoteDescription completion.
 * @note Executed on libwebrtc's signaling thread; implementations must not block.
 */
using CompletionCallback = std::function<void(Error)>;

/**
 * @brief Custom structured log sink callback. Must be thread-safe.
 */
using LogSink = std::function<void(LogLevel level, const std::string& message)>;

}  // namespace rocc::webrtc
