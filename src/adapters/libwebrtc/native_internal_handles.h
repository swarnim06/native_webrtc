#pragma once

#include "adapters/libwebrtc/native_bridge.h"

#include "api/audio/audio_device.h"
#include "api/audio/audio_processing.h"
#include "api/data_channel_interface.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/rtp_receiver_interface.h"
#include "api/rtp_sender_interface.h"
#include "api/rtp_transceiver_interface.h"
#include "api/scoped_refptr.h"
#include "rtc_base/thread.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace rocc::webrtc::internal {

class NativeObserverBridge;

struct FactoryResourceRegistry {
    struct Entry {
        void (*release_fn)(void*){nullptr};
        bool in_flight{false};
    };

    std::mutex mutex;
    std::condition_variable cv;
    bool alive{true};
    std::unordered_map<void*, Entry> entries;

    void Register(void* key, void (*release_fn)(void*)) {
        if (!key || !release_fn) return;
        std::unique_lock<std::mutex> lock(mutex);
        if (!alive) {
            lock.unlock();
            release_fn(key);
            return;
        }
        entries[key] = Entry{release_fn, false};
    }

    template <typename HandleT>
    void DestroyHandle(HandleT* handle, void (*release_fn)(void*)) {
        if (!handle) return;
        bool need_release = false;
        {
            std::unique_lock<std::mutex> lock(mutex);
            while (true) {
                auto it = entries.find(handle);
                if (it == entries.end()) {
                    // Either never registered or already released by ReleaseAllBeforeThreadShutdown.
                    need_release = alive;
                    break;
                }
                if (!it->second.in_flight) {
                    entries.erase(it);
                    need_release = true;
                    break;
                }
                cv.wait(lock);
            }
        }
        if (need_release && release_fn) {
            release_fn(handle);
        }
        delete handle;
    }

    void ReleaseAllBeforeThreadShutdown() {
        std::unique_lock<std::mutex> lock(mutex);
        alive = false;
        while (!entries.empty()) {
            auto it = entries.begin();
            while (it != entries.end() && it->second.in_flight) {
                ++it;
            }
            if (it == entries.end()) {
                cv.wait(lock);
                continue;
            }
            void* key = it->first;
            void (*fn)(void*) = it->second.release_fn;
            it->second.in_flight = true;
            lock.unlock();
            // Invoke releasers outside mutex to avoid ABBA deadlock when releasers
            // synchronize with libwebrtc threads that may concurrently register/destroy handles.
            if (fn) {
                fn(key);
            }
            lock.lock();
            entries.erase(key);
            cv.notify_all();
        }
    }
};

inline void WriteNativeErr(char* buf, size_t cap, const std::string& msg) {
    if (!buf || cap == 0) return;
    std::snprintf(buf, cap, "%s", msg.c_str());
}

struct NativeStatus {
    int code{0};
    std::string message;

    [[nodiscard]] bool ok() const noexcept { return code == 0; }
    static NativeStatus Ok() { return NativeStatus{0, {}}; }
    template <typename CodeT>
    static NativeStatus Make(CodeT c, std::string msg) {
        return NativeStatus{static_cast<int>(c), std::move(msg)};
    }
};

struct RoccNativeFactory {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::unique_ptr<::webrtc::Thread> network_thread;
    std::unique_ptr<::webrtc::Thread> worker_thread;
    std::unique_ptr<::webrtc::Thread> signaling_thread;
    ::webrtc::Thread* worker_thread_raw{nullptr};
    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
#ifdef __APPLE__
    void* objc_factory{nullptr};
#endif
    NativeLogFn log_fn{nullptr};
    void* log_ctx{nullptr};
};

struct NativeDcRegistry {
    std::mutex mutex;
    bool closed{false};
    std::map<std::string, ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>> dcs;
};

struct RoccNativePc {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
    void* objc_factory{nullptr};
    std::shared_ptr<NativeObserverBridge> bridge;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionInterface> pc;
    std::atomic<bool> closed{false};
    std::shared_ptr<NativeDcRegistry> dc_registry{std::make_shared<NativeDcRegistry>()};
};

struct NativePcSnapshot {
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionInterface> pc;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
    std::shared_ptr<NativeObserverBridge> bridge;
    void* objc_factory{nullptr};
    explicit operator bool() const noexcept { return pc != nullptr; }
};

inline NativePcSnapshot LockNativePc(RoccNativePc* pc) {
    if (!pc) return {};
    std::lock_guard<std::mutex> lock(pc->mutex);
    if (pc->closed.load(std::memory_order_acquire) || !pc->pc) return {};
    return NativePcSnapshot{pc->pc, pc->factory, pc->bridge, pc->objc_factory};
}

struct RoccNativeSender {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender;
    void* objc_factory{nullptr};
};

struct RoccNativeReceiver {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver;
};

struct RoccNativeTransceiver {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::mutex mutex;
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> transceiver;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
    void* objc_factory{nullptr};
};

::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> CreateSdkAudioDeviceModule();
::webrtc::scoped_refptr<::webrtc::AudioProcessing> CreateSdkAudioProcessing();
RoccNativeTrack* WrapNativeMediaTrack(
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track,
    const std::shared_ptr<FactoryResourceRegistry>& registry);
RoccNativeSender* WrapNativeSenderHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender,
    const std::shared_ptr<FactoryResourceRegistry>& registry,
    void* objc_factory = nullptr);
RoccNativeReceiver* WrapNativeReceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver,
    const std::shared_ptr<FactoryResourceRegistry>& registry);
RoccNativeTransceiver* WrapNativeTransceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> tx,
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
    const std::shared_ptr<FactoryResourceRegistry>& registry,
    void* objc_factory = nullptr);

}  // namespace rocc::webrtc::internal
