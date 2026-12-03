#include "media/media_internal.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"

namespace rocc::webrtc {

class RtpSender::Impl {
public:
    explicit Impl(internal::RoccNativeSender* native_sender) : native_sender_(native_sender) {}

    ~Impl() {
        if (native_sender_) {
            internal::NativeSender_Destroy(native_sender_);
            native_sender_ = nullptr;
        }
    }

    internal::RoccNativeSender* native_sender_{nullptr};
};

RtpSender::RtpSender(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RtpSender::~RtpSender() = default;

std::string RtpSender::Id() const {
    std::string id;
    if (impl_ && impl_->native_sender_) {
        internal::NativeSender_Id(impl_->native_sender_, &internal::AssignNativeString, &id);
    }
    return id;
}

MediaKind RtpSender::Kind() const noexcept {
    return (impl_ && impl_->native_sender_)
               ? static_cast<MediaKind>(internal::NativeSender_Kind(impl_->native_sender_))
               : MediaKind::Video;
}

uint32_t RtpSender::Ssrc() const noexcept {
    return (impl_ && impl_->native_sender_) ? internal::NativeSender_Ssrc(impl_->native_sender_)
                                             : 0;
}

std::shared_ptr<MediaTrack> RtpSender::Track() const {
    if (!impl_ || !impl_->native_sender_) return nullptr;
    return internal::WrapNativeTrack(internal::NativeSender_Track(impl_->native_sender_));
}

Error RtpSender::SetTrack(const std::shared_ptr<MediaTrack>& track) {
    if (!impl_ || !impl_->native_sender_) {
        return Error::Make(ErrorCode::InvalidState, "RtpSender is null");
    }
    internal::RoccNativeTrack* native_track = nullptr;
    if (track) {
        native_track = internal::ExtractNativeTrackBridge(track);
        if (!native_track) {
            return Error::Make(ErrorCode::InvalidArgument, "Unsupported or null MediaTrack");
        }
    }
    char err_buf[512] = {0};
    const int code = internal::NativeSender_SetTrack(
        impl_->native_sender_, native_track, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

std::vector<std::string> RtpSender::StreamIds() const {
    std::vector<std::string> ids;
    if (impl_ && impl_->native_sender_) {
        internal::NativeSender_ForEachStreamId(
            impl_->native_sender_, &internal::AppendNativeString, &ids);
    }
    return ids;
}

Error RtpSender::SetEncodingConfig(const RtpEncodingConfig& encoding,
                                   DegradationPreference degradation) {
    if (!impl_ || !impl_->native_sender_) {
        return Error::Make(ErrorCode::InvalidState, "RtpSender is null");
    }
    const internal::NativeEncodingSpec spec = internal::ToNativeEncodingSpec(encoding);
    char err_buf[512] = {0};
    const int code = internal::NativeSender_SetEncodingConfig(impl_->native_sender_,
                                                              &spec,
                                                              static_cast<int>(degradation),
                                                              err_buf,
                                                              sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

::webrtc::RtpSenderInterface* RtpSender::NativeHandle() const noexcept {
    return (impl_ && impl_->native_sender_) ? internal::NativeSender_Raw(impl_->native_sender_)
                                             : nullptr;
}

internal::RoccNativeSender* RtpSender::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_sender_ : nullptr;
}

class RtpReceiver::Impl {
public:
    explicit Impl(internal::RoccNativeReceiver* native_receiver)
        : native_receiver_(native_receiver) {}

    ~Impl() {
        if (native_receiver_) {
            internal::NativeReceiver_Destroy(native_receiver_);
            native_receiver_ = nullptr;
        }
    }

    internal::RoccNativeReceiver* native_receiver_{nullptr};
};

RtpReceiver::RtpReceiver(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RtpReceiver::~RtpReceiver() = default;

std::string RtpReceiver::Id() const {
    std::string id;
    if (impl_ && impl_->native_receiver_) {
        internal::NativeReceiver_Id(
            impl_->native_receiver_, &internal::AssignNativeString, &id);
    }
    return id;
}

MediaKind RtpReceiver::Kind() const noexcept {
    return (impl_ && impl_->native_receiver_)
               ? static_cast<MediaKind>(internal::NativeReceiver_Kind(impl_->native_receiver_))
               : MediaKind::Video;
}

std::shared_ptr<MediaTrack> RtpReceiver::Track() const {
    if (!impl_ || !impl_->native_receiver_) return nullptr;
    return internal::WrapNativeTrack(internal::NativeReceiver_Track(impl_->native_receiver_));
}

std::vector<std::string> RtpReceiver::StreamIds() const {
    std::vector<std::string> ids;
    if (impl_ && impl_->native_receiver_) {
        internal::NativeReceiver_ForEachStreamId(
            impl_->native_receiver_, &internal::AppendNativeString, &ids);
    }
    return ids;
}

::webrtc::RtpReceiverInterface* RtpReceiver::NativeHandle() const noexcept {
    return (impl_ && impl_->native_receiver_)
               ? internal::NativeReceiver_Raw(impl_->native_receiver_)
               : nullptr;
}

internal::RoccNativeReceiver* RtpReceiver::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_receiver_ : nullptr;
}

class RtpTransceiver::Impl {
public:
    explicit Impl(internal::RoccNativeTransceiver* native_tx) : native_tx_(native_tx) {}

    ~Impl() {
        if (native_tx_) {
            internal::NativeTransceiver_Destroy(native_tx_);
            native_tx_ = nullptr;
        }
    }

    internal::RoccNativeTransceiver* native_tx_{nullptr};
};

RtpTransceiver::RtpTransceiver(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RtpTransceiver::~RtpTransceiver() = default;

std::optional<std::string> RtpTransceiver::Mid() const {
    if (!impl_ || !impl_->native_tx_) return std::nullopt;
    std::string mid;
    if (!internal::NativeTransceiver_Mid(impl_->native_tx_, &internal::AssignNativeString, &mid)) {
        return std::nullopt;
    }
    return mid;
}

MediaKind RtpTransceiver::Kind() const noexcept {
    return (impl_ && impl_->native_tx_)
               ? static_cast<MediaKind>(internal::NativeTransceiver_Kind(impl_->native_tx_))
               : MediaKind::Video;
}

TransceiverDirection RtpTransceiver::Direction() const noexcept {
    return (impl_ && impl_->native_tx_)
               ? static_cast<TransceiverDirection>(
                     internal::NativeTransceiver_Direction(impl_->native_tx_))
               : TransceiverDirection::Stopped;
}

Error RtpTransceiver::SetDirection(TransceiverDirection direction) {
    if (!impl_ || !impl_->native_tx_) {
        return Error::Make(ErrorCode::InvalidState, "RtpTransceiver is null");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeTransceiver_SetDirection(
        impl_->native_tx_, static_cast<int>(direction), err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

std::optional<TransceiverDirection> RtpTransceiver::CurrentDirection() const noexcept {
    if (!impl_ || !impl_->native_tx_) return std::nullopt;
    int dir = 0;
    if (!internal::NativeTransceiver_CurrentDirection(impl_->native_tx_, &dir)) {
        return std::nullopt;
    }
    return static_cast<TransceiverDirection>(dir);
}

bool RtpTransceiver::IsStopped() const noexcept {
    return (impl_ && impl_->native_tx_)
               ? internal::NativeTransceiver_IsStopped(impl_->native_tx_)
               : true;
}

Error RtpTransceiver::Stop() {
    if (!impl_ || !impl_->native_tx_) {
        return Error::Make(ErrorCode::InvalidState, "RtpTransceiver is null");
    }
    char err_buf[512] = {0};
    const int code =
        internal::NativeTransceiver_Stop(impl_->native_tx_, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

std::shared_ptr<RtpSender> RtpTransceiver::Sender() const {
    if (!impl_ || !impl_->native_tx_) return nullptr;
    return internal::WrapNativeSender(internal::NativeTransceiver_Sender(impl_->native_tx_));
}

std::shared_ptr<RtpReceiver> RtpTransceiver::Receiver() const {
    if (!impl_ || !impl_->native_tx_) return nullptr;
    return internal::WrapNativeReceiver(internal::NativeTransceiver_Receiver(impl_->native_tx_));
}

Error RtpTransceiver::SetCodecPreferences(const std::vector<std::string>& preferred_codec_names) {
    if (!impl_ || !impl_->native_tx_) {
        return Error::Make(ErrorCode::InvalidState, "RtpTransceiver is null");
    }
    std::vector<const char*> c_names;
    c_names.reserve(preferred_codec_names.size());
    for (const auto& name : preferred_codec_names) {
        c_names.push_back(name.c_str());
    }
    char err_buf[512] = {0};
    const int code = internal::NativeTransceiver_SetCodecPreferences(
        impl_->native_tx_,
        c_names.empty() ? nullptr : c_names.data(),
        c_names.size(),
        err_buf,
        sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

::webrtc::RtpTransceiverInterface* RtpTransceiver::NativeHandle() const noexcept {
    return (impl_ && impl_->native_tx_) ? internal::NativeTransceiver_Raw(impl_->native_tx_)
                                         : nullptr;
}

internal::RoccNativeTransceiver* RtpTransceiver::NativeBridgeHandle() const noexcept {
    return impl_ ? impl_->native_tx_ : nullptr;
}

namespace internal {

std::shared_ptr<RtpSender> WrapNativeSender(RoccNativeSender* sender) {
    if (!sender) return nullptr;
    return std::make_shared<RtpSender>(std::make_unique<RtpSender::Impl>(sender));
}

std::shared_ptr<RtpReceiver> WrapNativeReceiver(RoccNativeReceiver* receiver) {
    if (!receiver) return nullptr;
    return std::make_shared<RtpReceiver>(std::make_unique<RtpReceiver::Impl>(receiver));
}

std::shared_ptr<RtpTransceiver> WrapNativeTransceiver(RoccNativeTransceiver* tx) {
    if (!tx) return nullptr;
    return std::make_shared<RtpTransceiver>(std::make_unique<RtpTransceiver::Impl>(tx));
}

}  // namespace internal
}  // namespace rocc::webrtc
