#pragma once

/**
 * @file data_channel.h
 * @brief First-class RAII handle and observer for SCTP WebRTC DataChannels.
 */

#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rocc::webrtc {

namespace internal {
struct NativeHandleAccess;
}  // namespace internal

enum class DataChannelState {
    Connecting,
    Open,
    Closing,
    Closed
};

struct DataChannelConfig {
    bool ordered{true};
    bool negotiated{false};
    int id{-1};
    std::optional<int> max_retransmits;
    std::optional<int> max_packet_life_time_ms;
    std::string protocol;
};

/**
 * @brief Per-channel observer for DataChannel state transitions, messages, and backpressure.
 */
class ROCC_WEBRTC_API DataChannelObserver {
public:
    virtual ~DataChannelObserver() = default;

    virtual void OnStateChange(DataChannelState state) { (void)state; }
    virtual void OnMessage(const std::vector<uint8_t>& data, bool binary) {
        (void)data;
        (void)binary;
    }
    virtual void OnBufferedAmountChange(uint64_t previous_amount) { (void)previous_amount; }
};

/**
 * @brief Thread-safe RAII PImpl handle over a WebRTC DataChannel.
 */
class ROCC_WEBRTC_API DataChannel {
public:
    class Impl;

    explicit DataChannel(std::unique_ptr<Impl> impl);
    ~DataChannel();

    DataChannel(const DataChannel&) = delete;
    DataChannel& operator=(const DataChannel&) = delete;
    DataChannel(DataChannel&&) = delete;
    DataChannel& operator=(DataChannel&&) = delete;

    [[nodiscard]] std::string Label() const;
    [[nodiscard]] int Id() const noexcept;
    [[nodiscard]] bool Ordered() const noexcept;
    [[nodiscard]] bool Negotiated() const noexcept;
    [[nodiscard]] std::string Protocol() const;
    [[nodiscard]] DataChannelState State() const noexcept;
    [[nodiscard]] uint64_t BufferedAmount() const noexcept;

    [[nodiscard]] Error Send(const std::string& text);
    [[nodiscard]] Error Send(const uint8_t* data, size_t size, bool binary = true);
    [[nodiscard]] Error Send(const std::vector<uint8_t>& data, bool binary = true);

    void SetObserver(std::shared_ptr<DataChannelObserver> observer);
    void ClearObserver();
    void Close();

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
