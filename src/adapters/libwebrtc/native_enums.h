#pragma once

// Pure-POD enumeration constants mirrored from public include/rocc/webrtc/ headers.
// Adapter translation units MUST use these constants instead of including public
// STL-containing headers under include/rocc/webrtc/ so that macOS Chromium libc++
// (__Cr) never collides with public SDK libc++ (__1) across translation units.

namespace rocc::webrtc::internal {

enum class NativeErrorCode : int {
    Ok = 0,
    InvalidArgument = 1,
    InvalidState = 2,
    NotInitialized = 3,
    AlreadyInitialized = 4,
    SdpParseFailed = 5,
    OperationFailed = 6,
    Unsupported = 7,
    InternalError = 8
};

enum class NativeSdpType : int {
    Offer = 0,
    PrAnswer = 1,
    Answer = 2,
    Rollback = 3
};

enum class NativeSignalingState : int {
    Stable = 0,
    HaveLocalOffer = 1,
    HaveLocalPrAnswer = 2,
    HaveRemoteOffer = 3,
    HaveRemotePrAnswer = 4,
    Closed = 5
};

enum class NativeIceConnectionState : int {
    New = 0,
    Checking = 1,
    Connected = 2,
    Completed = 3,
    Failed = 4,
    Disconnected = 5,
    Closed = 6
};

enum class NativeIceGatheringState : int {
    New = 0,
    Gathering = 1,
    Complete = 2
};

enum class NativePeerConnectionState : int {
    New = 0,
    Connecting = 1,
    Connected = 2,
    Disconnected = 3,
    Failed = 4,
    Closed = 5
};

enum class NativeIceTransportPolicy : int {
    All = 0,
    Relay = 1,
    NoHost = 2
};

enum class NativeBundlePolicy : int {
    Balanced = 0,
    MaxBundle = 1,
    MaxCompat = 2
};

enum class NativeRtcpMuxPolicy : int {
    Negotiate = 0,
    Require = 1
};

enum class NativeMediaKind : int {
    Audio = 0,
    Video = 1
};

enum class NativeLogLevel : int {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warning = 3,
    Error = 4,
    None = 5
};

enum class NativePixelFormat : int {
    I420 = 0,
    BGRA = 1,
    RGBA = 2,
    NV12 = 3
};

enum class NativeTrackState : int {
    Live = 0,
    Ended = 1
};

enum class NativeVideoContentHint : int {
    None = 0,
    Fluid = 1,
    Detailed = 2,
    Text = 3
};

enum class NativeAudioInputMode : int {
    Auto = 0,
    ExternalPcm = 1,
    PlatformDevice = 2
};

enum class NativeTransceiverDirection : int {
    SendRecv = 0,
    SendOnly = 1,
    RecvOnly = 2,
    Inactive = 3,
    Stopped = 4
};

enum class NativeDegradationPreference : int {
    Disabled = 0,
    MaintainFramerate = 1,
    MaintainResolution = 2,
    Balanced = 3
};

}  // namespace rocc::webrtc::internal
