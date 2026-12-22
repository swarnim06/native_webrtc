#include "common/callback_guard.h"
#include "media/media_internal.h"
#include "rocc/webrtc/peer/data_channel.h"

#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace rocc::webrtc {
namespace {

struct DcObserverHolder {
    std::mutex mutex;
    std::weak_ptr<DataChannelObserver> observer;
    std::atomic<bool> closed{false};

    std::shared_ptr<DataChannelObserver> Lock() {
        if (closed.load(std::memory_order_acquire)) return nullptr;
        std::lock_guard<std::mutex> lock(mutex);
        if (closed.load(std::memory_order_relaxed)) return nullptr;
        return observer.lock();
    }
};

void ReleaseDcObserverHolder(void* raw) {
    delete static_cast<std::shared_ptr<DcObserverHolder>*>(raw);
}

DcObserverHolder* UnwrapDcHolder(void* raw) {
    return raw ? static_cast<std::shared_ptr<DcObserverHolder>*>(raw)->get() : nullptr;
}

void OnDcNativeState(void* user_data, int state) {
    auto* holder = UnwrapDcHolder(user_data);
    if (!holder) return;
    if (auto obs = holder->Lock()) {
        internal::InvokeUserCallback("DataChannel::OnStateChange", [&] {
            obs->OnStateChange(static_cast<DataChannelState>(state));
        });
    }
}

void OnDcNativeMessage(void* user_data, const uint8_t* data, size_t len, bool binary) {
    auto* holder = UnwrapDcHolder(user_data);
    if (!holder) return;
    if (auto obs = holder->Lock()) {
        internal::InvokeUserCallback("DataChannel::OnMessage", [&] {
            std::vector<uint8_t> payload;
            if (data && len > 0) {
                payload.assign(data, data + len);
            }
            obs->OnMessage(payload, binary);
        });
    }
}

void OnDcNativeBufferedAmount(void* user_data, uint64_t previous_amount) {
    auto* holder = UnwrapDcHolder(user_data);
    if (!holder) return;
    if (auto obs = holder->Lock()) {
        internal::InvokeUserCallback("DataChannel::OnBufferedAmountChange", [&] {
            obs->OnBufferedAmountChange(previous_amount);
        });
    }
}

}  // namespace

class DataChannel::Impl {
public:
    explicit Impl(internal::RoccNativeDataChannel* native_dc)
        : native_dc_(native_dc), holder_(std::make_shared<DcObserverHolder>()) {}

    ~Impl() {
        if (holder_) {
            holder_->closed.store(true, std::memory_order_release);
        }
        if (native_dc_) {
            internal::NativeDataChannel_SetCallbacks(native_dc_, nullptr);
            internal::NativeDataChannel_Destroy(native_dc_);
            native_dc_ = nullptr;
        }
    }

    internal::RoccNativeDataChannel* native_dc_{nullptr};
    std::shared_ptr<DcObserverHolder> holder_;
};

DataChannel::DataChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DataChannel::~DataChannel() = default;

std::string DataChannel::Label() const {
    std::string label;
    if (impl_ && impl_->native_dc_) {
        internal::NativeDataChannel_Label(
            impl_->native_dc_, &internal::AssignNativeString, &label);
    }
    return label;
}

int DataChannel::Id() const noexcept {
    return (impl_ && impl_->native_dc_) ? internal::NativeDataChannel_Id(impl_->native_dc_) : -1;
}

bool DataChannel::Ordered() const noexcept {
    return (impl_ && impl_->native_dc_)
               ? internal::NativeDataChannel_Ordered(impl_->native_dc_)
               : true;
}

bool DataChannel::Negotiated() const noexcept {
    return (impl_ && impl_->native_dc_)
               ? internal::NativeDataChannel_Negotiated(impl_->native_dc_)
               : false;
}

std::string DataChannel::Protocol() const {
    std::string proto;
    if (impl_ && impl_->native_dc_) {
        internal::NativeDataChannel_Protocol(
            impl_->native_dc_, &internal::AssignNativeString, &proto);
    }
    return proto;
}

DataChannelState DataChannel::State() const noexcept {
    return (impl_ && impl_->native_dc_)
               ? static_cast<DataChannelState>(internal::NativeDataChannel_State(impl_->native_dc_))
               : DataChannelState::Closed;
}

uint64_t DataChannel::BufferedAmount() const noexcept {
    return (impl_ && impl_->native_dc_)
               ? internal::NativeDataChannel_BufferedAmount(impl_->native_dc_)
               : 0;
}

Error DataChannel::Send(const std::string& text) {
    return Send(reinterpret_cast<const uint8_t*>(text.data()), text.size(), false);
}

Error DataChannel::Send(const uint8_t* data, size_t size, bool binary) {
    if (!impl_ || !impl_->native_dc_) {
        return Error::Make(ErrorCode::InvalidState, "DataChannel is null");
    }
    char err_buf[512] = {0};
    const int code = internal::NativeDataChannel_Send(
        impl_->native_dc_, data, size, binary, err_buf, sizeof(err_buf));
    return internal::CodeToError(code, err_buf);
}

Error DataChannel::Send(const std::vector<uint8_t>& data, bool binary) {
    return Send(data.empty() ? nullptr : data.data(), data.size(), binary);
}

void DataChannel::SetObserver(std::shared_ptr<DataChannelObserver> observer) {
    if (!impl_ || !impl_->native_dc_ || !impl_->holder_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->holder_->mutex);
        impl_->holder_->observer = std::move(observer);
    }
    auto* holder_ptr = new std::shared_ptr<DcObserverHolder>(impl_->holder_);
    internal::NativeDcCallbacks cbs{};
    cbs.user_data = holder_ptr;
    cbs.release_user_data = &ReleaseDcObserverHolder;
    cbs.on_state_change = &OnDcNativeState;
    cbs.on_message = &OnDcNativeMessage;
    cbs.on_buffered_amount_change = &OnDcNativeBufferedAmount;
    internal::NativeDataChannel_SetCallbacks(impl_->native_dc_, &cbs);
}

void DataChannel::ClearObserver() {
    if (!impl_ || !impl_->holder_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->holder_->mutex);
        impl_->holder_->observer.reset();
    }
    if (impl_->native_dc_) {
        internal::NativeDataChannel_SetCallbacks(impl_->native_dc_, nullptr);
    }
}

void DataChannel::Close() {
    if (impl_ && impl_->native_dc_) {
        internal::NativeDataChannel_Close(impl_->native_dc_);
    }
}

namespace internal {

std::shared_ptr<DataChannel> WrapNativeDataChannel(RoccNativeDataChannel* native_dc) {
    if (!native_dc) return nullptr;
    return std::make_shared<DataChannel>(std::make_unique<DataChannel::Impl>(native_dc));
}

}  // namespace internal

}  // namespace rocc::webrtc
