#include "platform/windows/win_codec_factory.h"

#ifdef _WIN32

#include <windows.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <wrl/client.h>

#include "absl/strings/match.h"
#include "api/video/encoded_image.h"
#include "api/video/i420_buffer.h"
#include "api/video/nv12_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/h264_profile_level_id.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_decoder_software_fallback_wrapper.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/video_encoder_software_fallback_wrapper.h"
#include "common_video/h264/h264_common.h"
#include "common_video/h265/h265_common.h"
#include "modules/video_coding/codecs/h264/include/h264_globals.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "third_party/libyuv/include/libyuv/convert.h"
#include "third_party/libyuv/include/libyuv/convert_from.h"
#include "third_party/libyuv/include/libyuv/planar_functions.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rocc::webrtc::internal {
namespace {

using Microsoft::WRL::ComPtr;

class ComMtaScope {
public:
    ComMtaScope() {
        static std::once_flag mta_once;
        std::call_once(mta_once, []() {
            CO_MTA_USAGE_COOKIE cookie = nullptr;
            (void)::CoIncrementMTAUsage(&cookie);
        });
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        should_uninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ComMtaScope() {
        if (should_uninit_) {
            ::CoUninitialize();
        }
    }
    ComMtaScope(const ComMtaScope&) = delete;
    ComMtaScope& operator=(const ComMtaScope&) = delete;

private:
    bool should_uninit_{false};
};

std::string WideToUtf8(const wchar_t* wide) {
    if (!wide || wide[0] == L'\0') return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::string ReadActivateFriendlyName(IMFActivate* activate) {
    if (!activate) return {};
    wchar_t* name = nullptr;
    UINT32 len = 0;
    if (FAILED(activate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len)) || !name) {
        return {};
    }
    std::string out = WideToUtf8(name);
    ::CoTaskMemFree(name);
    return out;
}

class MfAsyncEventPump final : public IMFAsyncCallback {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG rc = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (rc == 0) {
            delete this;
        }
        return static_cast<ULONG>(rc);
    }

    STDMETHODIMP GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
        if (!pdwFlags || !pdwQueue) return E_POINTER;
        *pdwFlags = MFASYNC_FAST_IO_PROCESSING_CALLBACK;
        *pdwQueue = MFASYNC_CALLBACK_QUEUE_STANDARD;
        return S_OK;
    }

    STDMETHODIMP Invoke(IMFAsyncResult* pAsyncResult) override {
        if (!pAsyncResult || stopped_.load(std::memory_order_acquire)) {
            return S_OK;
        }
        ComPtr<IUnknown> state_unk;
        ComPtr<IMFMediaEventGenerator> gen;
        if (FAILED(pAsyncResult->GetState(&state_unk)) || !state_unk ||
            FAILED(state_unk.As(&gen)) || !gen) {
            return S_OK;
        }
        ComPtr<IMFMediaEvent> ev;
        const HRESULT hr = gen->EndGetEvent(pAsyncResult, &ev);
        if (SUCCEEDED(hr) && ev) {
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!stopped_.load(std::memory_order_relaxed)) {
                    events_.push_back(type);
                }
            }
            cv_.notify_all();
        }
        if (!stopped_.load(std::memory_order_acquire)) {
            (void)gen->BeginGetEvent(this, gen.Get());
        }
        return S_OK;
    }

    bool Start(IMFMediaEventGenerator* gen) {
        if (!gen) return false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.clear();
            stopped_.store(false, std::memory_order_release);
        }
        return SUCCEEDED(gen->BeginGetEvent(this, gen));
    }

    void Stop() {
        stopped_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.clear();
        }
        cv_.notify_all();
    }

    bool WaitForNeedInput(size_t& need_input_count,
                          std::chrono::milliseconds timeout,
                          const std::function<void()>& on_have_output) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (need_input_count == 0) {
            MediaEventType next_ev = MEUnknown;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (events_.empty()) {
                    if (!cv_.wait_until(lock, deadline, [this] {
                            return stopped_.load(std::memory_order_acquire) || !events_.empty();
                        })) {
                        return false;
                    }
                }
                if (stopped_.load(std::memory_order_acquire)) return false;
                next_ev = events_.front();
                events_.pop_front();
            }
            if (next_ev == METransformNeedInput) {
                ++need_input_count;
            } else if (next_ev == METransformHaveOutput) {
                on_have_output();
            } else if (next_ev == MEError) {
                return false;
            }
        }
        (void)DrainEvents(need_input_count, on_have_output, std::chrono::milliseconds(0));
        return true;
    }

    bool DrainEvents(size_t& need_input_count,
                     const std::function<void()>& on_have_output,
                     std::chrono::milliseconds wait_for_output = std::chrono::milliseconds(0)) {
        bool produced_output = false;
        if (wait_for_output.count() > 0) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (events_.empty() && !stopped_.load(std::memory_order_acquire)) {
                (void)cv_.wait_for(lock, wait_for_output, [this] {
                    return stopped_.load(std::memory_order_acquire) || !events_.empty();
                });
            }
        }
        for (int spin = 0; spin < 64; ++spin) {
            MediaEventType next_ev = MEUnknown;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (events_.empty() || stopped_.load(std::memory_order_acquire)) break;
                next_ev = events_.front();
                events_.pop_front();
            }
            if (next_ev == METransformNeedInput) {
                ++need_input_count;
            } else if (next_ev == METransformHaveOutput) {
                on_have_output();
                produced_output = true;
            }
        }
        return produced_output;
    }

private:
    ~MfAsyncEventPump() = default;

    std::atomic<LONG> ref_count_{1};
    std::atomic<bool> stopped_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<MediaEventType> events_;
};

template <typename T>
void PushPendingWithCap(std::deque<T>& queue, const T& item, size_t cap = 64) {
    while (queue.size() >= cap) {
        queue.pop_front();
    }
    queue.push_back(item);
}

template <typename T>
T ConsumePendingByPts(std::deque<T>& queue, int64_t pts_100ns) {
    if (queue.empty()) return T{};
    if (pts_100ns >= 0) {
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            if (std::abs(it->pts_100ns - pts_100ns) <= 10'000LL) {
                T matched = *it;
                queue.erase(queue.begin(), std::next(it));
                return matched;
            }
        }
    }
    T front = queue.front();
    queue.pop_front();
    return front;
}

int WinCodecPriorityRank(const ::webrtc::SdpVideoFormat& fmt, bool prefer_hw_codecs) {
    if (!prefer_hw_codecs) return 5;
    std::string upper = fmt.name;
    for (char& ch : upper) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    if (upper == "RTX" || upper == "RED" || upper == "ULPFEC" || upper == "FLEXFEC-03") {
        return 100;
    }
    if (upper == "H264") {
        auto it = fmt.parameters.find("profile-level-id");
        if (it != fmt.parameters.end()) {
            const std::string& plid = it->second;
            if (plid.rfind("640c", 0) == 0 || plid.rfind("6400", 0) == 0) return 0;
            if (plid.rfind("42e0", 0) == 0) return 1;
        }
        return 2;
    }
    if (upper == "H265" || upper == "HEVC") return 3;
    if (upper == "VP9") return 4;
    if (upper == "VP8") return 5;
    if (upper == "AV1") return 6;
    return 10;
}

enum class MfCodecKind {
    kH264,
    kH265,
    kAv1,
};

struct MfCodecDescriptor {
    MfCodecKind kind;
    ::webrtc::VideoCodecType webrtc_type;
    const char* sdp_name;
    GUID subtype;
    const char* hw_fallback_label;
    const char* sw_fallback_label;
    bool hw_only;
};

// Avoid depending on Windows 11 SDK macro availability for MFVideoFormat_AV1 ('AV01').
constexpr GUID kMfVideoFormatAv1 = {
    0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

const MfCodecDescriptor& GetMfCodecDescriptor(MfCodecKind kind) {
    static const MfCodecDescriptor kH264Desc{
        MfCodecKind::kH264,
        ::webrtc::kVideoCodecH264,
        "H264",
        MFVideoFormat_H264,
        "Hardware H.264 MFT",
        "MediaFoundation H.264 MFT",
        /*hw_only=*/false,
    };
    static const MfCodecDescriptor kH265Desc{
        MfCodecKind::kH265,
        ::webrtc::kVideoCodecH265,
        "H265",
        MFVideoFormat_HEVC,
        "Hardware HEVC MFT",
        "MediaFoundation HEVC MFT",
        /*hw_only=*/false,
    };
    static const MfCodecDescriptor kAv1Desc{
        MfCodecKind::kAv1,
        ::webrtc::kVideoCodecAV1,
        "AV1",
        kMfVideoFormatAv1,
        "Hardware AV1 MFT",
        "MediaFoundation AV1 MFT",
        /*hw_only=*/true,
    };
    switch (kind) {
        case MfCodecKind::kH264: return kH264Desc;
        case MfCodecKind::kH265: return kH265Desc;
        case MfCodecKind::kAv1: return kAv1Desc;
    }
    return kH264Desc;
}

std::optional<MfCodecKind> ParseMfCodecKind(const ::webrtc::SdpVideoFormat& fmt) {
    if (absl::EqualsIgnoreCase(fmt.name, "H264")) return MfCodecKind::kH264;
    if (absl::EqualsIgnoreCase(fmt.name, "H265") || absl::EqualsIgnoreCase(fmt.name, "HEVC")) {
        return MfCodecKind::kH265;
    }
    if (absl::EqualsIgnoreCase(fmt.name, "AV1")) return MfCodecKind::kAv1;
    return std::nullopt;
}

UINT32 MapH264ProfileToMf(const ::webrtc::SdpVideoFormat& fmt) {
    if (const auto parsed = ::webrtc::ParseSdpForH264ProfileLevelId(fmt.parameters)) {
        switch (parsed->profile) {
            case ::webrtc::H264Profile::kProfileConstrainedHigh:
            case ::webrtc::H264Profile::kProfileHigh:
                return eAVEncH264VProfile_High;
            case ::webrtc::H264Profile::kProfileMain:
                return eAVEncH264VProfile_Main;
            case ::webrtc::H264Profile::kProfileBaseline:
                return eAVEncH264VProfile_Base;
            case ::webrtc::H264Profile::kProfileConstrainedBaseline:
            case ::webrtc::H264Profile::kProfilePredictiveHigh444:
                return eAVEncH264VProfile_ConstrainedBase;
        }
    }
    return eAVEncH264VProfile_ConstrainedBase;
}

struct MftCandidate {
    ComPtr<IMFActivate> activate;
    std::string friendly_name;
    bool is_hardware{false};
};

struct MftProbeInfo {
    std::string name;
    bool is_hardware{false};
    bool available() const noexcept { return !name.empty(); }
};

void AppendMftCandidates(const GUID& category,
                         const GUID& subtype,
                         bool is_input_compressed,
                         UINT32 flags,
                         bool is_hardware,
                         const MfCodecDescriptor& desc,
                         std::vector<MftCandidate>& out) {
    MFT_REGISTER_TYPE_INFO type_info{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT hr = ::MFTEnumEx(
        category,
        flags,
        is_input_compressed ? &type_info : nullptr,
        is_input_compressed ? nullptr : &type_info,
        &activates,
        &count);
    if (FAILED(hr) || !activates) {
        if (activates) ::CoTaskMemFree(activates);
        return;
    }
    for (UINT32 i = 0; i < count; ++i) {
        if (activates[i]) {
            MftCandidate cand;
            cand.activate = activates[i];
            cand.friendly_name = ReadActivateFriendlyName(activates[i]);
            if (cand.friendly_name.empty()) {
                cand.friendly_name = is_hardware ? desc.hw_fallback_label : desc.sw_fallback_label;
            }
            cand.is_hardware = is_hardware;
            out.push_back(std::move(cand));
            activates[i]->Release();
        }
    }
    ::CoTaskMemFree(activates);
}

std::vector<MftCandidate> EnumerateMftCandidates(MfCodecKind kind, bool is_encoder, bool prefer_hw) {
    const auto& desc = GetMfCodecDescriptor(kind);
    if (desc.hw_only && !prefer_hw) {
        return {};
    }
    ComMtaScope com;
    std::vector<MftCandidate> candidates;
    if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        return candidates;
    }
    const GUID& category = is_encoder ? MFT_CATEGORY_VIDEO_ENCODER : MFT_CATEGORY_VIDEO_DECODER;
    const bool is_input_compressed = !is_encoder;
    if (prefer_hw) {
        AppendMftCandidates(
            category,
            desc.subtype,
            is_input_compressed,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            /*is_hardware=*/true,
            desc,
            candidates);
    }
    if (!desc.hw_only) {
        AppendMftCandidates(
            category,
            desc.subtype,
            is_input_compressed,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            /*is_hardware=*/false,
            desc,
            candidates);
    }
    ::MFShutdown();
    return candidates;
}

MftProbeInfo ProbeFirstMft(MfCodecKind kind, bool is_encoder, bool prefer_hw) {
    auto candidates = EnumerateMftCandidates(kind, is_encoder, prefer_hw);
    if (candidates.empty()) return {};
    return {std::move(candidates[0].friendly_name), candidates[0].is_hardware};
}

// Inspects an AV1 low-overhead OBU stream to check whether an OBU_SEQUENCE_HEADER (type 1) is present.
bool Av1StreamHasSequenceHeaderObu(const uint8_t* data, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        const uint8_t hdr = data[pos++];
        if ((hdr & 0x80) != 0) break;  // obu_forbidden_bit must be 0
        const uint8_t obu_type = (hdr >> 3) & 0x0F;
        const bool has_ext = (hdr & 0x04) != 0;
        const bool has_size = (hdr & 0x02) != 0;
        if (obu_type == 1) return true;
        if (has_ext) {
            if (pos >= len) break;
            ++pos;
        }
        if (!has_size) break;
        uint64_t obu_size = 0;
        bool valid_leb = false;
        for (int b = 0; b < 8 && pos < len; ++b) {
            const uint8_t byte = data[pos++];
            obu_size |= static_cast<uint64_t>(byte & 0x7F) << (7 * b);
            if ((byte & 0x80) == 0) {
                valid_leb = true;
                break;
            }
        }
        if (!valid_leb || obu_size > len - pos) break;
        pos += static_cast<size_t>(obu_size);
    }
    return false;
}

ComPtr<IDXGIAdapter1> FindAdapterForMft(IMFActivate* activate) {
    if (!activate) return nullptr;
    UINT64 luid_val = 0;
    if (FAILED(activate->GetUINT64(MFT_ENUM_ADAPTER_LUID, &luid_val))) {
        return nullptr;
    }
    LUID target_luid{};
    std::memcpy(&target_luid, &luid_val, sizeof(target_luid));
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return nullptr;
    }
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
            desc.AdapterLuid.LowPart == target_luid.LowPart &&
            desc.AdapterLuid.HighPart == target_luid.HighPart) {
            return adapter;
        }
    }
    return nullptr;
}

std::vector<uint8_t> ExtractSequenceHeaderFromMediaType(IMFMediaType* media_type) {
    if (!media_type) return {};
    UINT32 blob_size = 0;
    if (FAILED(media_type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blob_size)) || blob_size == 0) {
        return {};
    }
    std::vector<uint8_t> header(blob_size);
    if (FAILED(media_type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), blob_size, &blob_size))) {
        return {};
    }
    header.resize(blob_size);
    return header;
}

class WinMfVideoEncoder final : public ::webrtc::VideoEncoder {
public:
    WinMfVideoEncoder(MfCodecKind kind,
                      ::webrtc::SdpVideoFormat format,
                      bool prefer_hw_codecs,
                      bool has_sw_fallback)
        : kind_(kind),
          desc_(GetMfCodecDescriptor(kind)),
          format_(std::move(format)),
          prefer_hw_codecs_(prefer_hw_codecs),
          has_sw_fallback_(has_sw_fallback) {
        auto probe = ProbeFirstMft(kind_, /*is_encoder=*/true, prefer_hw_codecs_);
        adapter_name_ = std::move(probe.name);
        is_hardware_ = probe.is_hardware;
    }

    ~WinMfVideoEncoder() override {
        Release();
    }

    void SetFecControllerOverride(::webrtc::FecControllerOverride*) override {}

    int32_t InitEncode(const ::webrtc::VideoCodec* codec_settings,
                       int32_t number_of_cores,
                       size_t max_payload_size) override {
        Settings settings(Capabilities(false), number_of_cores, max_payload_size);
        return InitEncode(codec_settings, settings);
    }

    int InitEncode(const ::webrtc::VideoCodec* codec_settings,
                   const VideoEncoder::Settings& /*settings*/) override {
        if (!codec_settings || codec_settings->codecType != desc_.webrtc_type ||
            codec_settings->width == 0 || codec_settings->height == 0) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }
        if ((codec_settings->width & 1) != 0 || (codec_settings->height & 1) != 0) {
            return FailCode();
        }
        if (codec_settings->numberOfSimulcastStreams > 1) {
            return WEBRTC_VIDEO_CODEC_ERR_SIMULCAST_PARAMETERS_NOT_SUPPORTED;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        ReleaseLocked();

        ComMtaScope com;
        if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return FailCode();
        }
        mf_started_ = true;

        if (!CreateAndConfigureMftLocked(*codec_settings)) {
            ReleaseLocked();
            return FailCode();
        }

        width_ = codec_settings->width;
        height_ = codec_settings->height;
        fps_ = std::max<uint32_t>(1, codec_settings->maxFramerate > 0 ? codec_settings->maxFramerate : 30);
        target_bitrate_bps_ = std::max<uint32_t>(
            150'000,
            (codec_settings->startBitrate > 0 ? codec_settings->startBitrate : 2'000) * 1000u);
        next_pts_100ns_ = 0;
        consecutive_async_drain_misses_ = 0;
        pending_frames_.clear();
        initialized_ = true;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t RegisterEncodeCompleteCallback(::webrtc::EncodedImageCallback* callback) override {
        std::lock_guard<std::mutex> lock(mutex_);
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ReleaseLocked();
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Encode(const ::webrtc::VideoFrame& frame,
                   const std::vector<::webrtc::VideoFrameType>* frame_types) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || !transform_ || !callback_) {
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        }
        if (frame.width() != static_cast<int>(width_) || frame.height() != static_cast<int>(height_)) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }

        ComMtaScope com;

        if (frame_types) {
            for (const auto ft : *frame_types) {
                if (ft == ::webrtc::VideoFrameType::kVideoFrameKey) {
                    ForceKeyFrameLocked();
                    break;
                }
            }
        }

        const LONGLONG dur_100ns =
            10'000'000LL / static_cast<LONGLONG>(std::max<uint32_t>(1, fps_));
        const LONGLONG pts_100ns = next_pts_100ns_;
        next_pts_100ns_ += dur_100ns;
        ComPtr<IMFSample> input_sample = CreateInputSampleLocked(frame, pts_100ns, dur_100ns);
        if (!input_sample) {
            return WEBRTC_VIDEO_CODEC_ERROR;
        }

        PendingFrameMeta meta;
        meta.pts_100ns = pts_100ns;
        meta.rtp_timestamp = frame.rtp_timestamp();
        meta.capture_time_ms = frame.render_time_ms();
        meta.ntp_time_ms = frame.ntp_time_ms();
        meta.width = static_cast<uint32_t>(frame.width());
        meta.height = static_cast<uint32_t>(frame.height());
        meta.rotation = frame.rotation();
        meta.encode_start_ms = frame.render_time_ms();
        PushPendingWithCap(pending_frames_, meta);

        HRESULT hr = S_OK;
        if (is_async_) {
            if (!WaitForAsyncNeedInputAndDrainOutputsLocked()) {
                pending_frames_.pop_back();
                return FailCode();
            }
            hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            if (FAILED(hr)) {
                pending_frames_.pop_back();
                return FailCode();
            }
            if (need_input_count_ > 0) --need_input_count_;
            const auto wait_budget =
                (consecutive_async_drain_misses_ < 2) ? std::chrono::milliseconds(2)
                                                      : std::chrono::milliseconds(0);
            if (!DrainAsyncOutputsLocked(wait_budget)) {
                ++consecutive_async_drain_misses_;
            } else {
                consecutive_async_drain_misses_ = 0;
            }
        } else {
            hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                DrainSyncOutputsLocked();
                hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            }
            if (FAILED(hr)) {
                pending_frames_.pop_back();
                return FailCode();
            }
            DrainSyncOutputsLocked();
        }

        return WEBRTC_VIDEO_CODEC_OK;
    }

    void SetRates(const RateControlParameters& parameters) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || !codec_api_) return;

        const uint32_t sum_bps = parameters.bitrate.get_sum_bps();
        if (sum_bps > 0 && sum_bps != target_bitrate_bps_) {
            target_bitrate_bps_ = sum_bps;
            VARIANT v;
            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = target_bitrate_bps_;
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            ::VariantClear(&v);
        }
        if (parameters.framerate_fps > 0.5) {
            fps_ = static_cast<uint32_t>(parameters.framerate_fps + 0.5);
        }
    }

    EncoderInfo GetEncoderInfo() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        EncoderInfo info;
        const std::string prefix = is_hardware_ ? "MediaFoundation-HW" : "MediaFoundation-SW";
        info.implementation_name = adapter_name_.empty()
            ? prefix
            : (prefix + " (" + adapter_name_ + ")");
        info.is_hardware_accelerated = is_hardware_;
        info.supports_native_handle = false;
        info.has_trusted_rate_controller = false;
        info.requested_resolution_alignment = 2;
        info.scaling_settings = ScalingSettings(24, 37);
        info.preferred_pixel_formats = {
            ::webrtc::VideoFrameBuffer::Type::kNV12,
            ::webrtc::VideoFrameBuffer::Type::kI420,
        };
        info.supports_simulcast = false;
        return info;
    }

private:
    int32_t FailCode() const noexcept {
        return has_sw_fallback_ ? WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE : WEBRTC_VIDEO_CODEC_ERROR;
    }

    struct PendingFrameMeta {
        int64_t pts_100ns{-1};
        uint32_t rtp_timestamp{0};
        int64_t capture_time_ms{0};
        int64_t ntp_time_ms{0};
        uint32_t width{0};
        uint32_t height{0};
        ::webrtc::VideoRotation rotation{::webrtc::kVideoRotation_0};
        int64_t encode_start_ms{0};
    };

    struct PooledInputSample {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        size_t capacity{0};
    };

    void ReleaseLocked() {
        if (async_pump_) {
            async_pump_->Stop();
            async_pump_.Reset();
        }
        if (transform_) {
            (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            (void)transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        event_gen_.Reset();
        codec_api_.Reset();
        transform_.Reset();
        if (activate_) {
            (void)activate_->ShutdownObject();
            activate_.Reset();
        }
        dxgi_manager_.Reset();
        d3d_context_.Reset();
        d3d_device_.Reset();
        if (mf_started_) {
            ::MFShutdown();
            mf_started_ = false;
        }
        is_async_ = false;
        input_is_nv12_ = true;
        need_input_count_ = 0;
        next_pts_100ns_ = 0;
        consecutive_async_drain_misses_ = 0;
        input_sample_pool_.clear();
        pending_frames_.clear();
        seq_header_.clear();
        initialized_ = false;
    }

    void ResetMftAttemptLocked() {
        if (async_pump_) {
            async_pump_->Stop();
            async_pump_.Reset();
        }
        event_gen_.Reset();
        codec_api_.Reset();
        transform_.Reset();
        if (activate_) {
            (void)activate_->ShutdownObject();
            activate_.Reset();
        }
        dxgi_manager_.Reset();
        d3d_context_.Reset();
        d3d_device_.Reset();
        is_async_ = false;
        input_is_nv12_ = true;
        input_stream_id_ = 0;
        output_stream_id_ = 0;
        input_sample_pool_.clear();
        seq_header_.clear();
    }

    bool TryConfigureCandidateLocked(const MftCandidate& cand,
                                     const ::webrtc::VideoCodec& codec_settings,
                                     bool use_d3d) {
        ResetMftAttemptLocked();
        if (!cand.activate) return false;

        ComPtr<IMFTransform> candidate;
        if (FAILED(cand.activate->ActivateObject(IID_PPV_ARGS(&candidate))) || !candidate) {
            return false;
        }
        activate_ = cand.activate;
        transform_ = candidate;
        adapter_name_ = cand.friendly_name;
        is_hardware_ = cand.is_hardware;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(transform_->GetAttributes(&attrs)) && attrs) {
            UINT32 async_val = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_val)) && async_val != 0) {
                if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
                    return false;
                }
                if (FAILED(transform_.As(&event_gen_)) || !event_gen_) {
                    return false;
                }
                ComPtr<MfAsyncEventPump> pump;
                pump.Attach(new MfAsyncEventPump());
                if (!pump->Start(event_gen_.Get())) {
                    return false;
                }
                async_pump_ = std::move(pump);
                is_async_ = true;
            }
        }

        DWORD in_count = 0;
        DWORD out_count = 0;
        if (SUCCEEDED(transform_->GetStreamCount(&in_count, &out_count)) && in_count > 0 && out_count > 0) {
            std::vector<DWORD> in_ids(in_count);
            std::vector<DWORD> out_ids(out_count);
            if (SUCCEEDED(transform_->GetStreamIDs(in_count, in_ids.data(), out_count, out_ids.data()))) {
                input_stream_id_ = in_ids[0];
                output_stream_id_ = out_ids[0];
            }
        }

        if (use_d3d && cand.is_hardware) {
            UINT create_flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
            ComPtr<IDXGIAdapter1> matched_adapter = FindAdapterForMft(cand.activate.Get());
            const D3D_DRIVER_TYPE drv_type =
                matched_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
            if (SUCCEEDED(::D3D11CreateDevice(matched_adapter.Get(), drv_type, nullptr,
                                              create_flags, nullptr, 0, D3D11_SDK_VERSION,
                                              &d3d_device_, &level, &d3d_context_)) &&
                d3d_device_) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(d3d_device_.As(&mt)) && mt) {
                    mt->SetMultithreadProtected(TRUE);
                }
                UINT reset_token = 0;
                if (SUCCEEDED(::MFCreateDXGIDeviceManager(&reset_token, &dxgi_manager_)) && dxgi_manager_) {
                    if (SUCCEEDED(dxgi_manager_->ResetDevice(d3d_device_.Get(), reset_token))) {
                        (void)transform_->ProcessMessage(
                            MFT_MESSAGE_SET_D3D_MANAGER,
                            reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get()));
                    }
                }
            }
        }

        const uint32_t fps = std::max<uint32_t>(
            1, codec_settings.maxFramerate > 0 ? codec_settings.maxFramerate : 30);
        const uint32_t start_bps = std::max<uint32_t>(
            150'000,
            (codec_settings.startBitrate > 0 ? codec_settings.startBitrate : 2'000) * 1000u);

        // Configure Output MediaType first (required by MF encoders).
        ComPtr<IMFMediaType> out_type;
        if (FAILED(::MFCreateMediaType(&out_type)) || !out_type) return false;
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, desc_.subtype);
        out_type->SetUINT32(MF_MT_AVG_BITRATE, start_bps);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ::MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, codec_settings.width, codec_settings.height);
        ::MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, fps, 1);
        ::MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        HRESULT hr = E_FAIL;
        if (kind_ == MfCodecKind::kH264) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, MapH264ProfileToMf(format_));
            hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            if (FAILED(hr)) {
                out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
                hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            }
            if (FAILED(hr)) {
                out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
                hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            }
            if (FAILED(hr)) {
                (void)out_type->DeleteItem(MF_MT_MPEG2_PROFILE);
                hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            }
        } else if (kind_ == MfCodecKind::kH265) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
            hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            if (FAILED(hr)) {
                (void)out_type->DeleteItem(MF_MT_MPEG2_PROFILE);
                hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            }
        } else {
            hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
        }
        if (FAILED(hr)) return false;

        // Configure Input MediaType (prefer NV12, fallback IYUV).
        auto try_set_input = [&](const GUID& subtype) -> bool {
            ComPtr<IMFMediaType> in_type;
            if (FAILED(::MFCreateMediaType(&in_type)) || !in_type) return false;
            in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_type->SetGUID(MF_MT_SUBTYPE, subtype);
            in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, codec_settings.width);
            ::MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, codec_settings.width, codec_settings.height);
            ::MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, fps, 1);
            ::MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            return SUCCEEDED(transform_->SetInputType(input_stream_id_, in_type.Get(), 0));
        };

        if (try_set_input(MFVideoFormat_NV12)) {
            input_is_nv12_ = true;
        } else if (try_set_input(MFVideoFormat_IYUV)) {
            input_is_nv12_ = false;
        } else {
            return false;
        }

        ComPtr<IMFMediaType> current_out;
        if (SUCCEEDED(transform_->GetOutputCurrentType(output_stream_id_, &current_out)) && current_out) {
            seq_header_ = ExtractSequenceHeaderFromMediaType(current_out.Get());
        }

        if (SUCCEEDED(transform_.As(&codec_api_)) && codec_api_) {
            VARIANT v;
            ::VariantInit(&v);
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            (void)codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            ::VariantClear(&v);

            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = 0;
            (void)codec_api_->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
            ::VariantClear(&v);

            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = eAVEncCommonRateControlMode_CBR;
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            ::VariantClear(&v);

            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = start_bps;
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            ::VariantClear(&v);

            const int kf_interval =
                (kind_ == MfCodecKind::kH264 && codec_settings.H264().keyFrameInterval > 0)
                    ? codec_settings.H264().keyFrameInterval
                    : static_cast<int>(fps * 3);
            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = static_cast<ULONG>(std::max(1, kf_interval));
            (void)codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
            ::VariantClear(&v);
        }

        if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) ||
            FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
            return false;
        }
        return true;
    }

    bool CreateAndConfigureMftLocked(const ::webrtc::VideoCodec& codec_settings) {
        const auto candidates = EnumerateMftCandidates(kind_, /*is_encoder=*/true, prefer_hw_codecs_);
        for (const auto& cand : candidates) {
            if (cand.is_hardware && TryConfigureCandidateLocked(cand, codec_settings, /*use_d3d=*/true)) {
                return true;
            }
            if (TryConfigureCandidateLocked(cand, codec_settings, /*use_d3d=*/false)) {
                return true;
            }
        }
        ResetMftAttemptLocked();
        return false;
    }

    void ForceKeyFrameLocked() {
        if (!codec_api_) return;
        VARIANT v;
        ::VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = 1;
        (void)codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        ::VariantClear(&v);
    }

    bool AcquirePooledInputSampleLocked(size_t total_bytes,
                                         ComPtr<IMFSample>* out_sample,
                                         ComPtr<IMFMediaBuffer>* out_buffer) {
        for (auto& entry : input_sample_pool_) {
            if (entry.sample && entry.buffer && entry.capacity >= total_bytes) {
                entry.sample->AddRef();
                const ULONG refs = entry.sample->Release();
                if (refs == 1) {
                    entry.buffer->AddRef();
                    const ULONG buf_refs = entry.buffer->Release();
                    // Pool owns 1 ref on buffer plus 1 ref held by IMFSample == 2.
                    if (buf_refs <= 2) {
                        *out_sample = entry.sample;
                        *out_buffer = entry.buffer;
                        return true;
                    }
                }
            }
        }
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(::MFCreateMemoryBuffer(static_cast<DWORD>(total_bytes), &buf)) || !buf) {
            return false;
        }
        ComPtr<IMFSample> sample;
        if (FAILED(::MFCreateSample(&sample)) || !sample) {
            return false;
        }
        sample->AddBuffer(buf.Get());
        if (input_sample_pool_.size() < 4) {
            input_sample_pool_.push_back(PooledInputSample{sample, buf, total_bytes});
        }
        *out_sample = std::move(sample);
        *out_buffer = std::move(buf);
        return true;
    }

    ComPtr<IMFSample> CreateInputSampleLocked(const ::webrtc::VideoFrame& frame,
                                              LONGLONG pts_100ns,
                                              LONGLONG dur_100ns) {
        const size_t w = width_;
        const size_t h = height_;
        const size_t y_bytes = w * h;
        const size_t uv_bytes = (w * h) / 2;
        const size_t total_bytes = y_bytes + uv_bytes;

        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        if (!AcquirePooledInputSampleLocked(total_bytes, &sample, &buffer)) {
            return nullptr;
        }

        BYTE* dst = nullptr;
        DWORD max_len = 0;
        if (FAILED(buffer->Lock(&dst, &max_len, nullptr)) || !dst || max_len < total_bytes) {
            if (dst) buffer->Unlock();
            return nullptr;
        }

        const auto fb = frame.video_frame_buffer();
        if (input_is_nv12_) {
            if (fb->type() == ::webrtc::VideoFrameBuffer::Type::kNV12) {
                const auto* nv12 = fb->GetNV12();
                libyuv::CopyPlane(nv12->DataY(), nv12->StrideY(),
                                  dst, static_cast<int>(w),
                                  static_cast<int>(w), static_cast<int>(h));
                libyuv::CopyPlane(nv12->DataUV(), nv12->StrideUV(),
                                  dst + y_bytes, static_cast<int>(w),
                                  static_cast<int>(w), static_cast<int>((h + 1) / 2));
            } else {
                const auto i420 = fb->ToI420();
                if (!i420) {
                    buffer->Unlock();
                    return nullptr;
                }
                libyuv::I420ToNV12(i420->DataY(), i420->StrideY(),
                                   i420->DataU(), i420->StrideU(),
                                   i420->DataV(), i420->StrideV(),
                                   dst, static_cast<int>(w),
                                   dst + y_bytes, static_cast<int>(w),
                                   static_cast<int>(w), static_cast<int>(h));
            }
        } else {
            const auto i420 = fb->ToI420();
            if (!i420) {
                buffer->Unlock();
                return nullptr;
            }
            const size_t chroma_w = (w + 1) / 2;
            const size_t chroma_h = (h + 1) / 2;
            libyuv::CopyPlane(i420->DataY(), i420->StrideY(),
                              dst, static_cast<int>(w),
                              static_cast<int>(w), static_cast<int>(h));
            libyuv::CopyPlane(i420->DataU(), i420->StrideU(),
                              dst + y_bytes, static_cast<int>(chroma_w),
                              static_cast<int>(chroma_w), static_cast<int>(chroma_h));
            libyuv::CopyPlane(i420->DataV(), i420->StrideV(),
                              dst + y_bytes + chroma_w * chroma_h, static_cast<int>(chroma_w),
                              static_cast<int>(chroma_w), static_cast<int>(chroma_h));
        }

        buffer->Unlock();
        buffer->SetCurrentLength(static_cast<DWORD>(total_bytes));

        sample->SetSampleTime(pts_100ns);
        sample->SetSampleDuration(dur_100ns);
        return sample;
    }

    bool WaitForAsyncNeedInputAndDrainOutputsLocked() {
        if (!async_pump_) return false;
        return async_pump_->WaitForNeedInput(
            need_input_count_,
            std::chrono::milliseconds(150),
            [this]() { (void)PullSingleOutputLocked(); });
    }

    bool DrainAsyncOutputsLocked(std::chrono::milliseconds wait_budget) {
        if (!async_pump_) return false;
        return async_pump_->DrainEvents(
            need_input_count_,
            [this]() { (void)PullSingleOutputLocked(); },
            wait_budget);
    }

    void DrainSyncOutputsLocked() {
        for (int i = 0; i < 16; ++i) {
            if (!PullSingleOutputLocked()) break;
        }
    }

    bool PullSingleOutputLocked() {
        for (int change = 0; change < 4; ++change) {
            MFT_OUTPUT_STREAM_INFO stream_info{};
            (void)transform_->GetOutputStreamInfo(output_stream_id_, &stream_info);
            const bool mft_allocates =
                (stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

            ComPtr<IMFSample> local_sample;
            MFT_OUTPUT_DATA_BUFFER out_buf{};
            out_buf.dwStreamID = output_stream_id_;
            if (!mft_allocates) {
                if (FAILED(::MFCreateSample(&local_sample)) || !local_sample) return false;
                ComPtr<IMFMediaBuffer> mem;
                const DWORD min_floor = std::max<DWORD>(256 * 1024, width_ * height_);
                const DWORD alloc_sz = std::max<DWORD>(stream_info.cbSize, min_floor);
                if (FAILED(::MFCreateMemoryBuffer(alloc_sz, &mem)) || !mem) return false;
                local_sample->AddBuffer(mem.Get());
                out_buf.pSample = local_sample.Get();
            }

            DWORD status = 0;
            const HRESULT hr = transform_->ProcessOutput(0, 1, &out_buf, &status);
            if (out_buf.pEvents) out_buf.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (mft_allocates && out_buf.pSample) out_buf.pSample->Release();
                ComPtr<IMFMediaType> new_out;
                if (FAILED(transform_->GetOutputAvailableType(output_stream_id_, 0, &new_out)) || !new_out ||
                    FAILED(transform_->SetOutputType(output_stream_id_, new_out.Get(), 0))) {
                    return false;
                }
                auto hdr = ExtractSequenceHeaderFromMediaType(new_out.Get());
                if (!hdr.empty()) {
                    seq_header_ = std::move(hdr);
                }
                continue;
            }
            if (FAILED(hr) || !out_buf.pSample) {
                if (mft_allocates && out_buf.pSample) out_buf.pSample->Release();
                return false;
            }

            ComPtr<IMFSample> output_sample;
            if (mft_allocates) {
                output_sample.Attach(out_buf.pSample);
            } else {
                output_sample = local_sample;
            }

            EmitEncodedSampleLocked(output_sample.Get());
            return true;
        }
        return false;
    }

    void EmitEncodedSampleLocked(IMFSample* sample) {
        if (!sample || !callback_) return;
        ComPtr<IMFMediaBuffer> contiguous;
        if (FAILED(sample->ConvertToContiguousBuffer(&contiguous)) || !contiguous) return;

        BYTE* data = nullptr;
        DWORD cur_len = 0;
        if (FAILED(contiguous->Lock(&data, nullptr, &cur_len)) || !data || cur_len == 0) {
            if (data) contiguous->Unlock();
            return;
        }

        UINT32 clean_point = 0;
        (void)sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point);
        bool is_key = (clean_point != 0);
        bool has_param_header = false;
        bool can_prepend_seq_header = !seq_header_.empty();

        if (kind_ == MfCodecKind::kH264) {
            const auto nalus = ::webrtc::H264::FindNaluIndices(
                std::span<const uint8_t>(data, static_cast<size_t>(cur_len)));
            for (const auto& nalu : nalus) {
                if (nalu.payload_start_offset < cur_len) {
                    const auto nalu_type = ::webrtc::H264::ParseNaluType(data[nalu.payload_start_offset]);
                    if (nalu_type == ::webrtc::H264::kIdr) {
                        is_key = true;
                    } else if (nalu_type == ::webrtc::H264::kSps) {
                        has_param_header = true;
                    }
                }
            }
        } else if (kind_ == MfCodecKind::kH265) {
            const auto nalus = ::webrtc::H265::FindNaluIndices(
                std::span<const uint8_t>(data, static_cast<size_t>(cur_len)));
            for (const auto& nalu : nalus) {
                if (nalu.payload_start_offset < cur_len) {
                    const auto nalu_type = ::webrtc::H265::ParseNaluType(data[nalu.payload_start_offset]);
                    if (nalu_type == ::webrtc::H265::kIdrWRadl ||
                        nalu_type == ::webrtc::H265::kIdrNLp ||
                        nalu_type == ::webrtc::H265::kCra ||
                        nalu_type == ::webrtc::H265::kBlaWLp ||
                        nalu_type == ::webrtc::H265::kBlaWRadl ||
                        nalu_type == ::webrtc::H265::kBlaNLp ||
                        nalu_type == ::webrtc::H265::kRsvIrapVcl23) {
                        is_key = true;
                    } else if (nalu_type == ::webrtc::H265::kSps) {
                        has_param_header = true;
                    }
                }
            }
        } else if (kind_ == MfCodecKind::kAv1) {
            has_param_header = Av1StreamHasSequenceHeaderObu(data, static_cast<size_t>(cur_len));
            if (has_param_header) {
                is_key = true;
            }
            // Only prepend if MF_MT_MPEG_SEQUENCE_HEADER contains a raw OBU_SEQUENCE_HEADER (not av1C).
            can_prepend_seq_header =
                !seq_header_.empty() && (seq_header_[0] & 0xFA) == 0x0A;
        }

        ::webrtc::EncodedImage encoded;
        if (is_key && !has_param_header && can_prepend_seq_header) {
            std::vector<uint8_t> combined;
            combined.reserve(seq_header_.size() + static_cast<size_t>(cur_len));
            combined.insert(combined.end(), seq_header_.begin(), seq_header_.end());
            combined.insert(combined.end(), data, data + cur_len);
            encoded.SetEncodedData(::webrtc::EncodedImageBuffer::Create(combined.data(), combined.size()));
        } else {
            encoded.SetEncodedData(::webrtc::EncodedImageBuffer::Create(data, static_cast<size_t>(cur_len)));
        }
        contiguous->Unlock();

        LONGLONG out_pts_100ns = -1;
        (void)sample->GetSampleTime(&out_pts_100ns);
        const PendingFrameMeta meta = ConsumePendingByPts(pending_frames_, out_pts_100ns);
        encoded.SetRtpTimestamp(meta.rtp_timestamp);
        encoded.capture_time_ms_ = meta.capture_time_ms;
        encoded.ntp_time_ms_ = meta.ntp_time_ms;
        encoded._encodedWidth = meta.width > 0 ? meta.width : width_;
        encoded._encodedHeight = meta.height > 0 ? meta.height : height_;
        encoded.rotation_ = meta.rotation;
        encoded.set_frame_type(is_key ? ::webrtc::VideoFrameType::kVideoFrameKey
                                      : ::webrtc::VideoFrameType::kVideoFrameDelta);

        ::webrtc::CodecSpecificInfo info;
        std::memset(&info.codecSpecific, 0, sizeof(info.codecSpecific));
        info.codecType = desc_.webrtc_type;
        info.end_of_picture = true;
        if (kind_ == MfCodecKind::kH264) {
            info.codecSpecific.H264.packetization_mode = ::webrtc::H264PacketizationMode::NonInterleaved;
            info.codecSpecific.H264.temporal_idx = ::webrtc::kNoTemporalIdx;
            info.codecSpecific.H264.idr_frame = is_key;
            info.codecSpecific.H264.base_layer_sync = false;
        }

        (void)callback_->OnEncodedImage(encoded, &info);
    }

    MfCodecKind kind_;
    const MfCodecDescriptor& desc_;
    ::webrtc::SdpVideoFormat format_;
    bool prefer_hw_codecs_{true};
    bool has_sw_fallback_{false};
    bool is_hardware_{false};
    std::string adapter_name_;
    mutable std::mutex mutex_;

    ::webrtc::EncodedImageCallback* callback_{nullptr};
    bool initialized_{false};
    bool mf_started_{false};
    bool is_async_{false};
    bool input_is_nv12_{true};
    DWORD input_stream_id_{0};
    DWORD output_stream_id_{0};
    size_t need_input_count_{0};
    uint32_t width_{0};
    uint32_t height_{0};
    uint32_t fps_{30};
    uint32_t target_bitrate_bps_{2'000'000};
    LONGLONG next_pts_100ns_{0};
    int consecutive_async_drain_misses_{0};
    std::vector<PooledInputSample> input_sample_pool_;
    std::deque<PendingFrameMeta> pending_frames_;
    std::vector<uint8_t> seq_header_;

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<MfAsyncEventPump> async_pump_;
    ComPtr<ICodecAPI> codec_api_;
    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
};

class WinMfVideoDecoder final : public ::webrtc::VideoDecoder {
public:
    explicit WinMfVideoDecoder(MfCodecKind kind)
        : kind_(kind),
          desc_(GetMfCodecDescriptor(kind)) {
        auto probe = ProbeFirstMft(kind_, /*is_encoder=*/false, /*prefer_hw=*/true);
        decoder_name_ = std::move(probe.name);
        is_hardware_ = probe.is_hardware;
    }

    ~WinMfVideoDecoder() override {
        Release();
    }

    bool Configure(const Settings& settings) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ReleaseLocked();

        ComMtaScope com;
        if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return false;
        }
        mf_started_ = true;

        const uint32_t init_w = settings.max_render_resolution().Valid()
            ? static_cast<uint32_t>(settings.max_render_resolution().Width())
            : 1280u;
        const uint32_t init_h = settings.max_render_resolution().Valid()
            ? static_cast<uint32_t>(settings.max_render_resolution().Height())
            : 720u;

        const auto candidates = EnumerateMftCandidates(kind_, /*is_encoder=*/false, /*prefer_hw=*/true);
        for (const auto& cand : candidates) {
            if (TryConfigureDecoderCandidateLocked(cand, init_w, init_h)) {
                configured_ = true;
                return true;
            }
        }

        ReleaseLocked();
        return false;
    }

    int32_t Decode(const ::webrtc::EncodedImage& input_image,
                   int64_t render_time_ms) override {
        return Decode(input_image, /*missing_frames=*/false, render_time_ms);
    }

    int32_t Decode(const ::webrtc::EncodedImage& input_image,
                   bool /*missing_frames*/,
                   int64_t /*render_time_ms*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!configured_ || !transform_ || !callback_) {
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        }
        if (!input_image.data() || input_image.size() == 0) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }

        ComMtaScope com;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(::MFCreateMemoryBuffer(static_cast<DWORD>(input_image.size()), &buf)) || !buf) {
            return WEBRTC_VIDEO_CODEC_ERROR;
        }
        BYTE* dst = nullptr;
        DWORD max_len = 0;
        if (FAILED(buf->Lock(&dst, &max_len, nullptr)) || !dst || max_len < input_image.size()) {
            if (dst) buf->Unlock();
            return WEBRTC_VIDEO_CODEC_ERROR;
        }
        std::memcpy(dst, input_image.data(), input_image.size());
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(input_image.size()));

        ComPtr<IMFSample> sample;
        if (FAILED(::MFCreateSample(&sample)) || !sample) {
            return WEBRTC_VIDEO_CODEC_ERROR;
        }
        sample->AddBuffer(buf.Get());
        if (input_image.frame_type() == ::webrtc::VideoFrameType::kVideoFrameKey) {
            (void)sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
        }
        const LONGLONG pts_100ns = next_pts_100ns_;
        next_pts_100ns_ += 333'333LL;
        (void)sample->SetSampleTime(pts_100ns);
        (void)sample->SetSampleDuration(333'333LL);

        PushPendingWithCap(
            pending_timestamps_,
            PendingTimestamp{pts_100ns, input_image.RtpTimestamp(), input_image.NtpTimeMs()});

        HRESULT hr = S_OK;
        if (is_async_) {
            if (!WaitForAsyncNeedInputAndDrainOutputsLocked()) {
                pending_timestamps_.pop_back();
                return WEBRTC_VIDEO_CODEC_ERROR;
            }
            hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            if (FAILED(hr)) {
                pending_timestamps_.pop_back();
                return WEBRTC_VIDEO_CODEC_ERROR;
            }
            if (need_input_count_ > 0) --need_input_count_;
            const auto wait_budget =
                (consecutive_async_drain_misses_ < 2) ? std::chrono::milliseconds(2)
                                                      : std::chrono::milliseconds(0);
            if (!DrainAsyncOutputsLocked(wait_budget)) {
                ++consecutive_async_drain_misses_;
            } else {
                consecutive_async_drain_misses_ = 0;
            }
        } else {
            hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                DrainSyncOutputsLocked();
                hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            }
            if (FAILED(hr)) {
                pending_timestamps_.pop_back();
                return WEBRTC_VIDEO_CODEC_ERROR;
            }
            DrainSyncOutputsLocked();
        }
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t RegisterDecodeCompleteCallback(::webrtc::DecodedImageCallback* callback) override {
        std::lock_guard<std::mutex> lock(mutex_);
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ReleaseLocked();
        return WEBRTC_VIDEO_CODEC_OK;
    }

    DecoderInfo GetDecoderInfo() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        DecoderInfo info;
        const std::string prefix = is_hardware_ ? "MediaFoundation-HW" : "MediaFoundation-SW";
        info.implementation_name = decoder_name_.empty()
            ? prefix
            : (prefix + " (" + decoder_name_ + ")");
        info.is_hardware_accelerated = is_hardware_;
        return info;
    }

private:
    struct PendingTimestamp {
        int64_t pts_100ns{-1};
        uint32_t rtp_timestamp{0};
        int64_t ntp_time_ms{0};
    };

    void ResetAttemptLocked() {
        if (async_pump_) {
            async_pump_->Stop();
            async_pump_.Reset();
        }
        event_gen_.Reset();
        codec_api_.Reset();
        transform_.Reset();
        if (activate_) {
            (void)activate_->ShutdownObject();
            activate_.Reset();
        }
        is_async_ = false;
        output_is_nv12_ = true;
        input_stream_id_ = 0;
        output_stream_id_ = 0;
        need_input_count_ = 0;
        coded_width_ = 0;
        coded_height_ = 0;
        crop_x_ = 0;
        crop_y_ = 0;
        out_width_ = 0;
        out_height_ = 0;
        out_stride_ = 0;
        consecutive_async_drain_misses_ = 0;
    }

    void ReleaseLocked() {
        if (async_pump_) {
            async_pump_->Stop();
        }
        if (transform_) {
            (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            (void)transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        ResetAttemptLocked();
        pending_timestamps_.clear();
        next_pts_100ns_ = 0;
        if (mf_started_) {
            ::MFShutdown();
            mf_started_ = false;
        }
        configured_ = false;
    }

    bool SelectDecoderOutputTypeLocked() {
        for (DWORD idx = 0;; ++idx) {
            ComPtr<IMFMediaType> avail;
            const HRESULT hr = transform_->GetOutputAvailableType(output_stream_id_, idx, &avail);
            if (FAILED(hr) || !avail) break;
            GUID subtype = GUID_NULL;
            if (FAILED(avail->GetGUID(MF_MT_SUBTYPE, &subtype))) continue;
            if (subtype == MFVideoFormat_NV12 || subtype == MFVideoFormat_IYUV) {
                if (SUCCEEDED(transform_->SetOutputType(output_stream_id_, avail.Get(), 0))) {
                    output_is_nv12_ = (subtype == MFVideoFormat_NV12);
                    ComPtr<IMFMediaType> cur_type;
                    IMFMediaType* meta_type =
                        (SUCCEEDED(transform_->GetOutputCurrentType(output_stream_id_, &cur_type)) && cur_type)
                            ? cur_type.Get()
                            : avail.Get();
                    UINT32 w = 0;
                    UINT32 h = 0;
                    if (SUCCEEDED(::MFGetAttributeSize(meta_type, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                        coded_width_ = w;
                        coded_height_ = h;
                        out_width_ = w;
                        out_height_ = h;
                        crop_x_ = 0;
                        crop_y_ = 0;
                        MFVideoArea area{};
                        UINT32 blob_size = 0;
                        if ((SUCCEEDED(meta_type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                                          reinterpret_cast<UINT8*>(&area),
                                                          sizeof(area),
                                                          &blob_size)) ||
                             SUCCEEDED(meta_type->GetBlob(MF_MT_GEOMETRIC_APERTURE,
                                                          reinterpret_cast<UINT8*>(&area),
                                                          sizeof(area),
                                                          &blob_size))) &&
                            blob_size == sizeof(area) &&
                            area.Area.cx > 0 && area.Area.cy > 0) {
                            const int ox = std::max<int>(0, area.OffsetX.value);
                            const int oy = std::max<int>(0, area.OffsetY.value);
                            if (static_cast<uint32_t>(ox + area.Area.cx) <= w &&
                                static_cast<uint32_t>(oy + area.Area.cy) <= h) {
                                crop_x_ = static_cast<uint32_t>(ox);
                                crop_y_ = static_cast<uint32_t>(oy);
                                out_width_ = static_cast<uint32_t>(area.Area.cx);
                                out_height_ = static_cast<uint32_t>(area.Area.cy);
                            }
                        }
                    }
                    UINT32 raw_stride = 0;
                    if (SUCCEEDED(meta_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
                        out_stride_ = static_cast<int32_t>(raw_stride);
                    } else {
                        out_stride_ = static_cast<int32_t>(coded_width_ > 0 ? coded_width_ : out_width_);
                    }
                    return true;
                }
            }
        }
        return false;
    }

    bool TryConfigureDecoderCandidateLocked(const MftCandidate& cand,
                                            uint32_t init_w,
                                            uint32_t init_h) {
        ResetAttemptLocked();
        if (!cand.activate) return false;

        ComPtr<IMFTransform> candidate;
        if (FAILED(cand.activate->ActivateObject(IID_PPV_ARGS(&candidate))) || !candidate) {
            return false;
        }
        activate_ = cand.activate;
        transform_ = candidate;
        decoder_name_ = cand.friendly_name;
        is_hardware_ = cand.is_hardware;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(transform_->GetAttributes(&attrs)) && attrs) {
            (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            UINT32 async_val = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_val)) && async_val != 0) {
                if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
                    return false;
                }
                if (FAILED(transform_.As(&event_gen_)) || !event_gen_) {
                    return false;
                }
                ComPtr<MfAsyncEventPump> pump;
                pump.Attach(new MfAsyncEventPump());
                if (!pump->Start(event_gen_.Get())) {
                    return false;
                }
                async_pump_ = std::move(pump);
                is_async_ = true;
            }
        }
        if (SUCCEEDED(transform_.As(&codec_api_)) && codec_api_) {
            VARIANT v;
            ::VariantInit(&v);
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            (void)codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            ::VariantClear(&v);
        }

        DWORD in_count = 0;
        DWORD out_count = 0;
        if (SUCCEEDED(transform_->GetStreamCount(&in_count, &out_count)) && in_count > 0 && out_count > 0) {
            std::vector<DWORD> in_ids(in_count);
            std::vector<DWORD> out_ids(out_count);
            if (SUCCEEDED(transform_->GetStreamIDs(in_count, in_ids.data(), out_count, out_ids.data()))) {
                input_stream_id_ = in_ids[0];
                output_stream_id_ = out_ids[0];
            }
        }

        ComPtr<IMFMediaType> in_type;
        if (FAILED(::MFCreateMediaType(&in_type)) || !in_type) return false;
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, desc_.subtype);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ::MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, init_w, init_h);
        if (FAILED(transform_->SetInputType(input_stream_id_, in_type.Get(), 0))) {
            bool configured_in = false;
            for (DWORD idx = 0;; ++idx) {
                ComPtr<IMFMediaType> avail_in;
                if (FAILED(transform_->GetInputAvailableType(input_stream_id_, idx, &avail_in)) || !avail_in) {
                    break;
                }
                GUID subtype = GUID_NULL;
                if (SUCCEEDED(avail_in->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == desc_.subtype) {
                    ::MFSetAttributeSize(avail_in.Get(), MF_MT_FRAME_SIZE, init_w, init_h);
                    if (SUCCEEDED(transform_->SetInputType(input_stream_id_, avail_in.Get(), 0))) {
                        configured_in = true;
                        break;
                    }
                }
            }
            if (!configured_in) return false;
        }
        coded_width_ = init_w;
        coded_height_ = init_h;
        crop_x_ = 0;
        crop_y_ = 0;
        out_width_ = init_w;
        out_height_ = init_h;
        out_stride_ = static_cast<int32_t>(init_w);

        if (!SelectDecoderOutputTypeLocked()) {
            return false;
        }

        if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) ||
            FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
            return false;
        }
        return true;
    }

    bool WaitForAsyncNeedInputAndDrainOutputsLocked() {
        if (!async_pump_) return false;
        return async_pump_->WaitForNeedInput(
            need_input_count_,
            std::chrono::milliseconds(150),
            [this]() { (void)PullSingleOutputLocked(); });
    }

    bool DrainAsyncOutputsLocked(
        std::chrono::milliseconds wait_budget = std::chrono::milliseconds(0)) {
        if (!async_pump_) return false;
        return async_pump_->DrainEvents(
            need_input_count_,
            [this]() { (void)PullSingleOutputLocked(); },
            wait_budget);
    }

    void DrainSyncOutputsLocked() {
        for (int i = 0; i < 16; ++i) {
            if (!PullSingleOutputLocked()) break;
        }
    }

    bool PullSingleOutputLocked() {
        for (int change = 0; change < 4; ++change) {
            MFT_OUTPUT_STREAM_INFO stream_info{};
            (void)transform_->GetOutputStreamInfo(output_stream_id_, &stream_info);
            const bool mft_allocates =
                (stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

            ComPtr<IMFSample> local_sample;
            MFT_OUTPUT_DATA_BUFFER out_buf{};
            out_buf.dwStreamID = output_stream_id_;
            if (!mft_allocates) {
                if (FAILED(::MFCreateSample(&local_sample)) || !local_sample) return false;
                const DWORD buf_w = std::max<DWORD>(coded_width_, out_width_);
                const DWORD buf_h = std::max<DWORD>(coded_height_, out_height_);
                const DWORD fallback_sz = std::max<DWORD>(1, buf_w * buf_h * 3 / 2);
                const DWORD alloc_sz = std::max<DWORD>(stream_info.cbSize, fallback_sz);
                ComPtr<IMFMediaBuffer> mem;
                if (FAILED(::MFCreateMemoryBuffer(alloc_sz, &mem)) || !mem) return false;
                local_sample->AddBuffer(mem.Get());
                out_buf.pSample = local_sample.Get();
            }

            DWORD status = 0;
            const HRESULT hr = transform_->ProcessOutput(0, 1, &out_buf, &status);
            if (out_buf.pEvents) out_buf.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (mft_allocates && out_buf.pSample) out_buf.pSample->Release();
                if (!SelectDecoderOutputTypeLocked()) return false;
                continue;
            }
            if (FAILED(hr) || !out_buf.pSample) {
                if (mft_allocates && out_buf.pSample) out_buf.pSample->Release();
                return false;
            }

            ComPtr<IMFSample> output_sample;
            if (mft_allocates) {
                output_sample.Attach(out_buf.pSample);
            } else {
                output_sample = local_sample;
            }

            EmitDecodedSampleLocked(output_sample.Get());
            return true;
        }
        return false;
    }

    void EmitDecodedSampleLocked(IMFSample* sample) {
        if (!sample || !callback_ || out_width_ == 0 || out_height_ == 0) return;

        const int w = static_cast<int>(out_width_);
        const int h = static_cast<int>(out_height_);
        const int cx = static_cast<int>(crop_x_ & ~1u);
        const int cy = static_cast<int>(crop_y_ & ~1u);
        const int plane_w = std::max(w + cx, static_cast<int>(coded_width_));
        const int plane_h = std::max(h + cy, static_cast<int>(coded_height_));
        auto i420 = ::webrtc::I420Buffer::Create(w, h);
        if (!i420) return;

        bool copied = false;
        ComPtr<IMFMediaBuffer> first_buf;
        ComPtr<IMF2DBuffer> buf2d;
        BYTE* locked_data = nullptr;
        LONG pitch_2d = 0;
        if (SUCCEEDED(sample->GetBufferByIndex(0, &first_buf)) && first_buf &&
            SUCCEEDED(first_buf.As(&buf2d)) && buf2d &&
            SUCCEEDED(buf2d->Lock2D(&locked_data, &pitch_2d)) && locked_data) {
            const int abs_pitch = std::abs(static_cast<int>(pitch_2d));
            if (abs_pitch >= plane_w) {
                if (output_is_nv12_) {
                    const uint8_t* y_ptr = locked_data + static_cast<size_t>(cy) * static_cast<size_t>(abs_pitch) + cx;
                    const uint8_t* uv_ptr =
                        locked_data +
                        (static_cast<size_t>(plane_h) + static_cast<size_t>(cy / 2)) * static_cast<size_t>(abs_pitch) +
                        cx;
                    const int eff_stride = static_cast<int>(pitch_2d);
                    if (pitch_2d < 0) {
                        y_ptr = locked_data + static_cast<size_t>(abs_pitch) * static_cast<size_t>(plane_h - 1 - cy) + cx;
                        const int uv_h = (plane_h + 1) / 2;
                        uv_ptr = locked_data +
                                 static_cast<size_t>(abs_pitch) * static_cast<size_t>(plane_h + uv_h - 1 - (cy / 2)) +
                                 cx;
                    }
                    libyuv::NV12ToI420(
                        y_ptr, eff_stride,
                        uv_ptr, eff_stride,
                        i420->MutableDataY(), i420->StrideY(),
                        i420->MutableDataU(), i420->StrideU(),
                        i420->MutableDataV(), i420->StrideV(),
                        w, h);
                    copied = true;
                }
            }
            (void)buf2d->Unlock2D();
        }

        if (!copied) {
            ComPtr<IMFMediaBuffer> contiguous;
            if (FAILED(sample->ConvertToContiguousBuffer(&contiguous)) || !contiguous) return;

            BYTE* data = nullptr;
            DWORD cur_len = 0;
            if (FAILED(contiguous->Lock(&data, nullptr, &cur_len)) || !data || cur_len == 0) {
                if (data) contiguous->Unlock();
                return;
            }

            const int raw_stride = (out_stride_ != 0) ? static_cast<int>(out_stride_) : plane_w;
            const int abs_stride = std::max(plane_w, std::abs(raw_stride));
            size_t slice_h = static_cast<size_t>(plane_h);
            if (static_cast<int>(slice_h) == h) {
                const int aligned_h = (h + 15) & ~15;
                if (aligned_h > h &&
                    cur_len == static_cast<size_t>(abs_stride) * static_cast<size_t>(aligned_h) * 3 / 2) {
                    slice_h = static_cast<size_t>(aligned_h);
                }
            } else if (cur_len < static_cast<size_t>(abs_stride) * (slice_h + (slice_h + 1) / 2) &&
                       cur_len >= static_cast<size_t>(abs_stride) * (static_cast<size_t>(h) + static_cast<size_t>((h + 1) / 2))) {
                slice_h = static_cast<size_t>(h);
            }

            if (output_is_nv12_) {
                const size_t y_plane_bytes = static_cast<size_t>(abs_stride) * slice_h;
                const size_t uv_rows_needed = static_cast<size_t>((cy / 2) + ((h + 1) / 2));
                const size_t min_uv_bytes = static_cast<size_t>(abs_stride) * uv_rows_needed;
                if (cur_len >= y_plane_bytes + min_uv_bytes) {
                    const uint8_t* y_ptr = data + static_cast<size_t>(cy) * static_cast<size_t>(abs_stride) + cx;
                    const uint8_t* uv_ptr =
                        data + y_plane_bytes + static_cast<size_t>(cy / 2) * static_cast<size_t>(abs_stride) + cx;
                    const int eff_stride = (raw_stride < 0) ? -abs_stride : abs_stride;
                    if (raw_stride < 0) {
                        const int src_uv_h = static_cast<int>((slice_h + 1) / 2);
                        y_ptr = data + static_cast<size_t>(abs_stride) * (slice_h - 1 - static_cast<size_t>(cy)) + cx;
                        uv_ptr = data + y_plane_bytes +
                                 static_cast<size_t>(abs_stride) * static_cast<size_t>(src_uv_h - 1 - (cy / 2)) + cx;
                    }
                    libyuv::NV12ToI420(
                        y_ptr, eff_stride,
                        uv_ptr, eff_stride,
                        i420->MutableDataY(), i420->StrideY(),
                        i420->MutableDataU(), i420->StrideU(),
                        i420->MutableDataV(), i420->StrideV(),
                        w, h);
                    copied = true;
                }
            } else {
                const int uv_w = (w + 1) / 2;
                const int uv_h = (h + 1) / 2;
                const int src_uv_h = static_cast<int>((slice_h + 1) / 2);
                const int uv_stride = std::max((plane_w + 1) / 2, abs_stride / 2);
                const size_t y_plane_bytes = static_cast<size_t>(abs_stride) * slice_h;
                const size_t uv_plane_bytes = static_cast<size_t>(uv_stride) * static_cast<size_t>(src_uv_h);
                if (cur_len >= y_plane_bytes + uv_plane_bytes * 2) {
                    const int y_eff = (raw_stride < 0) ? -abs_stride : abs_stride;
                    const int uv_eff = (raw_stride < 0) ? -uv_stride : uv_stride;
                    const uint8_t* y_ptr = (raw_stride < 0)
                        ? (data + static_cast<size_t>(abs_stride) * (slice_h - 1 - static_cast<size_t>(cy)) + cx)
                        : (data + static_cast<size_t>(cy) * static_cast<size_t>(abs_stride) + cx);
                    const uint8_t* u_ptr = (raw_stride < 0)
                        ? (data + y_plane_bytes +
                           static_cast<size_t>(uv_stride) * static_cast<size_t>(src_uv_h - 1 - (cy / 2)) + (cx / 2))
                        : (data + y_plane_bytes +
                           static_cast<size_t>(cy / 2) * static_cast<size_t>(uv_stride) + (cx / 2));
                    const uint8_t* v_ptr = (raw_stride < 0)
                        ? (data + y_plane_bytes + uv_plane_bytes +
                           static_cast<size_t>(uv_stride) * static_cast<size_t>(src_uv_h - 1 - (cy / 2)) + (cx / 2))
                        : (data + y_plane_bytes + uv_plane_bytes +
                           static_cast<size_t>(cy / 2) * static_cast<size_t>(uv_stride) + (cx / 2));
                    libyuv::CopyPlane(y_ptr, y_eff, i420->MutableDataY(), i420->StrideY(), w, h);
                    libyuv::CopyPlane(u_ptr, uv_eff, i420->MutableDataU(), i420->StrideU(), uv_w, uv_h);
                    libyuv::CopyPlane(v_ptr, uv_eff, i420->MutableDataV(), i420->StrideV(), uv_w, uv_h);
                    copied = true;
                }
            }
            contiguous->Unlock();
        }

        if (!copied) return;

        LONGLONG out_pts_100ns = -1;
        (void)sample->GetSampleTime(&out_pts_100ns);
        const PendingTimestamp ts = ConsumePendingByPts(pending_timestamps_, out_pts_100ns);

        ::webrtc::VideoFrame decoded = ::webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(i420)
            .set_rtp_timestamp(ts.rtp_timestamp)
            .set_ntp_time_ms(ts.ntp_time_ms)
            .build();
        callback_->Decoded(decoded);
    }

    MfCodecKind kind_;
    const MfCodecDescriptor& desc_;
    std::string decoder_name_;
    bool is_hardware_{false};
    mutable std::mutex mutex_;
    ::webrtc::DecodedImageCallback* callback_{nullptr};
    bool configured_{false};
    bool mf_started_{false};
    bool is_async_{false};
    bool output_is_nv12_{true};
    DWORD input_stream_id_{0};
    DWORD output_stream_id_{0};
    size_t need_input_count_{0};
    uint32_t coded_width_{0};
    uint32_t coded_height_{0};
    uint32_t crop_x_{0};
    uint32_t crop_y_{0};
    uint32_t out_width_{0};
    uint32_t out_height_{0};
    int32_t out_stride_{0};
    LONGLONG next_pts_100ns_{0};
    int consecutive_async_drain_misses_{0};
    std::deque<PendingTimestamp> pending_timestamps_;

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<MfAsyncEventPump> async_pump_;
    ComPtr<ICodecAPI> codec_api_;
};

class WinHardwareVideoEncoderFactory final : public ::webrtc::VideoEncoderFactory {
public:
    WinHardwareVideoEncoderFactory(
        std::unique_ptr<::webrtc::VideoEncoderFactory> builtin,
        bool prefer_hw_codecs)
        : builtin_(std::move(builtin)),
          prefer_hw_codecs_(prefer_hw_codecs) {
        mf_h264_ = ProbeFirstMft(MfCodecKind::kH264, /*is_encoder=*/true, prefer_hw_codecs_);
        mf_h265_ = ProbeFirstMft(MfCodecKind::kH265, /*is_encoder=*/true, prefer_hw_codecs_);
        mf_av1_ = ProbeFirstMft(MfCodecKind::kAv1, /*is_encoder=*/true, prefer_hw_codecs_);
    }

    std::vector<::webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        auto formats = builtin_->GetSupportedFormats();
        auto has_codec = [&formats](const char* name, const char* alt = nullptr) {
            return std::any_of(formats.begin(), formats.end(), [&](const auto& f) {
                return absl::EqualsIgnoreCase(f.name, name) ||
                       (alt && absl::EqualsIgnoreCase(f.name, alt));
            });
        };
        auto has_h264_profile = [&formats](const char* plid) {
            return std::any_of(formats.begin(), formats.end(), [&](const auto& f) {
                if (!absl::EqualsIgnoreCase(f.name, "H264")) return false;
                auto it = f.parameters.find("profile-level-id");
                return it != f.parameters.end() && absl::EqualsIgnoreCase(it->second, plid);
            });
        };
        if (mf_h264_.available()) {
            if (!has_h264_profile("42e01f")) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42e01f"}}));
            }
            if (!has_h264_profile("640c1f")) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "640c1f"}}));
            }
        }
        if (mf_h265_.available() && !has_codec("H265", "HEVC")) {
            formats.push_back(::webrtc::SdpVideoFormat::H265());
        }
        if (mf_av1_.available() && !has_codec("AV1")) {
            formats.push_back(::webrtc::SdpVideoFormat::AV1Profile0());
        }
        if (prefer_hw_codecs_) {
            std::stable_sort(formats.begin(), formats.end(), [this](const auto& a, const auto& b) {
                return WinCodecPriorityRank(a, prefer_hw_codecs_) <
                       WinCodecPriorityRank(b, prefer_hw_codecs_);
            });
        }
        return formats;
    }

    CodecSupport QueryCodecSupport(
        const ::webrtc::SdpVideoFormat& format,
        std::optional<std::string> scalability_mode,
        std::optional<::webrtc::Resolution> resolution) const override {
        if (const auto* probe = ProbeForFormat(format); probe && probe->available()) {
            return {.is_supported = true, .is_power_efficient = probe->is_hardware};
        }
        return builtin_->QueryCodecSupport(format, std::move(scalability_mode), resolution);
    }

    std::unique_ptr<::webrtc::VideoEncoder> Create(
        const ::webrtc::Environment& env,
        const ::webrtc::SdpVideoFormat& format) override {
        const auto kind = ParseMfCodecKind(format);
        const auto* probe = kind ? ProbeForKind(*kind) : nullptr;
        if (kind && probe && probe->available()) {
            auto sw = builtin_->Create(env, format);
            if (!sw && *kind == MfCodecKind::kH264) {
                sw = builtin_->Create(env, ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42e01f"}}));
            }
            if (!prefer_hw_codecs_ && !probe->is_hardware && sw) {
                return sw;
            }
            auto mf = std::make_unique<WinMfVideoEncoder>(
                *kind, format, prefer_hw_codecs_, sw != nullptr);
            if (sw) {
                return ::webrtc::CreateVideoEncoderSoftwareFallbackWrapper(
                    env, std::move(sw), std::move(mf), /*prefer_temporal_support=*/false);
            }
            return mf;
        }
        return builtin_->Create(env, format);
    }

    std::unique_ptr<EncoderSelectorInterface> GetEncoderSelector() const override {
        return builtin_->GetEncoderSelector();
    }

private:
    const MftProbeInfo* ProbeForKind(MfCodecKind kind) const {
        switch (kind) {
            case MfCodecKind::kH264: return &mf_h264_;
            case MfCodecKind::kH265: return &mf_h265_;
            case MfCodecKind::kAv1: return &mf_av1_;
        }
        return nullptr;
    }

    const MftProbeInfo* ProbeForFormat(const ::webrtc::SdpVideoFormat& fmt) const {
        const auto kind = ParseMfCodecKind(fmt);
        return kind ? ProbeForKind(*kind) : nullptr;
    }

    std::unique_ptr<::webrtc::VideoEncoderFactory> builtin_;
    bool prefer_hw_codecs_{true};
    MftProbeInfo mf_h264_;
    MftProbeInfo mf_h265_;
    MftProbeInfo mf_av1_;
};

class WinHardwareVideoDecoderFactory final : public ::webrtc::VideoDecoderFactory {
public:
    explicit WinHardwareVideoDecoderFactory(std::unique_ptr<::webrtc::VideoDecoderFactory> builtin)
        : builtin_(std::move(builtin)) {
        mf_h264_ = ProbeFirstMft(MfCodecKind::kH264, /*is_encoder=*/false, /*prefer_hw=*/true);
        mf_h265_ = ProbeFirstMft(MfCodecKind::kH265, /*is_encoder=*/false, /*prefer_hw=*/true);
        mf_av1_ = ProbeFirstMft(MfCodecKind::kAv1, /*is_encoder=*/false, /*prefer_hw=*/true);
    }

    std::vector<::webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        auto formats = builtin_->GetSupportedFormats();
        auto has_codec = [&formats](const char* name, const char* alt = nullptr) {
            return std::any_of(formats.begin(), formats.end(), [&](const auto& f) {
                return absl::EqualsIgnoreCase(f.name, name) ||
                       (alt && absl::EqualsIgnoreCase(f.name, alt));
            });
        };
        auto has_h264_profile = [&formats](const char* plid) {
            return std::any_of(formats.begin(), formats.end(), [&](const auto& f) {
                if (!absl::EqualsIgnoreCase(f.name, "H264")) return false;
                auto it = f.parameters.find("profile-level-id");
                return it != f.parameters.end() && absl::EqualsIgnoreCase(it->second, plid);
            });
        };
        if (mf_h264_.available()) {
            if (!has_h264_profile("42e01f")) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42e01f"}}));
            }
            if (!has_codec("H264")) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42001f"}}));
            }
            if (!has_h264_profile("640c1f")) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "640c1f"}}));
            }
        }
        if (mf_h265_.available() && !has_codec("H265", "HEVC")) {
            formats.push_back(::webrtc::SdpVideoFormat::H265());
        }
        if (mf_av1_.available() && !has_codec("AV1")) {
            formats.push_back(::webrtc::SdpVideoFormat::AV1Profile0());
        }
        return formats;
    }

    CodecSupport QueryCodecSupport(
        const ::webrtc::SdpVideoFormat& format,
        bool reference_scaling,
        std::optional<::webrtc::Resolution> resolution) const override {
        if (const auto* probe = ProbeForFormat(format); probe && probe->available()) {
            return {.is_supported = true, .is_power_efficient = probe->is_hardware};
        }
        return builtin_->QueryCodecSupport(format, reference_scaling, resolution);
    }

    std::unique_ptr<::webrtc::VideoDecoder> Create(
        const ::webrtc::Environment& env,
        const ::webrtc::SdpVideoFormat& format) override {
        const auto kind = ParseMfCodecKind(format);
        const auto* probe = kind ? ProbeForKind(*kind) : nullptr;
        if (kind && probe && probe->available()) {
            auto mf = std::make_unique<WinMfVideoDecoder>(*kind);
            if (auto sw = builtin_->Create(env, format)) {
                return ::webrtc::CreateVideoDecoderSoftwareFallbackWrapper(
                    env, std::move(sw), std::move(mf));
            }
            return mf;
        }
        return builtin_->Create(env, format);
    }

private:
    const MftProbeInfo* ProbeForKind(MfCodecKind kind) const {
        switch (kind) {
            case MfCodecKind::kH264: return &mf_h264_;
            case MfCodecKind::kH265: return &mf_h265_;
            case MfCodecKind::kAv1: return &mf_av1_;
        }
        return nullptr;
    }

    const MftProbeInfo* ProbeForFormat(const ::webrtc::SdpVideoFormat& fmt) const {
        const auto kind = ParseMfCodecKind(fmt);
        return kind ? ProbeForKind(*kind) : nullptr;
    }

    std::unique_ptr<::webrtc::VideoDecoderFactory> builtin_;
    MftProbeInfo mf_h264_;
    MftProbeInfo mf_h265_;
    MftProbeInfo mf_av1_;
};

}  // namespace

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateWinVideoEncoderFactory(
    bool prefer_hw_codecs) {
    return std::make_unique<WinHardwareVideoEncoderFactory>(
        ::webrtc::CreateBuiltinVideoEncoderFactory(), prefer_hw_codecs);
}

std::unique_ptr<::webrtc::VideoDecoderFactory> CreateWinVideoDecoderFactory() {
    return std::make_unique<WinHardwareVideoDecoderFactory>(
        ::webrtc::CreateBuiltinVideoDecoderFactory());
}

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
