#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_types.h"

namespace rocc::webrtc {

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
