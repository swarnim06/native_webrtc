#pragma once

#include "adapters/libwebrtc/native_bridge.h"

#include "api/audio/audio_device.h"
#include "api/data_channel_interface.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/rtp_receiver_interface.h"
#include "api/rtp_sender_interface.h"
#include "api/rtp_transceiver_interface.h"
#include "api/scoped_refptr.h"
#include "rtc_base/thread.h"

#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace rocc::webrtc::internal {

class NativeObserverBridge;

struct FactoryResourceRegistry {
    std::recursive_mutex mutex;
    bool alive{true};
    std::unordered_map<void*, void (*)(void*)> releasers;

    void Register(void* key, void (*release_fn)(void*)) {
        if (!key || !release_fn) return;
        std::lock_guard<std::recursive_mutex> lock(mutex);
        if (!alive) {
            release_fn(key);
            return;
        }
        releasers[key] = release_fn;
    }

    template <typename HandleT>
    void DestroyHandle(HandleT* handle, void (*release_fn)(void*)) {
        if (!handle) return;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            releasers.erase(handle);
            if (release_fn) {
                release_fn(handle);
            }
        }
        delete handle;
    }

    void ReleaseAllBeforeThreadShutdown() {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        alive = false;
        while (!releasers.empty()) {
            auto it = releasers.begin();
            void* key = it->first;
            void (*fn)(void*) = it->second;
            releasers.erase(it);
            if (fn) {
                fn(key);
            }
        }
    }
};

inline void WriteNativeErr(char* buf, size_t cap, const std::string& msg) {
    if (!buf || cap == 0) return;
    std::snprintf(buf, cap, "%s", msg.c_str());
}

struct RoccNativeFactory {
    std::shared_ptr<FactoryResourceRegistry> registry;
    std::unique_ptr<::webrtc::Thread> network_thread;
    std::unique_ptr<::webrtc::Thread> worker_thread;
    std::unique_ptr<::webrtc::Thread> signaling_thread;
    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
    NativeLogFn log_fn{nullptr};
    void* log_ctx{nullptr};
};

struct RoccNativePc {
    std::shared_ptr<FactoryResourceRegistry> registry;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
    std::shared_ptr<NativeObserverBridge> bridge;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionInterface> pc;
    std::atomic<bool> closed{false};
    std::mutex dc_mutex;
    std::map<std::string, ::webrtc::scoped_refptr<::webrtc::DataChannelInterface>> dcs;
};

struct RoccNativeSender {
    std::shared_ptr<FactoryResourceRegistry> registry;
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender;
};

struct RoccNativeReceiver {
    std::shared_ptr<FactoryResourceRegistry> registry;
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver;
};

struct RoccNativeTransceiver {
    std::shared_ptr<FactoryResourceRegistry> registry;
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> transceiver;
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory;
};

::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> CreateSdkAudioDeviceModule();
RoccNativeTrack* WrapNativeMediaTrack(
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track,
    const std::shared_ptr<FactoryResourceRegistry>& registry);
RoccNativeSender* WrapNativeSenderHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender,
    const std::shared_ptr<FactoryResourceRegistry>& registry);
RoccNativeReceiver* WrapNativeReceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver,
    const std::shared_ptr<FactoryResourceRegistry>& registry);
RoccNativeTransceiver* WrapNativeTransceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> tx,
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
    const std::shared_ptr<FactoryResourceRegistry>& registry);

}  // namespace rocc::webrtc::internal
