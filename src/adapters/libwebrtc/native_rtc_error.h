#pragma once

#include "adapters/libwebrtc/native_enums.h"
#include "api/rtc_error.h"

namespace rocc::webrtc::internal {

inline int FromNativeRtcErrorType(::webrtc::RTCErrorType type) noexcept {
    switch (type) {
        case ::webrtc::RTCErrorType::NONE:
            return static_cast<int>(NativeErrorCode::Ok);
        case ::webrtc::RTCErrorType::UNSUPPORTED_OPERATION:
        case ::webrtc::RTCErrorType::UNSUPPORTED_PARAMETER:
            return static_cast<int>(NativeErrorCode::Unsupported);
        case ::webrtc::RTCErrorType::INVALID_PARAMETER:
        case ::webrtc::RTCErrorType::INVALID_RANGE:
        case ::webrtc::RTCErrorType::INVALID_MODIFICATION:
            return static_cast<int>(NativeErrorCode::InvalidArgument);
        case ::webrtc::RTCErrorType::SYNTAX_ERROR:
            return static_cast<int>(NativeErrorCode::SdpParseFailed);
        case ::webrtc::RTCErrorType::INVALID_STATE:
            return static_cast<int>(NativeErrorCode::InvalidState);
        case ::webrtc::RTCErrorType::INTERNAL_ERROR:
            return static_cast<int>(NativeErrorCode::InternalError);
        case ::webrtc::RTCErrorType::NETWORK_ERROR:
        case ::webrtc::RTCErrorType::RESOURCE_EXHAUSTED:
        case ::webrtc::RTCErrorType::OPERATION_ERROR_WITH_DATA:
            return static_cast<int>(NativeErrorCode::OperationFailed);
    }
    return static_cast<int>(NativeErrorCode::OperationFailed);
}

}  // namespace rocc::webrtc::internal
