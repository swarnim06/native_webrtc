#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_types.h"
#include "rocc/webrtc/media/audio_source.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "adapters/libwebrtc/native_enums.h"

namespace rocc::webrtc {

static_assert(static_cast<int>(ErrorCode::Ok) == static_cast<int>(internal::NativeErrorCode::Ok));
static_assert(static_cast<int>(ErrorCode::InvalidArgument) == static_cast<int>(internal::NativeErrorCode::InvalidArgument));
static_assert(static_cast<int>(ErrorCode::InvalidState) == static_cast<int>(internal::NativeErrorCode::InvalidState));
static_assert(static_cast<int>(ErrorCode::NotInitialized) == static_cast<int>(internal::NativeErrorCode::NotInitialized));
static_assert(static_cast<int>(ErrorCode::AlreadyInitialized) == static_cast<int>(internal::NativeErrorCode::AlreadyInitialized));
static_assert(static_cast<int>(ErrorCode::SdpParseFailed) == static_cast<int>(internal::NativeErrorCode::SdpParseFailed));
static_assert(static_cast<int>(ErrorCode::OperationFailed) == static_cast<int>(internal::NativeErrorCode::OperationFailed));
static_assert(static_cast<int>(ErrorCode::Unsupported) == static_cast<int>(internal::NativeErrorCode::Unsupported));
static_assert(static_cast<int>(ErrorCode::InternalError) == static_cast<int>(internal::NativeErrorCode::InternalError));
static_assert(static_cast<int>(SdpType::Offer) == static_cast<int>(internal::NativeSdpType::Offer));
static_assert(static_cast<int>(SdpType::PrAnswer) == static_cast<int>(internal::NativeSdpType::PrAnswer));
static_assert(static_cast<int>(SdpType::Answer) == static_cast<int>(internal::NativeSdpType::Answer));
static_assert(static_cast<int>(SdpType::Rollback) == static_cast<int>(internal::NativeSdpType::Rollback));
static_assert(static_cast<int>(SignalingState::Closed) == static_cast<int>(internal::NativeSignalingState::Closed));
static_assert(static_cast<int>(IceConnectionState::Closed) == static_cast<int>(internal::NativeIceConnectionState::Closed));
static_assert(static_cast<int>(IceGatheringState::Complete) == static_cast<int>(internal::NativeIceGatheringState::Complete));
static_assert(static_cast<int>(PeerConnectionState::Closed) == static_cast<int>(internal::NativePeerConnectionState::Closed));
static_assert(static_cast<int>(IceTransportPolicy::NoHost) == static_cast<int>(internal::NativeIceTransportPolicy::NoHost));
static_assert(static_cast<int>(BundlePolicy::MaxCompat) == static_cast<int>(internal::NativeBundlePolicy::MaxCompat));
static_assert(static_cast<int>(RtcpMuxPolicy::Require) == static_cast<int>(internal::NativeRtcpMuxPolicy::Require));
static_assert(static_cast<int>(MediaKind::Video) == static_cast<int>(internal::NativeMediaKind::Video));
static_assert(static_cast<int>(LogLevel::None) == static_cast<int>(internal::NativeLogLevel::None));
static_assert(static_cast<int>(PixelFormat::NV12) == static_cast<int>(internal::NativePixelFormat::NV12));
static_assert(static_cast<int>(TrackState::Ended) == static_cast<int>(internal::NativeTrackState::Ended));
static_assert(static_cast<int>(VideoContentHint::Text) == static_cast<int>(internal::NativeVideoContentHint::Text));
static_assert(static_cast<int>(AudioInputMode::PlatformDevice) == static_cast<int>(internal::NativeAudioInputMode::PlatformDevice));
static_assert(static_cast<int>(TransceiverDirection::Stopped) == static_cast<int>(internal::NativeTransceiverDirection::Stopped));
static_assert(static_cast<int>(DegradationPreference::Balanced) == static_cast<int>(internal::NativeDegradationPreference::Balanced));

const char* ToString(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "Ok";
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::InvalidState: return "InvalidState";
        case ErrorCode::NotInitialized: return "NotInitialized";
        case ErrorCode::AlreadyInitialized: return "AlreadyInitialized";
        case ErrorCode::SdpParseFailed: return "SdpParseFailed";
        case ErrorCode::OperationFailed: return "OperationFailed";
        case ErrorCode::Unsupported: return "Unsupported";
        case ErrorCode::InternalError: return "InternalError";
    }
    return "Unknown";
}

const char* ToString(SdpType type) noexcept {
    switch (type) {
        case SdpType::Offer: return "offer";
        case SdpType::PrAnswer: return "pranswer";
        case SdpType::Answer: return "answer";
        case SdpType::Rollback: return "rollback";
    }
    return "unknown";
}

const char* ToString(SignalingState state) noexcept {
    switch (state) {
        case SignalingState::Stable: return "Stable";
        case SignalingState::HaveLocalOffer: return "HaveLocalOffer";
        case SignalingState::HaveLocalPrAnswer: return "HaveLocalPrAnswer";
        case SignalingState::HaveRemoteOffer: return "HaveRemoteOffer";
        case SignalingState::HaveRemotePrAnswer: return "HaveRemotePrAnswer";
        case SignalingState::Closed: return "Closed";
    }
    return "Unknown";
}

const char* ToString(IceConnectionState state) noexcept {
    switch (state) {
        case IceConnectionState::New: return "New";
        case IceConnectionState::Checking: return "Checking";
        case IceConnectionState::Connected: return "Connected";
        case IceConnectionState::Completed: return "Completed";
        case IceConnectionState::Failed: return "Failed";
        case IceConnectionState::Disconnected: return "Disconnected";
        case IceConnectionState::Closed: return "Closed";
    }
    return "Unknown";
}

const char* ToString(IceGatheringState state) noexcept {
    switch (state) {
        case IceGatheringState::New: return "New";
        case IceGatheringState::Gathering: return "Gathering";
        case IceGatheringState::Complete: return "Complete";
    }
    return "Unknown";
}

const char* ToString(PeerConnectionState state) noexcept {
    switch (state) {
        case PeerConnectionState::New: return "New";
        case PeerConnectionState::Connecting: return "Connecting";
        case PeerConnectionState::Connected: return "Connected";
        case PeerConnectionState::Disconnected: return "Disconnected";
        case PeerConnectionState::Failed: return "Failed";
        case PeerConnectionState::Closed: return "Closed";
    }
    return "Unknown";
}

const char* ToString(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warning: return "WARN";
        case LogLevel::Error: return "ERROR";
        case LogLevel::None: return "NONE";
    }
    return "UNKNOWN";
}

}  // namespace rocc::webrtc
