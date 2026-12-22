#pragma once

#include "adapters/libwebrtc/native_bridge.h"
#include "common/callback_guard.h"
#include "core/native_access_internal.h"
#include "rocc/webrtc/media/audio_source.h"
#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_source.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/data_channel.h"
#include "rocc/webrtc/peer/rtp_receiver.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/webrtc_error.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rocc::webrtc::internal {

inline void AssignNativeString(void* ctx, const char* item) {
    if (ctx && item) {
        *static_cast<std::string*>(ctx) = item;
    }
}

inline void AppendNativeString(void* ctx, const char* item) {
    if (ctx && item) {
        static_cast<std::vector<std::string>*>(ctx)->emplace_back(item);
    }
}

inline Error CodeToError(int code, const char* err_buf) {
    if (code == 0) {
        return Error::Ok();
    }
    return Error::Make(static_cast<ErrorCode>(code),
                       (err_buf && err_buf[0] != '\0') ? err_buf : "Operation failed");
}

inline RoccNativeTrack* ExtractNativeTrackBridge(
    const std::shared_ptr<MediaTrack>& track) noexcept {
    return NativeHandleAccess::Track(track);
}

inline NativeEncodingSpec ToNativeEncodingSpec(const RtpEncodingConfig& cfg) noexcept {
    NativeEncodingSpec spec;
    spec.max_bitrate_bps = cfg.max_bitrate_bps;
    spec.min_bitrate_bps = cfg.min_bitrate_bps;
    spec.max_framerate = cfg.max_framerate;
    spec.scale_resolution_down_by = cfg.scale_resolution_down_by;
    spec.active = cfg.active;
    return spec;
}

template <typename SinkT>
class WeakSinkList {
public:
    size_t Add(std::shared_ptr<SinkT> sink) {
        if (!sink) return Count();
        std::lock_guard<std::mutex> lock(mutex_);
        PruneExpiredLocked();
        for (const auto& existing : sinks_) {
            if (existing.lock().get() == sink.get()) {
                return sinks_.size();
            }
        }
        sinks_.push_back(std::move(sink));
        RebuildSnapshotLocked();
        return sinks_.size();
    }

    size_t Remove(const std::shared_ptr<SinkT>& sink) {
        std::lock_guard<std::mutex> lock(mutex_);
        bool changed = false;
        auto it = sinks_.begin();
        while (it != sinks_.end()) {
            auto locked = it->lock();
            if (!locked || (sink && locked.get() == sink.get())) {
                it = sinks_.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) RebuildSnapshotLocked();
        return sinks_.size();
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        sinks_.clear();
        snapshot_.reset();
    }

    bool Empty() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (PruneExpiredLocked()) RebuildSnapshotLocked();
        return sinks_.empty();
    }

    size_t Count() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (PruneExpiredLocked()) RebuildSnapshotLocked();
        return sinks_.size();
    }

    template <typename Fn>
    void Dispatch(Fn&& fn) {
        std::shared_ptr<const std::vector<std::weak_ptr<SinkT>>> snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = snapshot_;
        }
        if (!snap || snap->empty()) return;

        bool need_prune = false;
        for (const auto& weak : *snap) {
            if (auto locked = weak.lock()) {
                InvokeUserCallback("SinkDispatch", [&] { fn(*locked); });
            } else {
                need_prune = true;
            }
        }
        if (need_prune) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (PruneExpiredLocked()) RebuildSnapshotLocked();
        }
    }

private:
    bool PruneExpiredLocked() {
        bool pruned = false;
        auto it = sinks_.begin();
        while (it != sinks_.end()) {
            if (it->expired()) {
                it = sinks_.erase(it);
                pruned = true;
            } else {
                ++it;
            }
        }
        return pruned;
    }

    void RebuildSnapshotLocked() {
        if (sinks_.empty()) {
            snapshot_.reset();
        } else {
            snapshot_ = std::make_shared<const std::vector<std::weak_ptr<SinkT>>>(sinks_);
        }
    }

    std::mutex mutex_;
    std::vector<std::weak_ptr<SinkT>> sinks_;
    std::shared_ptr<const std::vector<std::weak_ptr<SinkT>>> snapshot_;
};

[[nodiscard]] Result<std::shared_ptr<VideoSource>> CreateVideoSourceInstance(
    RoccNativeFactory* factory,
    const VideoSourceConfig& config);
[[nodiscard]] Result<std::shared_ptr<AudioSource>> CreateAudioSourceInstance(
    RoccNativeFactory* factory,
    const AudioSourceConfig& config);

[[nodiscard]] Result<std::shared_ptr<VideoTrack>> CreateVideoTrackInstance(
    RoccNativeFactory* factory,
    const std::string& track_id,
    const std::shared_ptr<VideoSource>& source);

[[nodiscard]] Result<std::shared_ptr<AudioTrack>> CreateAudioTrackInstance(
    RoccNativeFactory* factory,
    const std::string& track_id,
    const std::shared_ptr<AudioSource>& source);

[[nodiscard]] std::shared_ptr<VideoTrack> WrapNativeVideoTrack(RoccNativeTrack* native_track);
[[nodiscard]] std::shared_ptr<AudioTrack> WrapNativeAudioTrack(RoccNativeTrack* native_track);

[[nodiscard]] inline std::shared_ptr<MediaTrack> WrapNativeTrack(RoccNativeTrack* native_track) {
    if (!native_track) return nullptr;
    if (static_cast<MediaKind>(NativeTrack_Kind(native_track)) == MediaKind::Audio) {
        return WrapNativeAudioTrack(native_track);
    }
    return WrapNativeVideoTrack(native_track);
}
[[nodiscard]] std::shared_ptr<RtpSender> WrapNativeSender(RoccNativeSender* sender);
[[nodiscard]] std::shared_ptr<RtpReceiver> WrapNativeReceiver(RoccNativeReceiver* receiver);
[[nodiscard]] std::shared_ptr<RtpTransceiver> WrapNativeTransceiver(RoccNativeTransceiver* tx);
std::shared_ptr<DataChannel> WrapNativeDataChannel(RoccNativeDataChannel* dc);

}  // namespace rocc::webrtc::internal
