#include "adapters/libwebrtc/native_bridge.h"
#include "adapters/libwebrtc/native_internal_handles.h"
#include "platform/common/abi_compat.h"
#include "rocc/webrtc/media/media_track.h"
#include "rocc/webrtc/media/video_frame.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/peer/rtp_sender.h"
#include "rocc/webrtc/peer/rtp_transceiver.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_types.h"

#include "api/audio/audio_device.h"
#include "api/audio/audio_device_defines.h"
#include "api/audio_options.h"
#include "api/make_ref_counted.h"
#include "api/notifier.h"
#include "api/priority.h"
#include "api/rtp_parameters.h"
#include "api/video/adapted_video_track_source.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "libyuv/convert.h"
#include "libyuv/scale.h"
#include "modules/audio_device/include/audio_device_default.h"
#include "rtc_base/time_utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace rocc::webrtc::internal {
namespace {

std::string ToUpperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

::webrtc::VideoRotation ToNativeRotation(int rotation_deg) {
    switch (rotation_deg) {
        case 90: return ::webrtc::kVideoRotation_90;
        case 180: return ::webrtc::kVideoRotation_180;
        case 270: return ::webrtc::kVideoRotation_270;
        default: return ::webrtc::kVideoRotation_0;
    }
}

::webrtc::MediaType ToNativeMediaType(int kind) {
    return (static_cast<MediaKind>(kind) == MediaKind::Audio) ? ::webrtc::MediaType::AUDIO
                                                              : ::webrtc::MediaType::VIDEO;
}

MediaKind FromNativeMediaType(::webrtc::MediaType t) {
    return (t == ::webrtc::MediaType::AUDIO) ? MediaKind::Audio : MediaKind::Video;
}

::webrtc::RtpTransceiverDirection ToNativeDirection(int dir) {
    switch (static_cast<TransceiverDirection>(dir)) {
        case TransceiverDirection::SendRecv: return ::webrtc::RtpTransceiverDirection::kSendRecv;
        case TransceiverDirection::SendOnly: return ::webrtc::RtpTransceiverDirection::kSendOnly;
        case TransceiverDirection::RecvOnly: return ::webrtc::RtpTransceiverDirection::kRecvOnly;
        case TransceiverDirection::Inactive: return ::webrtc::RtpTransceiverDirection::kInactive;
        case TransceiverDirection::Stopped: return ::webrtc::RtpTransceiverDirection::kStopped;
    }
    return ::webrtc::RtpTransceiverDirection::kSendRecv;
}

TransceiverDirection FromNativeDirection(::webrtc::RtpTransceiverDirection dir) {
    switch (dir) {
        case ::webrtc::RtpTransceiverDirection::kSendRecv: return TransceiverDirection::SendRecv;
        case ::webrtc::RtpTransceiverDirection::kSendOnly: return TransceiverDirection::SendOnly;
        case ::webrtc::RtpTransceiverDirection::kRecvOnly: return TransceiverDirection::RecvOnly;
        case ::webrtc::RtpTransceiverDirection::kInactive: return TransceiverDirection::Inactive;
        case ::webrtc::RtpTransceiverDirection::kStopped: return TransceiverDirection::Stopped;
    }
    return TransceiverDirection::SendRecv;
}

::webrtc::DegradationPreference ToNativeDegradation(int pref) {
    switch (static_cast<DegradationPreference>(pref)) {
        case DegradationPreference::Disabled:
            return ::webrtc::DegradationPreference::DISABLED;
        case DegradationPreference::MaintainFramerate:
            return ::webrtc::DegradationPreference::MAINTAIN_FRAMERATE;
        case DegradationPreference::MaintainResolution:
            return ::webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
        case DegradationPreference::Balanced:
            return ::webrtc::DegradationPreference::BALANCED;
    }
    return ::webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
}

void ApplyEncodingSpec(const NativeEncodingSpec& spec, ::webrtc::RtpEncodingParameters& dst) {
    dst.active = spec.active;
    if (spec.max_bitrate_bps > 0) {
        dst.max_bitrate_bps = spec.max_bitrate_bps;
    } else {
        dst.max_bitrate_bps.reset();
    }
    if (spec.min_bitrate_bps > 0) {
        dst.min_bitrate_bps = spec.min_bitrate_bps;
    } else {
        dst.min_bitrate_bps.reset();
    }
    if (spec.max_framerate > 0.0) {
        dst.max_framerate = spec.max_framerate;
    } else {
        dst.max_framerate.reset();
    }
}

::webrtc::RtpTransceiverInit BuildNativeTransceiverInit(const NativeTransceiverInitSpec* spec) {
    ::webrtc::RtpTransceiverInit init;
    if (!spec) return init;
    init.direction = ToNativeDirection(spec->direction);
    for (size_t i = 0; i < spec->stream_id_count; ++i) {
        if (spec->stream_ids && spec->stream_ids[i]) {
            init.stream_ids.emplace_back(spec->stream_ids[i]);
        }
    }
    for (size_t i = 0; i < spec->encoding_count; ++i) {
        ::webrtc::RtpEncodingParameters enc;
        ApplyEncodingSpec(spec->encodings[i], enc);
        init.send_encodings.push_back(std::move(enc));
    }
    return init;
}

class SdkVideoTrackSource : public ::webrtc::AdaptedVideoTrackSource {
public:
    SdkVideoTrackSource(bool is_screencast, bool needs_denoising)
        : is_screencast_(is_screencast), needs_denoising_(needs_denoising) {}

    bool is_screencast() const override { return is_screencast_; }
    std::optional<bool> needs_denoising() const override { return needs_denoising_; }
    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }

    Error PushRawFrame(int width,
                       int height,
                       int pixel_format,
                       int rotation_deg,
                       int64_t timestamp_us,
                       const uint8_t* data,
                       size_t data_size,
                       int stride_y,
                       int stride_u,
                       int stride_v) {
        if (width <= 0 || height <= 0 || !data || data_size == 0) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid VideoFrame dimensions or buffer");
        }

        const int64_t ts_us = (timestamp_us > 0) ? timestamp_us : ::webrtc::TimeMicros();
        ::webrtc::scoped_refptr<::webrtc::I420Buffer> i420;
        const auto fmt = static_cast<PixelFormat>(pixel_format);

        if (fmt == PixelFormat::I420) {
            const int sy = (stride_y > 0) ? stride_y : width;
            const int uv_w = (width + 1) / 2;
            const int uv_h = (height + 1) / 2;
            const int su = (stride_u > 0) ? stride_u : uv_w;
            const int sv = (stride_v > 0) ? stride_v : uv_w;
            const size_t y_bytes = static_cast<size_t>(sy) * static_cast<size_t>(height);
            const size_t u_bytes = static_cast<size_t>(su) * static_cast<size_t>(uv_h);
            const size_t v_bytes = static_cast<size_t>(sv) * static_cast<size_t>(uv_h);
            if (data_size < y_bytes + u_bytes + v_bytes) {
                return Error::Make(ErrorCode::InvalidArgument, "I420 buffer smaller than planes");
            }
            const uint8_t* y_ptr = data;
            const uint8_t* u_ptr = y_ptr + y_bytes;
            const uint8_t* v_ptr = u_ptr + u_bytes;
            i420 = ::webrtc::I420Buffer::Copy(width, height, y_ptr, sy, u_ptr, su, v_ptr, sv);
        } else if (fmt == PixelFormat::BGRA || fmt == PixelFormat::RGBA) {
            const int src_stride = (stride_y > 0) ? stride_y : width * 4;
            const size_t needed = static_cast<size_t>(src_stride) * static_cast<size_t>(height);
            if (data_size < needed) {
                return Error::Make(ErrorCode::InvalidArgument, "Packed frame buffer too small");
            }
            i420 = ::webrtc::I420Buffer::Create(width, height);
            const int rc = (fmt == PixelFormat::BGRA)
                               ? libyuv::ARGBToI420(data,
                                                    src_stride,
                                                    i420->MutableDataY(),
                                                    i420->StrideY(),
                                                    i420->MutableDataU(),
                                                    i420->StrideU(),
                                                    i420->MutableDataV(),
                                                    i420->StrideV(),
                                                    width,
                                                    height)
                               : libyuv::ABGRToI420(data,
                                                    src_stride,
                                                    i420->MutableDataY(),
                                                    i420->StrideY(),
                                                    i420->MutableDataU(),
                                                    i420->StrideU(),
                                                    i420->MutableDataV(),
                                                    i420->StrideV(),
                                                    width,
                                                    height);
            if (rc != 0) {
                return Error::Make(ErrorCode::OperationFailed, "Failed to convert frame to I420");
            }
        } else {
            return Error::Make(ErrorCode::InvalidArgument, "Unsupported PixelFormat");
        }

        if (!i420) {
            return Error::Make(ErrorCode::InternalError, "Failed to allocate I420Buffer");
        }

        int adapted_w = 0;
        int adapted_h = 0;
        int crop_w = 0;
        int crop_h = 0;
        int crop_x = 0;
        int crop_y = 0;
        if (!AdaptFrame(width,
                        height,
                        ts_us,
                        &adapted_w,
                        &adapted_h,
                        &crop_w,
                        &crop_h,
                        &crop_x,
                        &crop_y)) {
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            OnFrameDropped();
            return Error::Ok();
        }

        ::webrtc::scoped_refptr<::webrtc::I420BufferInterface> out_buf = i420;
        if (adapted_w != width || adapted_h != height || crop_w != width || crop_h != height ||
            crop_x != 0 || crop_y != 0) {
            auto scaled = ::webrtc::I420Buffer::Create(adapted_w, adapted_h);
            const int x_even = crop_x & ~1;
            const int y_even = crop_y & ~1;
            const uint8_t* sy = i420->DataY() + y_even * i420->StrideY() + x_even;
            const uint8_t* su = i420->DataU() + (y_even / 2) * i420->StrideU() + (x_even / 2);
            const uint8_t* sv = i420->DataV() + (y_even / 2) * i420->StrideV() + (x_even / 2);
            libyuv::I420Scale(sy,
                              i420->StrideY(),
                              su,
                              i420->StrideU(),
                              sv,
                              i420->StrideV(),
                              crop_w,
                              crop_h,
                              scaled->MutableDataY(),
                              scaled->StrideY(),
                              scaled->MutableDataU(),
                              scaled->StrideU(),
                              scaled->MutableDataV(),
                              scaled->StrideV(),
                              adapted_w,
                              adapted_h,
                              libyuv::kFilterBox);
            out_buf = scaled;
        }

        ::webrtc::VideoFrame out_frame = ::webrtc::VideoFrame::Builder()
                                             .set_video_frame_buffer(out_buf)
                                             .set_timestamp_us(ts_us)
                                             .set_rotation(ToNativeRotation(rotation_deg))
                                             .build();
        delivered_frames_.fetch_add(1, std::memory_order_relaxed);
        OnFrame(out_frame);
        return Error::Ok();
    }

    uint64_t DeliveredFrames() const noexcept {
        return delivered_frames_.load(std::memory_order_relaxed);
    }
    uint64_t DroppedFrames() const noexcept {
        return dropped_frames_.load(std::memory_order_relaxed);
    }

protected:
    ~SdkVideoTrackSource() override = default;

private:
    bool is_screencast_{false};
    bool needs_denoising_{false};
    std::atomic<uint64_t> delivered_frames_{0};
    std::atomic<uint64_t> dropped_frames_{0};
};

class SdkAudioDeviceModule
    : public ::webrtc::webrtc_impl::AudioDeviceModuleDefault<::webrtc::AudioDeviceModule> {
public:
    SdkAudioDeviceModule() = default;

    int32_t ActiveAudioLayer(AudioLayer* audioLayer) const override {
        if (audioLayer) *audioLayer = AudioDeviceModule::kDummyAudio;
        return 0;
    }

    int32_t RegisterAudioCallback(::webrtc::AudioTransport* audioCallback) override {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        audio_transport_ = audioCallback;
        return 0;
    }

    int32_t Init() override {
        initialized_.store(true, std::memory_order_release);
        return 0;
    }

    int32_t Terminate() override {
        recording_.store(false, std::memory_order_release);
        playing_.store(false, std::memory_order_release);
        initialized_.store(false, std::memory_order_release);
        return 0;
    }

    bool Initialized() const override { return initialized_.load(std::memory_order_acquire); }

    int16_t RecordingDevices() override { return 1; }
    int16_t PlayoutDevices() override { return 1; }

    int32_t RecordingDeviceName(uint16_t index,
                                char name[::webrtc::kAdmMaxDeviceNameSize],
                                char guid[::webrtc::kAdmMaxGuidSize]) override {
        if (index != 0) return -1;
        if (name) std::snprintf(name, ::webrtc::kAdmMaxDeviceNameSize, "rocc-sdk-audio-in");
        if (guid) std::snprintf(guid, ::webrtc::kAdmMaxGuidSize, "rocc-sdk-audio-in-0");
        return 0;
    }

    int32_t PlayoutDeviceName(uint16_t index,
                              char name[::webrtc::kAdmMaxDeviceNameSize],
                              char guid[::webrtc::kAdmMaxGuidSize]) override {
        if (index != 0) return -1;
        if (name) std::snprintf(name, ::webrtc::kAdmMaxDeviceNameSize, "rocc-sdk-audio-out");
        if (guid) std::snprintf(guid, ::webrtc::kAdmMaxGuidSize, "rocc-sdk-audio-out-0");
        return 0;
    }

    int32_t PlayoutIsAvailable(bool* available) override {
        if (available) *available = true;
        return 0;
    }
    int32_t RecordingIsAvailable(bool* available) override {
        if (available) *available = true;
        return 0;
    }
    int32_t StereoPlayoutIsAvailable(bool* available) const override {
        if (available) *available = true;
        return 0;
    }
    int32_t SetStereoPlayout(bool enable) override {
        stereo_playout_.store(enable, std::memory_order_release);
        return 0;
    }
    int32_t StereoPlayout(bool* enabled) const override {
        if (enabled) *enabled = stereo_playout_.load(std::memory_order_acquire);
        return 0;
    }
    int32_t StereoRecordingIsAvailable(bool* available) const override {
        if (available) *available = true;
        return 0;
    }
    int32_t SetStereoRecording(bool enable) override {
        stereo_recording_.store(enable, std::memory_order_release);
        return 0;
    }
    int32_t StereoRecording(bool* enabled) const override {
        if (enabled) *enabled = stereo_recording_.load(std::memory_order_acquire);
        return 0;
    }

    int32_t StartPlayout() override {
        playing_.store(true, std::memory_order_release);
        return 0;
    }
    int32_t StopPlayout() override {
        playing_.store(false, std::memory_order_release);
        return 0;
    }
    bool Playing() const override { return playing_.load(std::memory_order_acquire); }

    int32_t StartRecording() override {
        recording_.store(true, std::memory_order_release);
        return 0;
    }
    int32_t StopRecording() override {
        recording_.store(false, std::memory_order_release);
        return 0;
    }
    bool Recording() const override { return recording_.load(std::memory_order_acquire); }

    void PushRecordedPcm16(const int16_t* samples,
                           int sample_rate_hz,
                           size_t channels,
                           size_t frames_per_channel) {
        if (!recording_.load(std::memory_order_acquire) || !samples || sample_rate_hz <= 0 ||
            channels == 0 || frames_per_channel == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(cb_mutex_);
        if (!audio_transport_) return;

        const size_t chunk_10ms = static_cast<size_t>(sample_rate_hz / 100);
        if (chunk_10ms == 0 || (frames_per_channel % chunk_10ms) != 0) {
            uint32_t new_mic_level = 0;
            audio_transport_->RecordedDataIsAvailable(
                samples,
                frames_per_channel,
                sizeof(int16_t) * channels,
                channels,
                static_cast<uint32_t>(sample_rate_hz),
                10,
                0,
                0,
                false,
                new_mic_level);
            return;
        }

        for (size_t offset = 0; offset < frames_per_channel; offset += chunk_10ms) {
            uint32_t new_mic_level = 0;
            audio_transport_->RecordedDataIsAvailable(
                samples + offset * channels,
                chunk_10ms,
                sizeof(int16_t) * channels,
                channels,
                static_cast<uint32_t>(sample_rate_hz),
                10,
                0,
                0,
                false,
                new_mic_level);
        }
    }

protected:
    ~SdkAudioDeviceModule() override = default;

private:
    std::atomic<bool> initialized_{false};
    std::atomic<bool> recording_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> stereo_recording_{false};
    std::atomic<bool> stereo_playout_{false};
    std::mutex cb_mutex_;
    ::webrtc::AudioTransport* audio_transport_{nullptr};
};

class SdkAudioSource : public ::webrtc::Notifier<::webrtc::AudioSourceInterface> {
public:
    SdkAudioSource(const ::webrtc::AudioOptions& options,
                   ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm)
        : options_(options), adm_(std::move(adm)) {}

    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }
    const ::webrtc::AudioOptions options() const override { return options_; }

    void AddSink(::webrtc::AudioTrackSinkInterface* sink) override {
        if (!sink) return;
        std::lock_guard<std::mutex> lock(sink_mutex_);
        if (std::find(sinks_.begin(), sinks_.end(), sink) == sinks_.end()) {
            sinks_.push_back(sink);
        }
    }

    void RemoveSink(::webrtc::AudioTrackSinkInterface* sink) override {
        std::lock_guard<std::mutex> lock(sink_mutex_);
        sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
    }

    Error PushPcm16(const int16_t* samples,
                    int sample_rate_hz,
                    size_t channels,
                    size_t frames_per_channel) {
        if (!samples || sample_rate_hz <= 0 || channels == 0 || frames_per_channel == 0) {
            return Error::Make(ErrorCode::InvalidArgument, "Invalid PCM16 audio buffer arguments");
        }
        std::vector<::webrtc::AudioTrackSinkInterface*> snapshot;
        {
            std::lock_guard<std::mutex> lock(sink_mutex_);
            snapshot = sinks_;
        }
        for (auto* sink : snapshot) {
            sink->OnData(samples, 16, sample_rate_hz, channels, frames_per_channel, std::nullopt);
        }
        if (adm_) {
            static_cast<SdkAudioDeviceModule*>(adm_.get())->PushRecordedPcm16(
                samples, sample_rate_hz, channels, frames_per_channel);
        }
        delivered_samples_.fetch_add(frames_per_channel, std::memory_order_relaxed);
        return Error::Ok();
    }

    uint64_t DeliveredSamples() const noexcept {
        return delivered_samples_.load(std::memory_order_relaxed);
    }

protected:
    ~SdkAudioSource() override = default;

private:
    ::webrtc::AudioOptions options_;
    ::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> adm_;
    std::mutex sink_mutex_;
    std::vector<::webrtc::AudioTrackSinkInterface*> sinks_;
    std::atomic<uint64_t> delivered_samples_{0};
};

class SdkVideoSinkBridge final : public ::webrtc::VideoSinkInterface<::webrtc::VideoFrame> {
public:
    SdkVideoSinkBridge(NativeVideoFrameFn cb, void* ctx) : cb_(cb), ctx_(ctx) {}

    void OnFrame(const ::webrtc::VideoFrame& frame) override {
        if (!cb_) return;
        auto buf = frame.video_frame_buffer();
        if (!buf) return;
        auto i420 = buf->ToI420();
        if (!i420) return;
        cb_(ctx_,
            i420->width(),
            i420->height(),
            static_cast<int>(frame.rotation()),
            frame.timestamp_us(),
            i420->DataY(),
            i420->StrideY(),
            i420->DataU(),
            i420->StrideU(),
            i420->DataV(),
            i420->StrideV());
    }

private:
    NativeVideoFrameFn cb_{nullptr};
    void* ctx_{nullptr};
};

class SdkAudioSinkBridge final : public ::webrtc::AudioTrackSinkInterface {
public:
    SdkAudioSinkBridge(NativeAudioDataFn cb, void* ctx) : cb_(cb), ctx_(ctx) {}

    void OnData(const void* audio_data,
                int bits_per_sample,
                int sample_rate,
                size_t number_of_channels,
                size_t number_of_frames) override {
        if (!cb_ || !audio_data || bits_per_sample != 16) return;
        cb_(ctx_,
            static_cast<const int16_t*>(audio_data),
            sample_rate,
            number_of_channels,
            number_of_frames);
    }

private:
    NativeAudioDataFn cb_{nullptr};
    void* ctx_{nullptr};
};

}  // namespace

struct RoccNativeVideoSource {
    ::webrtc::scoped_refptr<SdkVideoTrackSource> source;
};

struct RoccNativeAudioSource {
    ::webrtc::scoped_refptr<SdkAudioSource> source;
};

struct RoccNativeTrack {
    std::shared_ptr<FactoryResourceRegistry> registry;
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track;
    std::unique_ptr<SdkVideoSinkBridge> video_sink;
    std::unique_ptr<SdkAudioSinkBridge> audio_sink;
};

namespace {

void ReleaseNativeTrackResources(void* raw) {
    auto* track = static_cast<RoccNativeTrack*>(raw);
    if (!track) return;
    NativeTrack_SetVideoSink(track, nullptr, nullptr);
    NativeTrack_SetAudioSink(track, nullptr, nullptr);
    track->track = nullptr;
}

void ReleaseNativeSenderResources(void* raw) {
    if (auto* s = static_cast<RoccNativeSender*>(raw)) s->sender = nullptr;
}

void ReleaseNativeReceiverResources(void* raw) {
    if (auto* r = static_cast<RoccNativeReceiver*>(raw)) r->receiver = nullptr;
}

void ReleaseNativeTransceiverResources(void* raw) {
    if (auto* tx = static_cast<RoccNativeTransceiver*>(raw)) {
        tx->transceiver = nullptr;
        tx->factory = nullptr;
    }
}

template <typename HandleT>
void DestroyNativeHandle(HandleT* handle, void (*release_fn)(void*)) {
    if (!handle) return;
    auto reg = handle->registry;
    if (reg) {
        reg->DestroyHandle(handle, release_fn);
        return;
    }
    if (release_fn) release_fn(handle);
    delete handle;
}

}  // namespace

::webrtc::scoped_refptr<::webrtc::AudioDeviceModule> CreateSdkAudioDeviceModule() {
    return ::webrtc::make_ref_counted<SdkAudioDeviceModule>();
}

RoccNativeTrack* WrapNativeMediaTrack(
    ::webrtc::scoped_refptr<::webrtc::MediaStreamTrackInterface> track,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!track) return nullptr;
    auto* wrapped = new RoccNativeTrack();
    wrapped->registry = registry;
    wrapped->track = std::move(track);
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeTrackResources);
    }
    return wrapped;
}

RoccNativeSender* WrapNativeSenderHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface> sender,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!sender) return nullptr;
    auto* wrapped = new RoccNativeSender{registry, std::move(sender)};
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeSenderResources);
    }
    return wrapped;
}

RoccNativeReceiver* WrapNativeReceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpReceiverInterface> receiver,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!receiver) return nullptr;
    auto* wrapped = new RoccNativeReceiver{registry, std::move(receiver)};
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeReceiverResources);
    }
    return wrapped;
}

RoccNativeTransceiver* WrapNativeTransceiverHandle(
    ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface> tx,
    ::webrtc::scoped_refptr<::webrtc::PeerConnectionFactoryInterface> factory,
    const std::shared_ptr<FactoryResourceRegistry>& registry) {
    if (!tx) return nullptr;
    auto* wrapped = new RoccNativeTransceiver{registry, std::move(tx), std::move(factory)};
    if (registry) {
        registry->Register(wrapped, &ReleaseNativeTransceiverResources);
    }
    return wrapped;
}

// -----------------------------------------------------------------------------
// VideoSource
// -----------------------------------------------------------------------------

RoccNativeVideoSource* NativeVideoSource_Create(
    bool is_screencast, bool needs_denoising, char* err_buf, size_t err_cap) {
    auto src = ::webrtc::make_ref_counted<SdkVideoTrackSource>(is_screencast, needs_denoising);
    if (!src) {
        WriteNativeErr(err_buf, err_cap, "Failed to create SdkVideoTrackSource");
        return nullptr;
    }
    auto* handle = new RoccNativeVideoSource();
    handle->source = std::move(src);
    return handle;
}

void NativeVideoSource_Destroy(RoccNativeVideoSource* src) {
    delete src;
}

int NativeVideoSource_PushFrame(RoccNativeVideoSource* src,
                                int width,
                                int height,
                                int pixel_format,
                                int rotation_deg,
                                int64_t timestamp_us,
                                const uint8_t* data,
                                size_t data_size,
                                int stride_y,
                                int stride_u,
                                int stride_v,
                                char* err_buf,
                                size_t err_cap) {
    if (!src || !src->source) {
        WriteNativeErr(err_buf, err_cap, "VideoSource is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = src->source->PushRawFrame(width,
                                          height,
                                          pixel_format,
                                          rotation_deg,
                                          timestamp_us,
                                          data,
                                          data_size,
                                          stride_y,
                                          stride_u,
                                          stride_v);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

uint64_t NativeVideoSource_DeliveredFrames(RoccNativeVideoSource* src) {
    return (src && src->source) ? src->source->DeliveredFrames() : 0;
}

uint64_t NativeVideoSource_DroppedFrames(RoccNativeVideoSource* src) {
    return (src && src->source) ? src->source->DroppedFrames() : 0;
}

::webrtc::VideoTrackSourceInterface* NativeVideoSource_Raw(RoccNativeVideoSource* src) {
    return src ? src->source.get() : nullptr;
}

// -----------------------------------------------------------------------------
// AudioSource
// -----------------------------------------------------------------------------

RoccNativeAudioSource* NativeAudioSource_Create(RoccNativeFactory* factory,
                                                bool echo_cancellation,
                                                bool auto_gain_control,
                                                bool noise_suppression,
                                                bool highpass_filter,
                                                char* err_buf,
                                                size_t err_cap) {
    ::webrtc::AudioOptions opts;
    opts.echo_cancellation = echo_cancellation;
    opts.auto_gain_control = auto_gain_control;
    opts.noise_suppression = noise_suppression;
    opts.highpass_filter = highpass_filter;
    auto src = ::webrtc::make_ref_counted<SdkAudioSource>(
        opts, factory ? factory->adm : nullptr);
    if (!src) {
        WriteNativeErr(err_buf, err_cap, "Failed to create SdkAudioSource");
        return nullptr;
    }
    auto* handle = new RoccNativeAudioSource();
    handle->source = std::move(src);
    return handle;
}

void NativeAudioSource_Destroy(RoccNativeAudioSource* src) {
    delete src;
}

int NativeAudioSource_PushPcm16(RoccNativeAudioSource* src,
                                const int16_t* samples,
                                int sample_rate_hz,
                                size_t channels,
                                size_t frames_per_channel,
                                char* err_buf,
                                size_t err_cap) {
    if (!src || !src->source) {
        WriteNativeErr(err_buf, err_cap, "AudioSource is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    Error err = src->source->PushPcm16(samples, sample_rate_hz, channels, frames_per_channel);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message);
        return static_cast<int>(err.code);
    }
    return 0;
}

uint64_t NativeAudioSource_DeliveredSamples(RoccNativeAudioSource* src) {
    return (src && src->source) ? src->source->DeliveredSamples() : 0;
}

::webrtc::AudioSourceInterface* NativeAudioSource_Raw(RoccNativeAudioSource* src) {
    return src ? src->source.get() : nullptr;
}

// -----------------------------------------------------------------------------
// MediaTrack (Video / Audio)
// -----------------------------------------------------------------------------

RoccNativeTrack* NativeTrack_CreateVideo(RoccNativeFactory* factory,
                                         const char* track_id,
                                         RoccNativeVideoSource* source,
                                         char* err_buf,
                                         size_t err_cap) {
    if (!factory || !factory->factory || !track_id || track_id[0] == '\0' || !source ||
        !source->source) {
        WriteNativeErr(err_buf, err_cap, "Invalid factory, track_id, or VideoSource");
        return nullptr;
    }
    auto vt = factory->factory->CreateVideoTrack(source->source, track_id);
    if (!vt) {
        WriteNativeErr(err_buf, err_cap, "PeerConnectionFactory::CreateVideoTrack failed");
        return nullptr;
    }
    return WrapNativeMediaTrack(vt, factory->registry);
}

RoccNativeTrack* NativeTrack_CreateAudio(RoccNativeFactory* factory,
                                         const char* track_id,
                                         RoccNativeAudioSource* source,
                                         char* err_buf,
                                         size_t err_cap) {
    if (!factory || !factory->factory || !track_id || track_id[0] == '\0') {
        WriteNativeErr(err_buf, err_cap, "Invalid factory or track_id");
        return nullptr;
    }
    auto at = factory->factory->CreateAudioTrack(
        std::string(track_id), source ? source->source.get() : nullptr);
    if (!at) {
        WriteNativeErr(err_buf, err_cap, "PeerConnectionFactory::CreateAudioTrack failed");
        return nullptr;
    }
    return WrapNativeMediaTrack(at, factory->registry);
}

void NativeTrack_Destroy(RoccNativeTrack* track) {
    DestroyNativeHandle(track, &ReleaseNativeTrackResources);
}

int NativeTrack_Kind(RoccNativeTrack* track) {
    if (!track || !track->track) return static_cast<int>(MediaKind::Video);
    return (track->track->kind() == ::webrtc::MediaStreamTrackInterface::kAudioKind)
               ? static_cast<int>(MediaKind::Audio)
               : static_cast<int>(MediaKind::Video);
}

void NativeTrack_Id(RoccNativeTrack* track, NativeStringItemFn cb, void* ctx) {
    if (!track || !track->track || !cb) return;
    const std::string id = track->track->id();
    cb(ctx, id.c_str());
}

bool NativeTrack_IsEnabled(RoccNativeTrack* track) {
    return (track && track->track) ? track->track->enabled() : false;
}

int NativeTrack_SetEnabled(RoccNativeTrack* track, bool enabled, char* err_buf, size_t err_cap) {
    if (!track || !track->track) {
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!track->track->set_enabled(enabled)) {
        WriteNativeErr(err_buf, err_cap, "set_enabled failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

int NativeTrack_State(RoccNativeTrack* track) {
    if (!track || !track->track) return static_cast<int>(TrackState::Ended);
    return (track->track->state() == ::webrtc::MediaStreamTrackInterface::kLive)
               ? static_cast<int>(TrackState::Live)
               : static_cast<int>(TrackState::Ended);
}

int NativeTrack_GetContentHint(RoccNativeTrack* track) {
    auto* vt = NativeTrack_RawVideo(track);
    if (!vt) return static_cast<int>(VideoContentHint::None);
    switch (vt->content_hint()) {
        case ::webrtc::VideoTrackInterface::ContentHint::kFluid:
            return static_cast<int>(VideoContentHint::Fluid);
        case ::webrtc::VideoTrackInterface::ContentHint::kDetailed:
            return static_cast<int>(VideoContentHint::Detailed);
        case ::webrtc::VideoTrackInterface::ContentHint::kText:
            return static_cast<int>(VideoContentHint::Text);
        case ::webrtc::VideoTrackInterface::ContentHint::kNone:
            return static_cast<int>(VideoContentHint::None);
    }
    return static_cast<int>(VideoContentHint::None);
}

int NativeTrack_SetContentHint(
    RoccNativeTrack* track, int hint, char* err_buf, size_t err_cap) {
    auto* vt = NativeTrack_RawVideo(track);
    if (!vt) {
        WriteNativeErr(err_buf, err_cap, "Not a VideoTrack");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    ::webrtc::VideoTrackInterface::ContentHint native_hint =
        ::webrtc::VideoTrackInterface::ContentHint::kNone;
    switch (static_cast<VideoContentHint>(hint)) {
        case VideoContentHint::Fluid:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kFluid;
            break;
        case VideoContentHint::Detailed:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kDetailed;
            break;
        case VideoContentHint::Text:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kText;
            break;
        case VideoContentHint::None:
            native_hint = ::webrtc::VideoTrackInterface::ContentHint::kNone;
            break;
    }
    vt->set_content_hint(native_hint);
    return 0;
}

void NativeTrack_SetVideoSink(RoccNativeTrack* track, NativeVideoFrameFn cb, void* ctx) {
    auto* vt = NativeTrack_RawVideo(track);
    if (!track) return;
    if (track->video_sink) {
        if (vt) vt->RemoveSink(track->video_sink.get());
        track->video_sink.reset();
    }
    if (vt && cb) {
        track->video_sink = std::make_unique<SdkVideoSinkBridge>(cb, ctx);
        vt->AddOrUpdateSink(track->video_sink.get(), ::webrtc::VideoSinkWants());
    }
}

void NativeTrack_SetAudioSink(RoccNativeTrack* track, NativeAudioDataFn cb, void* ctx) {
    auto* at = NativeTrack_RawAudio(track);
    if (!track) return;
    if (track->audio_sink) {
        if (at) at->RemoveSink(track->audio_sink.get());
        track->audio_sink.reset();
    }
    if (at && cb) {
        track->audio_sink = std::make_unique<SdkAudioSinkBridge>(cb, ctx);
        at->AddSink(track->audio_sink.get());
    }
}

::webrtc::MediaStreamTrackInterface* NativeTrack_Raw(RoccNativeTrack* track) {
    return track ? track->track.get() : nullptr;
}

::webrtc::VideoTrackInterface* NativeTrack_RawVideo(RoccNativeTrack* track) {
    if (!track || !track->track) return nullptr;
    if (track->track->kind() != ::webrtc::MediaStreamTrackInterface::kVideoKind) return nullptr;
    return static_cast<::webrtc::VideoTrackInterface*>(track->track.get());
}

::webrtc::AudioTrackInterface* NativeTrack_RawAudio(RoccNativeTrack* track) {
    if (!track || !track->track) return nullptr;
    if (track->track->kind() != ::webrtc::MediaStreamTrackInterface::kAudioKind) return nullptr;
    return static_cast<::webrtc::AudioTrackInterface*>(track->track.get());
}

// -----------------------------------------------------------------------------
// PeerConnection Media & Transceivers
// -----------------------------------------------------------------------------

RoccNativeSender* NativePc_AddTrack(RoccNativePc* pc,
                                    RoccNativeTrack* track,
                                    const char* const* stream_ids,
                                    size_t stream_id_count,
                                    int* out_err_code,
                                    char* err_buf,
                                    size_t err_cap) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    if (!track || !track->track) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidArgument);
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return nullptr;
    }

    std::vector<std::string> ids;
    ids.reserve(stream_id_count);
    for (size_t i = 0; i < stream_id_count; ++i) {
        if (stream_ids && stream_ids[i]) ids.emplace_back(stream_ids[i]);
    }
    ToChromiumVector(ids);
    auto res = pc->pc->AddTrack(track->track, ids);
    ToAppleVector(ids);

    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeSenderHandle(res.MoveValue(), pc->registry);
}

int NativePc_RemoveTrack(
    RoccNativePc* pc, RoccNativeSender* sender, char* err_buf, size_t err_cap) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc) {
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!sender || !sender->sender) {
        WriteNativeErr(err_buf, err_cap, "RtpSender is null");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    auto err = pc->pc->RemoveTrackOrError(sender->sender);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

RoccNativeTransceiver* NativePc_AddTransceiverByKind(RoccNativePc* pc,
                                                     int kind,
                                                     const NativeTransceiverInitSpec* init,
                                                     int* out_err_code,
                                                     char* err_buf,
                                                     size_t err_cap) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    auto native_init = BuildNativeTransceiverInit(init);
    ToChromiumVector(native_init.stream_ids);
    ToChromiumVector(native_init.send_encodings);
    auto res = pc->pc->AddTransceiver(ToNativeMediaType(kind), native_init);
    ToAppleVector(native_init.send_encodings);
    ToAppleVector(native_init.stream_ids);
    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeTransceiverHandle(res.MoveValue(), pc->factory, pc->registry);
}

RoccNativeTransceiver* NativePc_AddTransceiverByTrack(RoccNativePc* pc,
                                                      RoccNativeTrack* track,
                                                      const NativeTransceiverInitSpec* init,
                                                      int* out_err_code,
                                                      char* err_buf,
                                                      size_t err_cap) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidState);
        WriteNativeErr(err_buf, err_cap, "PeerConnection is closed");
        return nullptr;
    }
    if (!track || !track->track) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::InvalidArgument);
        WriteNativeErr(err_buf, err_cap, "Track is null");
        return nullptr;
    }
    auto native_init = BuildNativeTransceiverInit(init);
    ToChromiumVector(native_init.stream_ids);
    ToChromiumVector(native_init.send_encodings);
    auto res = pc->pc->AddTransceiver(track->track, native_init);
    ToAppleVector(native_init.send_encodings);
    ToAppleVector(native_init.stream_ids);
    if (!res.ok()) {
        if (out_err_code) *out_err_code = static_cast<int>(ErrorCode::OperationFailed);
        WriteNativeErr(err_buf, err_cap, res.error().message());
        return nullptr;
    }
    return WrapNativeTransceiverHandle(res.MoveValue(), pc->factory, pc->registry);
}

void NativePc_ForEachSender(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeSender*), void* ctx) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc || !cb) return;
    auto senders = pc->pc->GetSenders();
    ToAppleVector(senders);
    for (auto& s : senders) {
        if (s) cb(ctx, WrapNativeSenderHandle(s, pc->registry));
    }
}

void NativePc_ForEachReceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeReceiver*), void* ctx) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc || !cb) return;
    auto receivers = pc->pc->GetReceivers();
    ToAppleVector(receivers);
    for (auto& r : receivers) {
        if (r) cb(ctx, WrapNativeReceiverHandle(r, pc->registry));
    }
}

void NativePc_ForEachTransceiver(
    RoccNativePc* pc, void (*cb)(void* ctx, RoccNativeTransceiver*), void* ctx) {
    if (!pc || pc->closed.load(std::memory_order_acquire) || !pc->pc || !cb) return;
    auto transceivers = pc->pc->GetTransceivers();
    ToAppleVector(transceivers);
    for (auto& tx : transceivers) {
        if (tx) cb(ctx, WrapNativeTransceiverHandle(tx, pc->factory, pc->registry));
    }
}

// -----------------------------------------------------------------------------
// RtpSender / RtpReceiver / RtpTransceiver
// -----------------------------------------------------------------------------

void NativeSender_Destroy(RoccNativeSender* sender) {
    DestroyNativeHandle(sender, &ReleaseNativeSenderResources);
}

void NativeSender_Id(RoccNativeSender* sender, NativeStringItemFn cb, void* ctx) {
    if (!sender || !sender->sender || !cb) return;
    const std::string id = sender->sender->id();
    cb(ctx, id.c_str());
}

int NativeSender_Kind(RoccNativeSender* sender) {
    if (!sender || !sender->sender) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(sender->sender->media_type()));
}

uint32_t NativeSender_Ssrc(RoccNativeSender* sender) {
    return (sender && sender->sender) ? sender->sender->ssrc() : 0;
}

RoccNativeTrack* NativeSender_Track(RoccNativeSender* sender) {
    if (!sender || !sender->sender) return nullptr;
    return WrapNativeMediaTrack(sender->sender->track(), sender->registry);
}

int NativeSender_SetTrack(
    RoccNativeSender* sender, RoccNativeTrack* track, char* err_buf, size_t err_cap) {
    if (!sender || !sender->sender) {
        WriteNativeErr(err_buf, err_cap, "Sender is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!sender->sender->SetTrack(track ? track->track.get() : nullptr)) {
        WriteNativeErr(err_buf, err_cap, "RtpSender::SetTrack failed");
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

void NativeSender_ForEachStreamId(
    RoccNativeSender* sender, NativeStringItemFn cb, void* ctx) {
    if (!sender || !sender->sender || !cb) return;
    auto ids = sender->sender->stream_ids();
    ToAppleVector(ids);
    for (const auto& id : ids) {
        cb(ctx, id.c_str());
    }
}

int NativeSender_SetEncodingConfig(RoccNativeSender* sender,
                                   const NativeEncodingSpec* encoding,
                                   int degradation_pref,
                                   char* err_buf,
                                   size_t err_cap) {
    if (!sender || !sender->sender || !encoding) {
        WriteNativeErr(err_buf, err_cap, "Invalid RtpSender or encoding spec");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    ::webrtc::RtpParameters params = sender->sender->GetParameters();
    ToAppleVector(params.encodings);
    if (params.encodings.empty()) {
        params.encodings.emplace_back();
    }
    ApplyEncodingSpec(*encoding, params.encodings[0]);
    params.degradation_preference = ToNativeDegradation(degradation_pref);
    ToChromiumVector(params.encodings);

    ::webrtc::RTCError err = sender->sender->SetParameters(params);
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

::webrtc::RtpSenderInterface* NativeSender_Raw(RoccNativeSender* sender) {
    return sender ? sender->sender.get() : nullptr;
}

void NativeReceiver_Destroy(RoccNativeReceiver* receiver) {
    DestroyNativeHandle(receiver, &ReleaseNativeReceiverResources);
}

void NativeReceiver_Id(RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx) {
    if (!receiver || !receiver->receiver || !cb) return;
    const std::string id = receiver->receiver->id();
    cb(ctx, id.c_str());
}

int NativeReceiver_Kind(RoccNativeReceiver* receiver) {
    if (!receiver || !receiver->receiver) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(receiver->receiver->media_type()));
}

RoccNativeTrack* NativeReceiver_Track(RoccNativeReceiver* receiver) {
    if (!receiver || !receiver->receiver) return nullptr;
    return WrapNativeMediaTrack(receiver->receiver->track(), receiver->registry);
}

void NativeReceiver_ForEachStreamId(
    RoccNativeReceiver* receiver, NativeStringItemFn cb, void* ctx) {
    if (!receiver || !receiver->receiver || !cb) return;
    auto ids = receiver->receiver->stream_ids();
    ToAppleVector(ids);
    for (const auto& id : ids) {
        cb(ctx, id.c_str());
    }
}

::webrtc::RtpReceiverInterface* NativeReceiver_Raw(RoccNativeReceiver* receiver) {
    return receiver ? receiver->receiver.get() : nullptr;
}

void NativeTransceiver_Destroy(RoccNativeTransceiver* tx) {
    DestroyNativeHandle(tx, &ReleaseNativeTransceiverResources);
}

bool NativeTransceiver_Mid(RoccNativeTransceiver* tx, NativeStringItemFn cb, void* ctx) {
    if (!tx || !tx->transceiver) return false;
    auto m = tx->transceiver->mid();
    if (!m.has_value()) return false;
    if (cb) cb(ctx, m->c_str());
    return true;
}

int NativeTransceiver_Kind(RoccNativeTransceiver* tx) {
    if (!tx || !tx->transceiver) return static_cast<int>(MediaKind::Video);
    return static_cast<int>(FromNativeMediaType(tx->transceiver->media_type()));
}

int NativeTransceiver_Direction(RoccNativeTransceiver* tx) {
    if (!tx || !tx->transceiver) return static_cast<int>(TransceiverDirection::Stopped);
    return static_cast<int>(FromNativeDirection(tx->transceiver->direction()));
}

int NativeTransceiver_SetDirection(
    RoccNativeTransceiver* tx, int direction, char* err_buf, size_t err_cap) {
    if (!tx || !tx->transceiver) {
        WriteNativeErr(err_buf, err_cap, "Transceiver is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto err = tx->transceiver->SetDirectionWithError(ToNativeDirection(direction));
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

bool NativeTransceiver_CurrentDirection(RoccNativeTransceiver* tx, int* out_direction) {
    if (!tx || !tx->transceiver || !out_direction) return false;
    auto dir = tx->transceiver->current_direction();
    if (!dir.has_value()) return false;
    *out_direction = static_cast<int>(FromNativeDirection(*dir));
    return true;
}

bool NativeTransceiver_IsStopped(RoccNativeTransceiver* tx) {
    return (tx && tx->transceiver) ? tx->transceiver->stopped() : true;
}

int NativeTransceiver_Stop(RoccNativeTransceiver* tx, char* err_buf, size_t err_cap) {
    if (!tx || !tx->transceiver) {
        WriteNativeErr(err_buf, err_cap, "Transceiver is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    auto err = tx->transceiver->StopStandard();
    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

RoccNativeSender* NativeTransceiver_Sender(RoccNativeTransceiver* tx) {
    if (!tx || !tx->transceiver) return nullptr;
    return WrapNativeSenderHandle(tx->transceiver->sender(), tx->registry);
}

RoccNativeReceiver* NativeTransceiver_Receiver(RoccNativeTransceiver* tx) {
    if (!tx || !tx->transceiver) return nullptr;
    return WrapNativeReceiverHandle(tx->transceiver->receiver(), tx->registry);
}

int NativeTransceiver_SetCodecPreferences(RoccNativeTransceiver* tx,
                                          const char* const* codec_names,
                                          size_t count,
                                          char* err_buf,
                                          size_t err_cap) {
    if (!tx || !tx->transceiver || !tx->factory) {
        WriteNativeErr(err_buf, err_cap, "Transceiver or factory is null");
        return static_cast<int>(ErrorCode::InvalidState);
    }
    if (!codec_names || count == 0) {
        WriteNativeErr(err_buf, err_cap, "Codec preference list must not be empty");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }

    std::vector<std::string> wanted;
    wanted.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (codec_names[i] && codec_names[i][0] != '\0') {
            wanted.push_back(ToUpperAscii(codec_names[i]));
        }
    }
    if (wanted.empty()) {
        WriteNativeErr(err_buf, err_cap, "Codec preference names must not be empty");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }

    auto caps = tx->factory->GetRtpSenderCapabilities(tx->transceiver->media_type());
    auto rank_codec = [&wanted](const std::string& name) -> size_t {
        const std::string upper = ToUpperAscii(name);
        for (size_t i = 0; i < wanted.size(); ++i) {
            if (wanted[i] == upper) return i;
        }
        return wanted.size();
    };

#ifdef __APPLE__
    ToAppleVector(caps.codecs);
    std::vector<size_t> order;
    order.reserve(caps.codecs.size());
    bool found_any = false;
    for (size_t i = 0; i < caps.codecs.size(); ++i) {
        if (rank_codec(caps.codecs[i].name) < wanted.size()) {
            found_any = true;
            order.push_back(i);
        }
    }
    if (!found_any) {
        ToChromiumVector(caps.codecs);
        WriteNativeErr(err_buf, err_cap, "No matching codec found in sender capabilities");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    for (size_t i = 0; i < caps.codecs.size(); ++i) {
        if (rank_codec(caps.codecs[i].name) >= wanted.size()) {
            order.push_back(i);
        }
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return rank_codec(caps.codecs[a].name) < rank_codec(caps.codecs[b].name);
    });
    std::vector<::webrtc::RtpCodecCapability> reordered;
    reordered.reserve(order.size());
    for (size_t idx : order) {
        reordered.push_back(caps.codecs[idx]);
    }
    auto err = tx->transceiver->SetCodecPreferences(
        std::span<::webrtc::RtpCodecCapability>(reordered.data(), reordered.size()));
    ToChromiumVector(caps.codecs);
#else
    bool found_any = false;
    for (const auto& c : caps.codecs) {
        if (rank_codec(c.name) < wanted.size()) {
            found_any = true;
            break;
        }
    }
    if (!found_any) {
        WriteNativeErr(err_buf, err_cap, "No matching codec found in sender capabilities");
        return static_cast<int>(ErrorCode::InvalidArgument);
    }
    std::stable_sort(caps.codecs.begin(), caps.codecs.end(), [&](const auto& a, const auto& b) {
        return rank_codec(a.name) < rank_codec(b.name);
    });
    auto err = tx->transceiver->SetCodecPreferences(
        std::span<::webrtc::RtpCodecCapability>(caps.codecs.data(), caps.codecs.size()));
#endif

    if (!err.ok()) {
        WriteNativeErr(err_buf, err_cap, err.message());
        return static_cast<int>(ErrorCode::OperationFailed);
    }
    return 0;
}

::webrtc::RtpTransceiverInterface* NativeTransceiver_Raw(RoccNativeTransceiver* tx) {
    return tx ? tx->transceiver.get() : nullptr;
}

}  // namespace rocc::webrtc::internal
