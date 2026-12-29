#include "platform/windows/win_codec_factory.h"
#include "platform/windows/win_d3d11_frame.h"
#include "platform/windows/win_mft_enumeration.h"
#include "adapters/libwebrtc/native_enums.h"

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
#include "third_party/libyuv/include/libyuv/convert_argb.h"
#include "third_party/libyuv/include/libyuv/convert_from.h"
#include "third_party/libyuv/include/libyuv/convert_from_argb.h"
#include "third_party/libyuv/include/libyuv/planar_functions.h"
#include "third_party/libyuv/include/libyuv/scale.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

std::string BuildMftCandidateKey(IMFActivate* activate) {
    if (!activate) return {};
    GUID clsid{};
    if (SUCCEEDED(activate->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &clsid))) {
        wchar_t buf[64]{};
        const int chars = ::StringFromGUID2(clsid, buf, 64);
        if (chars > 0) {
            std::string key = "clsid:";
            key.reserve(key.size() + static_cast<size_t>(chars));
            for (int i = 0; i < chars && buf[i] != L'\0'; ++i) {
                key.push_back(static_cast<char>(buf[i]));
            }
            return key;
        }
    }
    UINT32 len = 0;
    if (SUCCEEDED(activate->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len)) && len > 0) {
        std::wstring ws(len + 1, L'\0');
        if (SUCCEEDED(activate->GetString(MFT_ENUM_HARDWARE_URL_Attribute, ws.data(), len + 1, &len))) {
            std::string key = "hwurl:";
            key.reserve(key.size() + len);
            for (UINT32 i = 0; i < len && ws[i] != L'\0'; ++i) {
                key.push_back(ws[i] <= 0x7f ? static_cast<char>(ws[i]) : '?');
            }
            return key;
        }
    }
    return {};
}

void AppendMftCandidates(const GUID& category,
                         const GUID& subtype,
                         bool is_input_compressed,
                         UINT32 flags,
                         bool is_hardware,
                         const MfCodecDescriptor& desc,
                         std::unordered_set<std::string>& seen_keys,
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
            const std::string key = BuildMftCandidateKey(activates[i]);
            if (key.empty() || seen_keys.insert(key).second) {
                MftCandidate cand;
                cand.activate = activates[i];
                cand.friendly_name = ReadActivateFriendlyName(activates[i]);
                if (cand.friendly_name.empty()) {
                    cand.friendly_name = is_hardware ? desc.hw_fallback_label : desc.sw_fallback_label;
                }
                cand.is_hardware = is_hardware;
                out.push_back(std::move(cand));
            }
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
    std::unordered_set<std::string> seen_keys;
    if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        return candidates;
    }
    const GUID& category = is_encoder ? MFT_CATEGORY_VIDEO_ENCODER : MFT_CATEGORY_VIDEO_DECODER;
    const bool is_input_compressed = !is_encoder;
    const auto passes = BuildMftEnumerationPasses(prefer_hw, desc.hw_only);
    for (const auto& pass : passes) {
        AppendMftCandidates(
            category,
            desc.subtype,
            is_input_compressed,
            pass.flags,
            pass.is_hardware,
            desc,
            seen_keys,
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

std::atomic<uint64_t> g_win_cpu_readback_count{0};
std::atomic<uint64_t> g_win_cpu_readback_us{0};

enum class D3D11FallbackReason {
    kNone = 0,
    kNotHardwareMft,
    kNotD3D11Aware,
    kD3D11DeviceCreateFailed,
    kDxgiManagerSetupFailed,
    kSetD3DManagerFailed,
    kInputNotNv12,
    kSharedHandleOpenFailed,
    kUnsupportedFormat,
    kVpEnsureFailed,
    kVpInputViewFailed,
    kVpBltFailed,
    kDxgiSurfaceBufferFailed,
    kProcessInputFailed,
};

const char* D3D11FallbackReasonName(D3D11FallbackReason r) noexcept {
    switch (r) {
        case D3D11FallbackReason::kNone: return "none";
        case D3D11FallbackReason::kNotHardwareMft: return "not_hw_mft";
        case D3D11FallbackReason::kNotD3D11Aware: return "not_d3d11_aware";
        case D3D11FallbackReason::kD3D11DeviceCreateFailed: return "d3d11_create_failed";
        case D3D11FallbackReason::kDxgiManagerSetupFailed: return "dxgi_manager_failed";
        case D3D11FallbackReason::kSetD3DManagerFailed: return "set_d3d_manager_failed";
        case D3D11FallbackReason::kInputNotNv12: return "input_not_nv12";
        case D3D11FallbackReason::kSharedHandleOpenFailed: return "open_shared_failed";
        case D3D11FallbackReason::kUnsupportedFormat: return "unsupported_format";
        case D3D11FallbackReason::kVpEnsureFailed: return "vp_ensure_failed";
        case D3D11FallbackReason::kVpInputViewFailed: return "vp_input_view_failed";
        case D3D11FallbackReason::kVpBltFailed: return "vp_blt_failed";
        case D3D11FallbackReason::kDxgiSurfaceBufferFailed: return "dxgi_surface_buffer_failed";
        case D3D11FallbackReason::kProcessInputFailed: return "process_input_failed";
    }
    return "unknown";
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

struct PooledMfSample {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    size_t capacity{0};
};

// Reuses an IMFSample + IMFMediaBuffer only when no external consumer or async
// MFT pipeline still holds a reference (sample refcount == 1, buffer <= 2).
bool AcquirePooledMfSample(std::vector<PooledMfSample>& pool,
                           size_t min_bytes,
                           ComPtr<IMFSample>* out_sample,
                           ComPtr<IMFMediaBuffer>* out_buffer,
                           size_t max_slots = 4) {
    if (min_bytes == 0 || !out_sample || !out_buffer) return false;
    size_t best_idx = pool.size();
    size_t best_cap = (std::numeric_limits<size_t>::max)();
    for (size_t i = 0; i < pool.size(); ++i) {
        auto& entry = pool[i];
        if (entry.sample && entry.buffer && entry.capacity >= min_bytes &&
            entry.capacity < best_cap) {
            entry.sample->AddRef();
            const ULONG refs = entry.sample->Release();
            if (refs == 1) {
                entry.buffer->AddRef();
                const ULONG buf_refs = entry.buffer->Release();
                if (buf_refs <= 2) {
                    best_idx = i;
                    best_cap = entry.capacity;
                }
            }
        }
    }
    if (best_idx < pool.size()) {
        *out_sample = pool[best_idx].sample;
        *out_buffer = pool[best_idx].buffer;
        return true;
    }
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(::MFCreateMemoryBuffer(static_cast<DWORD>(min_bytes), &buf)) || !buf) {
        return false;
    }
    ComPtr<IMFSample> sample;
    if (FAILED(::MFCreateSample(&sample)) || !sample) {
        return false;
    }
    sample->AddBuffer(buf.Get());
    if (pool.size() < max_slots) {
        pool.push_back(PooledMfSample{sample, buf, min_bytes});
    }
    *out_sample = std::move(sample);
    *out_buffer = std::move(buf);
    return true;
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
        {
            std::lock_guard<std::mutex> rate_lock(rate_mutex_);
            pending_bitrate_bps_ = target_bitrate_bps_;
            pending_fps_ = 0;
            pending_rate_dirty_ = false;
            paused_ = false;
        }
        pts_state_ = {};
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
        bool is_paused = false;
        bool has_pending_bitrate = false;
        uint32_t pending_bitrate_bps = 0;
        uint32_t pending_fps = 0;
        {
            std::lock_guard<std::mutex> rate_lock(rate_mutex_);
            is_paused = paused_;
            if (pending_rate_dirty_) {
                has_pending_bitrate = true;
                pending_bitrate_bps = pending_bitrate_bps_;
                pending_rate_dirty_ = false;
            }
            if (pending_fps_ > 0) {
                pending_fps = pending_fps_;
                pending_fps_ = 0;
            }
        }
        if (is_paused) {
            return WEBRTC_VIDEO_CODEC_OK;
        }

        std::unique_lock<std::mutex> lock(mutex_);
        if (!initialized_ || !transform_ || !callback_) {
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        }
        if (frame.width() != static_cast<int>(width_) || frame.height() != static_cast<int>(height_)) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }

        ComMtaScope com;

        if (pending_fps > 0) {
            fps_ = pending_fps;
        }
        if (has_pending_bitrate && pending_bitrate_bps > 0 &&
            pending_bitrate_bps != target_bitrate_bps_ && codec_api_) {
            ComPtr<ICodecAPI> api = codec_api_;
            const bool should_log_fail = !logged_mean_bitrate_fail_;
            const std::string adapter_name = adapter_name_;
            lock.unlock();

            VARIANT v;
            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = pending_bitrate_bps;
            const HRESULT mean_hr = api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            ::VariantClear(&v);
            if (FAILED(mean_hr) && should_log_fail) {
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] SetRates MeanBitRate failed for %s hr=0x%08lx\n",
                             adapter_name.c_str(), static_cast<unsigned long>(mean_hr));
            }
            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = pending_bitrate_bps;
            (void)api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
            ::VariantClear(&v);

            lock.lock();
            if (!initialized_ || !transform_ || !callback_) {
                return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
            }
            target_bitrate_bps_ = pending_bitrate_bps;
            if (FAILED(mean_hr)) {
                logged_mean_bitrate_fail_ = true;
            }
        }

        if (frame_types) {
            for (const auto ft : *frame_types) {
                if (ft == ::webrtc::VideoFrameType::kVideoFrameKey) {
                    ForceKeyFrameLocked();
                    break;
                }
            }
        }

        const uint32_t safe_fps = std::max<uint32_t>(1, fps_);
        const LONGLONG dur_100ns = 10'000'000LL / static_cast<LONGLONG>(safe_fps);
        const LONGLONG pts_100ns =
            ComputeSamplePts100ns(pts_state_, frame.timestamp_us(), safe_fps);
        bool used_d3d_sample = false;
        ComPtr<IMFSample> input_sample;
        if (supports_d3d11_input_ &&
            frame.video_frame_buffer() &&
            frame.video_frame_buffer()->type() == ::webrtc::VideoFrameBuffer::Type::kNative &&
            frame.video_frame_buffer()->storage_representation() == "rocc_d3d11_texture2d") {
            const auto* d3d_fb = static_cast<const WinD3D11NativeFrameBuffer*>(
                frame.video_frame_buffer().get());
            input_sample = CreateD3D11InputSampleLocked(*d3d_fb, pts_100ns, dur_100ns);
            used_d3d_sample = (input_sample != nullptr);
            if (!used_d3d_sample) {
                ++cpu_fallback_samples_;
            }
        }
        if (!input_sample) {
            input_sample = CreateInputSampleLocked(frame, pts_100ns, dur_100ns);
            if (supports_d3d11_input_ && !used_d3d_sample &&
                frame.video_frame_buffer() &&
                frame.video_frame_buffer()->storage_representation() != "rocc_d3d11_texture2d") {
                ++cpu_fallback_samples_;
            }
        }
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
            if (FAILED(hr) && used_d3d_sample) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kProcessInputFailed, hr);
                supports_d3d11_input_ = false;
                ++cpu_fallback_samples_;
                input_sample = CreateInputSampleLocked(frame, pts_100ns, dur_100ns);
                if (input_sample) {
                    hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
                }
            } else if (SUCCEEDED(hr) && used_d3d_sample) {
                ++d3d11_samples_accepted_;
            }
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
            if (FAILED(hr) && used_d3d_sample) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kProcessInputFailed, hr);
                supports_d3d11_input_ = false;
                ++cpu_fallback_samples_;
                input_sample = CreateInputSampleLocked(frame, pts_100ns, dur_100ns);
                if (input_sample) {
                    hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
                }
            } else if (SUCCEEDED(hr) && used_d3d_sample) {
                ++d3d11_samples_accepted_;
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
        std::lock_guard<std::mutex> rate_lock(rate_mutex_);
        const uint32_t sum_bps = parameters.bitrate.get_sum_bps();
        if (sum_bps == 0) {
            paused_ = true;
            pending_bitrate_bps_ = 0;
            pending_rate_dirty_ = false;
        } else {
            paused_ = false;
            if (sum_bps != pending_bitrate_bps_) {
                pending_bitrate_bps_ = sum_bps;
                pending_rate_dirty_ = true;
            }
        }
        if (parameters.framerate_fps > 0.0) {
            pending_fps_ = ClampEncoderFps(parameters.framerate_fps);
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
        info.supports_native_handle = supports_d3d11_input_;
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

    void ReleaseLocked() {
        if (d3d11_samples_accepted_ > 0 || cpu_fallback_samples_ > 0) {
            std::fprintf(stderr,
                         "[WinMfVideoEncoder] release summary name=%s hw=%d d3d11Accepted=%llu "
                         "cpuFallback=%llu fallbackReason=%s globalCpuReadbacks=%llu "
                         "globalCpuReadbackUs=%llu\n",
                         adapter_name_.c_str(),
                         is_hardware_ ? 1 : 0,
                         static_cast<unsigned long long>(d3d11_samples_accepted_),
                         static_cast<unsigned long long>(cpu_fallback_samples_),
                         D3D11FallbackReasonName(d3d11_fallback_reason_),
                         static_cast<unsigned long long>(g_win_cpu_readback_count.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_win_cpu_readback_us.load(std::memory_order_relaxed)));
        }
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
        video_ctx_.Reset();
        video_dev_.Reset();
        vp_.Reset();
        vp_enum_.Reset();
        vp_src_w_ = 0;
        vp_src_h_ = 0;
        vp_src_fmt_ = DXGI_FORMAT_UNKNOWN;
        // Clear retired pool state by replacing with a fresh shared_ptr so any late
        // IMFTrackedSample release callbacks safely touch only the retired object.
        nv12_pool_state_ = std::make_shared<Nv12PoolState>();
        nv12_releaser_.Reset();
        vp_input_view_cache_.clear();
        shared_tex_cache_.clear();
        staging_tex_.Reset();
        staging_desc_ = {};
        staging_dev_.Reset();
        supports_d3d11_input_ = false;
        d3d11_fallback_reason_ = D3D11FallbackReason::kNone;
        logged_d3d11_fallback_ = false;
        logged_tracked_sample_fallback_ = false;
        logged_nv12_pool_exhausted_ = false;
        d3d11_samples_accepted_ = 0;
        cpu_fallback_samples_ = 0;
        if (mf_started_) {
            ::MFShutdown();
            mf_started_ = false;
        }
        is_async_ = false;
        input_is_nv12_ = true;
        logged_mean_bitrate_fail_ = false;
        need_input_count_ = 0;
        pts_state_ = {};
        {
            std::lock_guard<std::mutex> rate_lock(rate_mutex_);
            pending_bitrate_bps_ = 0;
            pending_fps_ = 0;
            pending_rate_dirty_ = false;
            paused_ = false;
        }
        consecutive_async_drain_misses_ = 0;
        input_sample_pool_.clear();
        output_sample_pool_.clear();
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
        video_ctx_.Reset();
        video_dev_.Reset();
        vp_.Reset();
        vp_enum_.Reset();
        vp_src_w_ = 0;
        vp_src_h_ = 0;
        vp_src_fmt_ = DXGI_FORMAT_UNKNOWN;
        nv12_pool_state_ = std::make_shared<Nv12PoolState>();
        nv12_releaser_.Reset();
        vp_input_view_cache_.clear();
        shared_tex_cache_.clear();
        staging_tex_.Reset();
        staging_desc_ = {};
        staging_dev_.Reset();
        supports_d3d11_input_ = false;
        d3d11_fallback_reason_ = D3D11FallbackReason::kNone;
        logged_d3d11_fallback_ = false;
        logged_tracked_sample_fallback_ = false;
        logged_nv12_pool_exhausted_ = false;
        is_async_ = false;
        input_is_nv12_ = true;
        output_sample_pool_.clear();
        logged_mean_bitrate_fail_ = false;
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

        bool mf_d3d11_aware = false;
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(transform_->GetAttributes(&attrs)) && attrs) {
            const HRESULT ll_hr = attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            if (FAILED(ll_hr)) {
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] MF_LOW_LATENCY not supported by %s hr=0x%08lx\n",
                             cand.friendly_name.c_str(), static_cast<unsigned long>(ll_hr));
            }
            UINT32 d3d11_val = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_val)) && d3d11_val != 0) {
                mf_d3d11_aware = true;
            }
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
            if (!mf_d3d11_aware) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kNotD3D11Aware, S_OK);
            }
            UINT create_flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
            ComPtr<IDXGIAdapter1> matched_adapter = FindAdapterForMft(cand.activate.Get());
            if (!matched_adapter) {
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] FindAdapterForMft missed for %s; "
                             "falling back to default hardware adapter.\n",
                             cand.friendly_name.c_str());
            } else {
                DXGI_ADAPTER_DESC1 adesc{};
                if (SUCCEEDED(matched_adapter->GetDesc1(&adesc))) {
                    std::fprintf(stderr,
                                 "[WinMfVideoEncoder] matched adapter for %s vendor=0x%04x "
                                 "device=0x%04x luid=%ld:%lu\n",
                                 cand.friendly_name.c_str(),
                                 adesc.VendorId,
                                 adesc.DeviceId,
                                 static_cast<long>(adesc.AdapterLuid.HighPart),
                                 static_cast<unsigned long>(adesc.AdapterLuid.LowPart));
                }
            }
            const D3D_DRIVER_TYPE drv_type =
                matched_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
            const HRESULT dev_hr = ::D3D11CreateDevice(matched_adapter.Get(), drv_type, nullptr,
                                                       create_flags, nullptr, 0, D3D11_SDK_VERSION,
                                                       &d3d_device_, &level, &d3d_context_);
            if (SUCCEEDED(dev_hr) && d3d_device_) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(d3d_device_.As(&mt)) && mt) {
                    mt->SetMultithreadProtected(TRUE);
                }
                UINT reset_token = 0;
                const HRESULT mgr_hr = ::MFCreateDXGIDeviceManager(&reset_token, &dxgi_manager_);
                if (SUCCEEDED(mgr_hr) && dxgi_manager_) {
                    const HRESULT rst_hr = dxgi_manager_->ResetDevice(d3d_device_.Get(), reset_token);
                    if (SUCCEEDED(rst_hr)) {
                        const HRESULT d3d_hr = transform_->ProcessMessage(
                            MFT_MESSAGE_SET_D3D_MANAGER,
                            reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get()));
                        supports_d3d11_input_ = mf_d3d11_aware && SUCCEEDED(d3d_hr);
                        if (mf_d3d11_aware && FAILED(d3d_hr)) {
                            RecordD3D11FallbackLocked(D3D11FallbackReason::kSetD3DManagerFailed, d3d_hr);
                        }
                    } else {
                        RecordD3D11FallbackLocked(D3D11FallbackReason::kDxgiManagerSetupFailed, rst_hr);
                    }
                } else {
                    RecordD3D11FallbackLocked(D3D11FallbackReason::kDxgiManagerSetupFailed, mgr_hr);
                }
            } else {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kD3D11DeviceCreateFailed, dev_hr);
            }
        } else if (!cand.is_hardware) {
            RecordD3D11FallbackLocked(D3D11FallbackReason::kNotHardwareMft, S_OK);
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
            if (supports_d3d11_input_) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kInputNotNv12, S_OK);
            }
            supports_d3d11_input_ = false;
        } else {
            return false;
        }

        ComPtr<IMFMediaType> current_out;
        if (SUCCEEDED(transform_->GetOutputCurrentType(output_stream_id_, &current_out)) && current_out) {
            seq_header_ = ExtractSequenceHeaderFromMediaType(current_out.Get());
        }

        if (SUCCEEDED(transform_.As(&codec_api_)) && codec_api_) {
            auto set_ui4 = [&](const GUID& key, ULONG value, const char* name) {
                VARIANT v;
                ::VariantInit(&v);
                v.vt = VT_UI4;
                v.ulVal = value;
                const HRESULT set_hr = codec_api_->SetValue(&key, &v);
                ::VariantClear(&v);
                if (FAILED(set_hr)) {
                    std::fprintf(stderr,
                                 "[WinMfVideoEncoder] ICodecAPI %s failed for %s hr=0x%08lx\n",
                                 name, cand.friendly_name.c_str(), static_cast<unsigned long>(set_hr));
                }
            };

            VARIANT v;
            ::VariantInit(&v);
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            const HRESULT ll_hr = codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            ::VariantClear(&v);
            if (FAILED(ll_hr)) {
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] ICodecAPI AVLowLatencyMode failed for %s hr=0x%08lx\n",
                             cand.friendly_name.c_str(), static_cast<unsigned long>(ll_hr));
            }

            set_ui4(CODECAPI_AVEncMPVDefaultBPictureCount, 0, "DefaultBPictureCount");
            set_ui4(CODECAPI_AVEncCommonRateControlMode,
                    eAVEncCommonRateControlMode_CBR, "RateControlMode");
            set_ui4(CODECAPI_AVEncCommonMeanBitRate, start_bps, "MeanBitRate");

            const int kf_interval =
                (kind_ == MfCodecKind::kH264 && codec_settings.H264().keyFrameInterval > 0)
                    ? codec_settings.H264().keyFrameInterval
                    : static_cast<int>(fps * 3);
            set_ui4(CODECAPI_AVEncMPVGOPSize, static_cast<ULONG>(std::max(1, kf_interval)), "GOPSize");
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
        return AcquirePooledMfSample(input_sample_pool_, total_bytes, out_sample, out_buffer);
    }

    static constexpr size_t kMaxGpuNv12Pool = 6;
    static constexpr size_t kMaxSharedTexCache = 16;
    static constexpr size_t kMaxInputViewCache = 16;

    struct GpuNv12Surface {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> out_view;
        ComPtr<ID3D11Query> done_query;
        bool in_use{false};
        bool query_pending{false};
    };

    struct Nv12PoolState {
        std::mutex mutex;
        std::vector<GpuNv12Surface> slots;
        Nv12PoolState() { slots.reserve(kMaxGpuNv12Pool); }
    };

    class Nv12SlotCookie final : public IUnknown {
    public:
        Nv12SlotCookie(std::shared_ptr<Nv12PoolState> state, size_t index)
            : state_(std::move(state)), index_(index) {}

        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown)) {
                *ppv = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override {
            return static_cast<ULONG>(refs_.fetch_add(1, std::memory_order_relaxed) + 1);
        }
        STDMETHODIMP_(ULONG) Release() override {
            const LONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (r == 0) delete this;
            return static_cast<ULONG>(r);
        }

        const std::shared_ptr<Nv12PoolState>& state() const noexcept { return state_; }
        size_t index() const noexcept { return index_; }

    private:
        std::atomic<LONG> refs_{1};
        std::shared_ptr<Nv12PoolState> state_;
        size_t index_{0};
    };

    class Nv12SlotReleaser final : public IMFAsyncCallback {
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
            return static_cast<ULONG>(refs_.fetch_add(1, std::memory_order_relaxed) + 1);
        }
        STDMETHODIMP_(ULONG) Release() override {
            const LONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (r == 0) delete this;
            return static_cast<ULONG>(r);
        }
        STDMETHODIMP GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
            if (!pdwFlags || !pdwQueue) return E_POINTER;
            *pdwFlags = MFASYNC_FAST_IO_PROCESSING_CALLBACK;
            *pdwQueue = MFASYNC_CALLBACK_QUEUE_STANDARD;
            return S_OK;
        }
        STDMETHODIMP Invoke(IMFAsyncResult* pAsyncResult) override {
            if (!pAsyncResult) return S_OK;
            ComPtr<IUnknown> unk;
            if (FAILED(pAsyncResult->GetState(&unk)) || !unk) return S_OK;
            auto* cookie = static_cast<Nv12SlotCookie*>(unk.Get());
            if (auto st = cookie->state()) {
                std::lock_guard<std::mutex> lock(st->mutex);
                if (cookie->index() < st->slots.size()) {
                    st->slots[cookie->index()].in_use = false;
                }
            }
            return S_OK;
        }

    private:
        std::atomic<LONG> refs_{1};
    };

    struct SharedTexEntry {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<IDXGIKeyedMutex> keyed_mutex;
    };

    struct VpInputViewKey {
        ID3D11Texture2D* tex{nullptr};
        UINT subresource{0};
        bool operator==(const VpInputViewKey& o) const noexcept {
            return tex == o.tex && subresource == o.subresource;
        }
    };

    struct VpInputViewKeyHash {
        size_t operator()(const VpInputViewKey& k) const noexcept {
            return std::hash<void*>{}(k.tex) ^ (std::hash<UINT>{}(k.subresource) << 1);
        }
    };

    bool AcquirePooledGpuNv12Locked(size_t* out_index,
                                    ComPtr<ID3D11Texture2D>* out_tex,
                                    ComPtr<ID3D11VideoProcessorOutputView>* out_view,
                                    ComPtr<ID3D11Query>* out_query) {
        if (!d3d_device_ || !d3d_context_ || !video_dev_ || !vp_enum_) return false;
        if (!nv12_pool_state_) {
            nv12_pool_state_ = std::make_shared<Nv12PoolState>();
        }
        std::lock_guard<std::mutex> lock(nv12_pool_state_->mutex);
        for (size_t i = 0; i < nv12_pool_state_->slots.size(); ++i) {
            auto& slot = nv12_pool_state_->slots[i];
            if (slot.in_use || !slot.texture || !slot.out_view) continue;
            if (slot.query_pending && slot.done_query) {
                BOOL done = FALSE;
                const HRESULT qhr = d3d_context_->GetData(
                    slot.done_query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (qhr != S_OK || !done) {
                    continue;
                }
                slot.query_pending = false;
            }
            slot.in_use = true;
            *out_index = i;
            *out_tex = slot.texture;
            *out_view = slot.out_view;
            *out_query = slot.done_query;
            return true;
        }
        if (nv12_pool_state_->slots.size() >= kMaxGpuNv12Pool) {
            if (!logged_nv12_pool_exhausted_) {
                logged_nv12_pool_exhausted_ = true;
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] NV12 GPU pool exhausted (%zu slots) for %s; "
                             "falling back to CPU sample for this frame.\n",
                             kMaxGpuNv12Pool, adapter_name_.c_str());
            }
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, &tex)) || !tex) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov_desc{};
        ov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ov_desc.Texture2D.MipSlice = 0;
        ComPtr<ID3D11VideoProcessorOutputView> ov;
        if (FAILED(video_dev_->CreateVideoProcessorOutputView(tex.Get(), vp_enum_.Get(), &ov_desc, &ov)) ||
            !ov) {
            return false;
        }
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        ComPtr<ID3D11Query> done_query;
        (void)d3d_device_->CreateQuery(&qd, &done_query);

        const size_t idx = nv12_pool_state_->slots.size();
        nv12_pool_state_->slots.push_back(GpuNv12Surface{tex, ov, done_query, true, false});
        *out_index = idx;
        *out_tex = std::move(tex);
        *out_view = std::move(ov);
        *out_query = std::move(done_query);
        return true;
    }

    ComPtr<IMFSample> WrapNv12TextureAsSampleLocked(size_t slot_index,
                                                      ID3D11Texture2D* tex,
                                                      UINT subresource_index,
                                                      bool track_pool_slot,
                                                      LONGLONG pts_100ns,
                                                      LONGLONG dur_100ns) {
        ComPtr<IMFMediaBuffer> mf_buf;
        const HRESULT surf_hr = ::MFCreateDXGISurfaceBuffer(
            __uuidof(ID3D11Texture2D), tex, subresource_index, FALSE, &mf_buf);
        if (FAILED(surf_hr) || !mf_buf) {
            RecordD3D11FallbackLocked(D3D11FallbackReason::kDxgiSurfaceBufferFailed, surf_hr);
            return nullptr;
        }
        DWORD max_len = 0;
        if (SUCCEEDED(mf_buf->GetMaxLength(&max_len)) && max_len > 0) {
            (void)mf_buf->SetCurrentLength(max_len);
        }

        ComPtr<IMFSample> sample;
        if (track_pool_slot && nv12_pool_state_) {
            if (!nv12_releaser_) {
                nv12_releaser_.Attach(new Nv12SlotReleaser());
            }
            ComPtr<IMFTrackedSample> tracked;
            if (SUCCEEDED(::MFCreateTrackedSample(&tracked)) && tracked) {
                ComPtr<Nv12SlotCookie> cookie;
                cookie.Attach(new Nv12SlotCookie(nv12_pool_state_, slot_index));
                if (SUCCEEDED(tracked->SetAllocator(nv12_releaser_.Get(), cookie.Get())) &&
                    SUCCEEDED(tracked.As(&sample)) && sample) {
                    sample->AddBuffer(mf_buf.Get());
                    sample->SetSampleTime(pts_100ns);
                    sample->SetSampleDuration(dur_100ns);
                    return sample;
                }
            }
            if (!logged_tracked_sample_fallback_) {
                logged_tracked_sample_fallback_ = true;
                std::fprintf(stderr,
                             "[WinMfVideoEncoder] IMFTrackedSample unavailable for %s; "
                             "relying on D3D11_QUERY_EVENT polling.\n",
                             adapter_name_.c_str());
            }
            // Fall back to regular sample; mark slot releasable once event query completes.
            std::lock_guard<std::mutex> lock(nv12_pool_state_->mutex);
            if (slot_index < nv12_pool_state_->slots.size()) {
                nv12_pool_state_->slots[slot_index].in_use = false;
            }
        }
        if (FAILED(::MFCreateSample(&sample)) || !sample) {
            return nullptr;
        }
        sample->AddBuffer(mf_buf.Get());
        sample->SetSampleTime(pts_100ns);
        sample->SetSampleDuration(dur_100ns);
        return sample;
    }

    bool EnsureVideoProcessorLocked(UINT src_w, UINT src_h, DXGI_FORMAT src_fmt) {
        if (!d3d_device_ || !d3d_context_) return false;
        if (!video_dev_ && FAILED(d3d_device_.As(&video_dev_))) return false;
        if (!video_ctx_ && FAILED(d3d_context_.As(&video_ctx_))) return false;
        if (vp_ && vp_enum_ && vp_src_w_ == src_w && vp_src_h_ == src_h && vp_src_fmt_ == src_fmt) {
            return true;
        }
        vp_.Reset();
        vp_enum_.Reset();
        vp_input_view_cache_.clear();
        nv12_pool_state_ = std::make_shared<Nv12PoolState>();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputWidth = src_w;
        cdesc.InputHeight = src_h;
        cdesc.OutputWidth = width_;
        cdesc.OutputHeight = height_;
        cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&cdesc, &vp_enum_)) || !vp_enum_) {
            return false;
        }
        if (FAILED(video_dev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_)) || !vp_) {
            vp_enum_.Reset();
            return false;
        }
        vp_src_w_ = src_w;
        vp_src_h_ = src_h;
        vp_src_fmt_ = src_fmt;
        return true;
    }

    ComPtr<IMFSample> CreateD3D11InputSampleLocked(const WinD3D11NativeFrameBuffer& d3d_fb,
                                                   LONGLONG pts_100ns,
                                                   LONGLONG dur_100ns) {
        ID3D11Texture2D* raw_src = d3d_fb.D3D11Texture();
        if (!raw_src || !d3d_device_ || !d3d_context_) return nullptr;

        const bool same_device = (d3d_fb.D3D11Device() == d3d_device_.Get());
        ComPtr<ID3D11Texture2D> src_tex;
        ComPtr<IDXGIKeyedMutex> src_km;
        if (same_device) {
            src_tex = raw_src;
        } else {
            ComPtr<IDXGIResource> dxgi_res;
            HANDLE shared_handle = nullptr;
            HRESULT sh_hr = raw_src->QueryInterface(IID_PPV_ARGS(&dxgi_res));
            if (SUCCEEDED(sh_hr) && dxgi_res) {
                sh_hr = dxgi_res->GetSharedHandle(&shared_handle);
                if (SUCCEEDED(sh_hr) && shared_handle) {
                    auto it = shared_tex_cache_.find(shared_handle);
                    if (it != shared_tex_cache_.end()) {
                        src_tex = it->second.texture;
                        src_km = it->second.keyed_mutex;
                    } else {
                        sh_hr = d3d_device_->OpenSharedResource(shared_handle, IID_PPV_ARGS(&src_tex));
                        if (SUCCEEDED(sh_hr) && src_tex) {
                            (void)src_tex.As(&src_km);
                            if (shared_tex_cache_.size() >= kMaxSharedTexCache) {
                                shared_tex_cache_.clear();
                                vp_input_view_cache_.clear();
                            }
                            shared_tex_cache_[shared_handle] = SharedTexEntry{src_tex, src_km};
                        }
                    }
                }
            }
            if (!src_tex) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kSharedHandleOpenFailed, sh_hr);
                return nullptr;
            }
        }

        // Acquire keyed mutex key 1 (handed off by capture) for the duration of GPU read.
        // Default release_key=1 so an early failure keeps ownership available for the
        // fallback readback path without stalling 16ms; switch to 0 once GPU read succeeds.
        struct KeyedMutexGuard {
            IDXGIKeyedMutex* km{nullptr};
            bool locked{false};
            UINT64 release_key{1};
            ~KeyedMutexGuard() {
                if (locked && km) (void)km->ReleaseSync(release_key);
            }
        } km_guard{src_km.Get(), false, 1};
        if (src_km) {
            if (src_km->AcquireSync(1, 16) != S_OK) {
                return nullptr;
            }
            km_guard.locked = true;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_tex->GetDesc(&src_desc);
        if (src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
            src_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
            src_desc.Format != DXGI_FORMAT_NV12) {
            RecordD3D11FallbackLocked(D3D11FallbackReason::kUnsupportedFormat, S_OK);
            return nullptr;
        }

        const UINT subresource = d3d_fb.D3D11SubresourceIndex();
        // Same-device NV12 fast path: bypass VideoProcessorBlt entirely when dimensions match.
        if (same_device && src_desc.Format == DXGI_FORMAT_NV12 &&
            src_desc.Width == width_ && src_desc.Height == height_ &&
            d3d_fb.CropX() == 0 && d3d_fb.CropY() == 0 &&
            d3d_fb.CropWidth() == static_cast<int>(width_) &&
            d3d_fb.CropHeight() == static_cast<int>(height_)) {
            km_guard.release_key = 0;
            return WrapNv12TextureAsSampleLocked(
                0, src_tex.Get(), subresource, /*track_pool_slot=*/false, pts_100ns, dur_100ns);
        }

        if (!EnsureVideoProcessorLocked(src_desc.Width, src_desc.Height, src_desc.Format)) {
            RecordD3D11FallbackLocked(D3D11FallbackReason::kVpEnsureFailed, E_FAIL);
            return nullptr;
        }

        size_t slot_index = 0;
        ComPtr<ID3D11Texture2D> dst_tex;
        ComPtr<ID3D11VideoProcessorOutputView> out_view;
        ComPtr<ID3D11Query> done_query;
        if (!AcquirePooledGpuNv12Locked(&slot_index, &dst_tex, &out_view, &done_query)) {
            return nullptr;
        }

        auto release_slot_on_fail = [&]() {
            if (nv12_pool_state_) {
                std::lock_guard<std::mutex> lock(nv12_pool_state_->mutex);
                if (slot_index < nv12_pool_state_->slots.size()) {
                    nv12_pool_state_->slots[slot_index].in_use = false;
                }
            }
        };

        VpInputViewKey iv_key{src_tex.Get(), subresource};
        ComPtr<ID3D11VideoProcessorInputView> in_view;
        if (auto vit = vp_input_view_cache_.find(iv_key); vit != vp_input_view_cache_.end()) {
            in_view = vit->second;
        } else {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv_desc{};
            iv_desc.FourCC = 0;
            iv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            const UINT mip_levels = std::max<UINT>(1, src_desc.MipLevels);
            iv_desc.Texture2D.MipSlice = subresource % mip_levels;
            iv_desc.Texture2D.ArraySlice = subresource / mip_levels;
            const HRESULT iv_hr = video_dev_->CreateVideoProcessorInputView(
                src_tex.Get(), vp_enum_.Get(), &iv_desc, &in_view);
            if (FAILED(iv_hr) || !in_view) {
                RecordD3D11FallbackLocked(D3D11FallbackReason::kVpInputViewFailed, iv_hr);
                release_slot_on_fail();
                return nullptr;
            }
            if (vp_input_view_cache_.size() >= kMaxInputViewCache) {
                vp_input_view_cache_.clear();
            }
            vp_input_view_cache_[iv_key] = in_view;
        }

        RECT src_rect{
            static_cast<LONG>((std::max)(0, d3d_fb.CropX())),
            static_cast<LONG>((std::max)(0, d3d_fb.CropY())),
            static_cast<LONG>((std::min<int>)(static_cast<int>(src_desc.Width),
                                             (std::max)(0, d3d_fb.CropX()) + d3d_fb.CropWidth())),
            static_cast<LONG>((std::min<int>)(static_cast<int>(src_desc.Height),
                                             (std::max)(0, d3d_fb.CropY()) + d3d_fb.CropHeight())),
        };
        if (src_rect.right <= src_rect.left || src_rect.bottom <= src_rect.top) {
            src_rect = RECT{0, 0, static_cast<LONG>(src_desc.Width), static_cast<LONG>(src_desc.Height)};
        }
        RECT dst_rect{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};

        video_ctx_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        video_ctx_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src_rect);
        video_ctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst_rect);
        video_ctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst_rect);

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view.Get();
        const HRESULT blt_hr = video_ctx_->VideoProcessorBlt(vp_.Get(), out_view.Get(), 0, 1, &stream);
        if (FAILED(blt_hr)) {
            RecordD3D11FallbackLocked(D3D11FallbackReason::kVpBltFailed, blt_hr);
            release_slot_on_fail();
            return nullptr;
        }
        // No unconditional Flush(): same-device MF shares this context in FIFO order, and
        // keyed-mutex ReleaseSync(0) provides cross-device visibility. Signal an event query
        // so the slot cannot be overwritten until the GPU finishes reading it.
        if (done_query) {
            d3d_context_->End(done_query.Get());
            std::lock_guard<std::mutex> lock(nv12_pool_state_->mutex);
            if (slot_index < nv12_pool_state_->slots.size()) {
                nv12_pool_state_->slots[slot_index].query_pending = true;
            }
        }

        ComPtr<IMFSample> sample = WrapNv12TextureAsSampleLocked(
            slot_index, dst_tex.Get(), 0, /*track_pool_slot=*/true, pts_100ns, dur_100ns);
        if (!sample) {
            release_slot_on_fail();
        } else {
            km_guard.release_key = 0;
        }
        return sample;
    }

    bool TryReadbackD3D11ToNv12WithCachedStagingLocked(const WinD3D11NativeFrameBuffer& d3d_fb,
                                                       uint8_t* dst_y,
                                                       uint8_t* dst_uv,
                                                       size_t w,
                                                       size_t h) {
        ID3D11Texture2D* tex = d3d_fb.D3D11Texture();
        ID3D11Device* dev = d3d_fb.D3D11Device();
        if (!tex || !dev || !dst_y || !dst_uv) return false;

        ComPtr<IDXGIKeyedMutex> km;
        (void)tex->QueryInterface(IID_PPV_ARGS(&km));
        struct KmGuard {
            IDXGIKeyedMutex* km{nullptr};
            bool locked{false};
            ~KmGuard() {
                if (locked && km) (void)km->ReleaseSync(0);
            }
        } km_guard{km.Get(), false};
        if (km) {
            if (km->AcquireSync(1, 16) != S_OK) return false;
            km_guard.locked = true;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        tex->GetDesc(&src_desc);
        if ((src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
             src_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
             src_desc.Format != DXGI_FORMAT_NV12) ||
            src_desc.Width != w || src_desc.Height != h ||
            d3d_fb.CropX() != 0 || d3d_fb.CropY() != 0 ||
            d3d_fb.CropWidth() != static_cast<int>(w) ||
            d3d_fb.CropHeight() != static_cast<int>(h)) {
            return false;
        }

        if (!staging_tex_ || staging_dev_.Get() != dev ||
            staging_desc_.Width != src_desc.Width ||
            staging_desc_.Height != src_desc.Height ||
            staging_desc_.Format != src_desc.Format) {
            staging_tex_.Reset();
            staging_dev_ = dev;
            staging_desc_ = src_desc;
            staging_desc_.MipLevels = 1;
            staging_desc_.ArraySize = 1;
            staging_desc_.SampleDesc.Count = 1;
            staging_desc_.SampleDesc.Quality = 0;
            staging_desc_.Usage = D3D11_USAGE_STAGING;
            staging_desc_.BindFlags = 0;
            staging_desc_.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            staging_desc_.MiscFlags = 0;
            if (FAILED(dev->CreateTexture2D(&staging_desc_, nullptr, &staging_tex_)) || !staging_tex_) {
                staging_tex_.Reset();
                staging_dev_.Reset();
                return false;
            }
        }

        ComPtr<ID3D11DeviceContext> ctx;
        dev->GetImmediateContext(&ctx);
        if (!ctx) return false;

        const auto rb_t0 = std::chrono::steady_clock::now();
        ctx->CopySubresourceRegion(
            staging_tex_.Get(), 0, 0, 0, 0, tex, d3d_fb.D3D11SubresourceIndex(), nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging_tex_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const auto rb_t1 = std::chrono::steady_clock::now();
        g_win_cpu_readback_count.fetch_add(1, std::memory_order_relaxed);
        g_win_cpu_readback_us.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(rb_t1 - rb_t0).count()),
            std::memory_order_relaxed);

        const auto* base = static_cast<const uint8_t*>(mapped.pData);
        const int pitch = static_cast<int>(mapped.RowPitch);
        int rc = -1;
        if (src_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
            rc = libyuv::ARGBToNV12(base, pitch,
                                    dst_y, static_cast<int>(w),
                                    dst_uv, static_cast<int>(w),
                                    static_cast<int>(w), static_cast<int>(h));
        } else if (src_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
            rc = libyuv::ABGRToNV12(base, pitch,
                                    dst_y, static_cast<int>(w),
                                    dst_uv, static_cast<int>(w),
                                    static_cast<int>(w), static_cast<int>(h));
        } else if (src_desc.Format == DXGI_FORMAT_NV12) {
            const uint8_t* src_uv = base + static_cast<size_t>(src_desc.Height) * static_cast<size_t>(pitch);
            libyuv::CopyPlane(base, pitch, dst_y, static_cast<int>(w),
                              static_cast<int>(w), static_cast<int>(h));
            libyuv::CopyPlane(src_uv, pitch, dst_uv, static_cast<int>(w),
                              static_cast<int>(w), static_cast<int>((h + 1) / 2));
            rc = 0;
        }
        ctx->Unmap(staging_tex_.Get(), 0);
        return rc == 0;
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
            } else if (fb->type() == ::webrtc::VideoFrameBuffer::Type::kNative &&
                       fb->storage_representation() == "rocc_d3d11_texture2d" &&
                       TryReadbackD3D11ToNv12WithCachedStagingLocked(
                           *static_cast<const WinD3D11NativeFrameBuffer*>(fb.get()),
                           dst, dst + y_bytes, w, h)) {
                // Direct cached-staging readback -> NV12 (skips intermediate I420 conversion).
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
                const DWORD min_floor = std::max<DWORD>(256 * 1024, width_ * height_);
                const DWORD alloc_sz = std::max<DWORD>(stream_info.cbSize, min_floor);
                ComPtr<IMFMediaBuffer> mem;
                if (!AcquirePooledMfSample(output_sample_pool_, alloc_sz, &local_sample, &mem)) {
                    return false;
                }
                (void)mem->SetCurrentLength(0);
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
            const size_t total_size = seq_header_.size() + static_cast<size_t>(cur_len);
            auto enc_buf = ::webrtc::EncodedImageBuffer::Create(total_size);
            if (enc_buf && enc_buf->data()) {
                std::memcpy(enc_buf->data(), seq_header_.data(), seq_header_.size());
                std::memcpy(enc_buf->data() + seq_header_.size(), data, static_cast<size_t>(cur_len));
                encoded.SetEncodedData(std::move(enc_buf));
            }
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
    SamplePtsState pts_state_{};
    mutable std::mutex rate_mutex_;
    uint32_t pending_bitrate_bps_{0};
    uint32_t pending_fps_{0};
    bool pending_rate_dirty_{false};
    bool paused_{false};
    int consecutive_async_drain_misses_{0};
    std::vector<PooledMfSample> input_sample_pool_;
    std::vector<PooledMfSample> output_sample_pool_;
    bool logged_mean_bitrate_fail_{false};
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
    ComPtr<ID3D11VideoDevice> video_dev_;
    ComPtr<ID3D11VideoContext> video_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    UINT vp_src_w_{0};
    UINT vp_src_h_{0};
    DXGI_FORMAT vp_src_fmt_{DXGI_FORMAT_UNKNOWN};
    void RecordD3D11FallbackLocked(D3D11FallbackReason reason, HRESULT hr) {
        if (d3d11_fallback_reason_ == D3D11FallbackReason::kNone) {
            d3d11_fallback_reason_ = reason;
        }
        if (!logged_d3d11_fallback_) {
            logged_d3d11_fallback_ = true;
            std::fprintf(stderr,
                         "[WinMfVideoEncoder] D3D11 input path disabled/unavailable for %s "
                         "reason=%s hr=0x%08lx\n",
                         adapter_name_.c_str(),
                         D3D11FallbackReasonName(reason),
                         static_cast<unsigned long>(hr));
        }
    }

    std::shared_ptr<Nv12PoolState> nv12_pool_state_;
    ComPtr<Nv12SlotReleaser> nv12_releaser_;
    std::unordered_map<HANDLE, SharedTexEntry> shared_tex_cache_;
    std::unordered_map<VpInputViewKey, ComPtr<ID3D11VideoProcessorInputView>, VpInputViewKeyHash>
        vp_input_view_cache_;
    ComPtr<ID3D11Texture2D> staging_tex_;
    ComPtr<ID3D11Device> staging_dev_;
    D3D11_TEXTURE2D_DESC staging_desc_{};
    bool supports_d3d11_input_{false};
    D3D11FallbackReason d3d11_fallback_reason_{D3D11FallbackReason::kNone};
    bool logged_d3d11_fallback_{false};
    bool logged_tracked_sample_fallback_{false};
    bool logged_nv12_pool_exhausted_{false};
    uint64_t d3d11_samples_accepted_{0};
    uint64_t cpu_fallback_samples_{0};
};

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> TryCreateWinMfD3D11FrameBuffer(
    IMFSample* sample, int width, int height, int crop_x, int crop_y, int crop_width, int crop_height);

class WinMfVideoDecoder final : public ::webrtc::VideoDecoder {
public:
    WinMfVideoDecoder(MfCodecKind kind, bool prefer_hw_codecs, bool has_sw_fallback)
        : kind_(kind),
          desc_(GetMfCodecDescriptor(kind)),
          prefer_hw_codecs_(prefer_hw_codecs),
          has_sw_fallback_(has_sw_fallback) {
        auto probe = ProbeFirstMft(kind_, /*is_encoder=*/false, prefer_hw_codecs_);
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

        const auto candidates = EnumerateMftCandidates(kind_, /*is_encoder=*/false, prefer_hw_codecs_);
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

        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        if (!AcquirePooledMfSample(input_sample_pool_, input_image.size(), &sample, &buf)) {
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

        if (input_image.frame_type() == ::webrtc::VideoFrameType::kVideoFrameKey) {
            (void)sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
        } else {
            (void)sample->DeleteItem(MFSampleExtension_CleanPoint);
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
                return FailCode();
            }
            hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            if (FAILED(hr)) {
                pending_timestamps_.pop_back();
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
            hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                DrainSyncOutputsLocked();
                hr = transform_->ProcessInput(input_stream_id_, sample.Get(), 0);
            }
            if (FAILED(hr)) {
                pending_timestamps_.pop_back();
                return FailCode();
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
        if (native_output_active_) {
            info.implementation_name += " + D3D11-native-output";
        }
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
        if (d3d_manager_set_ && transform_) {
            (void)transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        }
        d3d_manager_set_ = false;
        native_output_active_ = false;
        dxgi_manager_.Reset();
        d3d_device_.Reset();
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
        input_sample_pool_.clear();
        output_sample_pool_.clear();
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
        const bool have_stream_counts = SUCCEEDED(transform_->GetStreamCount(&in_count, &out_count));
        if (have_stream_counts && in_count > 0 && out_count > 0) {
            std::vector<DWORD> in_ids(in_count);
            std::vector<DWORD> out_ids(out_count);
            if (SUCCEEDED(transform_->GetStreamIDs(in_count, in_ids.data(), out_count, out_ids.data()))) {
                input_stream_id_ = in_ids[0];
                output_stream_id_ = out_ids[0];
            }
        }

        // Opt into D3D11 output only when the MFT explicitly advertises support
        // and has exactly one output stream. Any setup failure leaves the existing
        // CPU-backed output path available.
        if (have_stream_counts && out_count == 1) {
            ComPtr<IMFAttributes> mft_attrs;
            UINT32 d3d11_aware = 0;
            if (SUCCEEDED(transform_->GetAttributes(&mft_attrs)) && mft_attrs &&
                SUCCEEDED(mft_attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware)) && d3d11_aware != 0) {
                // Use the adapter associated with this hardware MFT. A device from a
                // different adapter can make the decoder reject the manager or force
                // an avoidable cross-adapter copy. If the MFT LUID cannot be resolved,
                // retain the existing CPU-backed output path.
                ComPtr<IDXGIAdapter1> matched_adapter = FindAdapterForMft(cand.activate.Get());
                if (!matched_adapter) {
                    std::fprintf(stderr,
                                 "[WinMfVideoDecoder] D3D11 output disabled for %s: no matching DXGI adapter for MFT LUID; falling back to CPU output.\n",
                                 cand.friendly_name.c_str());
                } else {
                    D3D_FEATURE_LEVEL feature_level{};
                    HRESULT d3d_hr = ::D3D11CreateDevice(
                        matched_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                        &d3d_device_, &feature_level, nullptr);
                    if (FAILED(d3d_hr) || !d3d_device_) {
                        std::fprintf(stderr,
                                     "[WinMfVideoDecoder] D3D11 output disabled for %s: D3D11CreateDevice failed hr=0x%08lx; falling back to CPU output.\n",
                                     cand.friendly_name.c_str(), static_cast<unsigned long>(d3d_hr));
                        d3d_device_.Reset();
                    } else {
                        // The decoded texture may be consumed/read back on WebRTC
                        // worker threads different from the MFT output thread.
                        ComPtr<ID3D10Multithread> multithread;
                        if (SUCCEEDED(d3d_device_.As(&multithread)) && multithread) {
                            multithread->SetMultithreadProtected(TRUE);
                        }
                        UINT reset_token = 0;
                        HRESULT mgr_hr = ::MFCreateDXGIDeviceManager(&reset_token, &dxgi_manager_);
                        if (SUCCEEDED(mgr_hr) && dxgi_manager_) {
                            mgr_hr = dxgi_manager_->ResetDevice(d3d_device_.Get(), reset_token);
                        }
                        if (SUCCEEDED(mgr_hr) && dxgi_manager_) {
                            mgr_hr = transform_->ProcessMessage(
                                MFT_MESSAGE_SET_D3D_MANAGER,
                                reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get()));
                        }
                        if (SUCCEEDED(mgr_hr) && dxgi_manager_) {
                            d3d_manager_set_ = true;
                        } else {
                            std::fprintf(stderr,
                                         "[WinMfVideoDecoder] D3D11 output disabled for %s: DXGI manager setup failed hr=0x%08lx; falling back to CPU output.\n",
                                         cand.friendly_name.c_str(), static_cast<unsigned long>(mgr_hr));
                            dxgi_manager_.Reset();
                            d3d_device_.Reset();
                        }
                    }
                }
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
                const DWORD buf_w = std::max<DWORD>(coded_width_, out_width_);
                const DWORD buf_h = std::max<DWORD>(coded_height_, out_height_);
                const DWORD fallback_sz = std::max<DWORD>(1, buf_w * buf_h * 3 / 2);
                const DWORD alloc_sz = std::max<DWORD>(stream_info.cbSize, fallback_sz);
                ComPtr<IMFMediaBuffer> mem;
                if (!AcquirePooledMfSample(output_sample_pool_, alloc_sz, &local_sample, &mem)) {
                    return false;
                }
                (void)mem->SetCurrentLength(0);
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

        // DXGI-backed NV12 output can stay native through the WebRTC frame. The
        // frame retains the IMFSample, preventing the decoder from recycling its
        // surface until the final downstream reference is released.
        if (output_is_nv12_) {
            auto native_fb = TryCreateWinMfD3D11FrameBuffer(
                sample, static_cast<int>(out_width_), static_cast<int>(out_height_),
                static_cast<int>(crop_x_), static_cast<int>(crop_y_),
                static_cast<int>(out_width_), static_cast<int>(out_height_));
            if (native_fb) {
                native_output_active_ = true;
                LONGLONG out_pts_100ns = -1;
                (void)sample->GetSampleTime(&out_pts_100ns);
                const PendingTimestamp ts = ConsumePendingByPts(pending_timestamps_, out_pts_100ns);
                ::webrtc::VideoFrame decoded = ::webrtc::VideoFrame::Builder()
                    .set_video_frame_buffer(std::move(native_fb))
                    .set_rtp_timestamp(ts.rtp_timestamp)
                    .set_ntp_time_ms(ts.ntp_time_ms)
                    .build();
                callback_->Decoded(decoded);
                return;
            }
        }
        native_output_active_ = false;

        const int w = static_cast<int>(out_width_);
        const int h = static_cast<int>(out_height_);
        const int cx = static_cast<int>(crop_x_ & ~1u);
        const int cy = static_cast<int>(crop_y_ & ~1u);
        const int plane_w = std::max(w + cx, static_cast<int>(coded_width_));
        const int plane_h = std::max(h + cy, static_cast<int>(coded_height_));
        ::webrtc::scoped_refptr<::webrtc::NV12Buffer> nv12;
        ::webrtc::scoped_refptr<::webrtc::I420Buffer> i420;
        if (output_is_nv12_) {
            nv12 = ::webrtc::NV12Buffer::Create(w, h);
            if (!nv12) return;
        } else {
            i420 = ::webrtc::I420Buffer::Create(w, h);
            if (!i420) return;
        }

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
                    libyuv::CopyPlane(y_ptr, eff_stride, nv12->MutableDataY(), nv12->StrideY(), w, h);
                    libyuv::CopyPlane(uv_ptr, eff_stride, nv12->MutableDataUV(), nv12->StrideUV(),
                                      ((w + 1) / 2) * 2, (h + 1) / 2);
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
                    libyuv::CopyPlane(y_ptr, eff_stride, nv12->MutableDataY(), nv12->StrideY(), w, h);
                    libyuv::CopyPlane(uv_ptr, eff_stride, nv12->MutableDataUV(), nv12->StrideUV(),
                                      ((w + 1) / 2) * 2, (h + 1) / 2);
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

        ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> out_fb =
            nv12 ? ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer>(nv12)
                 : ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer>(i420);

        ::webrtc::VideoFrame decoded = ::webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(std::move(out_fb))
            .set_rtp_timestamp(ts.rtp_timestamp)
            .set_ntp_time_ms(ts.ntp_time_ms)
            .build();
        callback_->Decoded(decoded);
    }

    int32_t FailCode() const noexcept {
        return has_sw_fallback_ ? WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE : WEBRTC_VIDEO_CODEC_ERROR;
    }

    MfCodecKind kind_;
    const MfCodecDescriptor& desc_;
    bool prefer_hw_codecs_{true};
    bool has_sw_fallback_{false};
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
    std::vector<PooledMfSample> input_sample_pool_;
    std::vector<PooledMfSample> output_sample_pool_;

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<MfAsyncEventPump> async_pump_;
    ComPtr<ICodecAPI> codec_api_;
    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    bool d3d_manager_set_{false};
    std::atomic<bool> native_output_active_{false};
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
    WinHardwareVideoDecoderFactory(std::unique_ptr<::webrtc::VideoDecoderFactory> builtin,
                                   bool prefer_hw_codecs)
        : builtin_(std::move(builtin)),
          prefer_hw_codecs_(prefer_hw_codecs) {
        mf_h264_ = ProbeFirstMft(MfCodecKind::kH264, /*is_encoder=*/false, prefer_hw_codecs_);
        mf_h265_ = ProbeFirstMft(MfCodecKind::kH265, /*is_encoder=*/false, prefer_hw_codecs_);
        mf_av1_ = ProbeFirstMft(MfCodecKind::kAv1, /*is_encoder=*/false, prefer_hw_codecs_);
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
            auto sw = builtin_->Create(env, format);
            if (!prefer_hw_codecs_ && !probe->is_hardware && sw) {
                return sw;
            }
            auto mf = std::make_unique<WinMfVideoDecoder>(*kind, prefer_hw_codecs_, sw != nullptr);
            if (sw) {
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
    bool prefer_hw_codecs_{true};
    MftProbeInfo mf_h264_;
    MftProbeInfo mf_h265_;
    MftProbeInfo mf_av1_;
};

class WinSdkD3D11VideoFrameBuffer : public WinD3D11NativeFrameBuffer {
public:
    WinSdkD3D11VideoFrameBuffer(ComPtr<ID3D11Texture2D> texture,
                                ComPtr<ID3D11Device> device,
                                int adapted_w,
                                int adapted_h,
                                int crop_w,
                                int crop_h,
                                int crop_x,
                                int crop_y,
                                void* retain_token = nullptr,
                                void (*release_fn)(void*) = nullptr,
                                ::webrtc::scoped_refptr<const VideoFrameBuffer> parent_ref = nullptr,
                                UINT subresource_index = 0,
                                ComPtr<IMFSample> retained_sample = nullptr)
        : texture_(std::move(texture)),
          device_(std::move(device)),
          adapted_w_(adapted_w),
          adapted_h_(adapted_h),
          crop_w_(crop_w),
          crop_h_(crop_h),
          crop_x_(crop_x),
          crop_y_(crop_y),
          retain_token_(retain_token),
          release_fn_(release_fn),
          parent_ref_(std::move(parent_ref)),
          subresource_index_(subresource_index),
          retained_sample_(std::move(retained_sample)) {}

    Type type() const override { return Type::kNative; }
    int width() const override { return adapted_w_; }
    int height() const override { return adapted_h_; }
    std::string storage_representation() const override { return "rocc_d3d11_texture2d"; }

    ID3D11Texture2D* D3D11Texture() const noexcept override { return texture_.Get(); }
    ID3D11Device* D3D11Device() const noexcept override { return device_.Get(); }
    int CropX() const noexcept override { return crop_x_; }
    int CropY() const noexcept override { return crop_y_; }
    int CropWidth() const noexcept override { return crop_w_; }
    int CropHeight() const noexcept override { return crop_h_; }
    UINT D3D11SubresourceIndex() const noexcept override { return subresource_index_; }

    ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> CropAndScale(
        int offset_x,
        int offset_y,
        int crop_width,
        int crop_height,
        int scaled_width,
        int scaled_height) override {
        if (crop_width <= 0 || crop_height <= 0 || scaled_width <= 0 || scaled_height <= 0) {
            return nullptr;
        }
        const int next_x = crop_x_ + (offset_x * crop_w_) / std::max(1, adapted_w_);
        const int next_y = crop_y_ + (offset_y * crop_h_) / std::max(1, adapted_h_);
        const int next_cw = std::max(1, (crop_width * crop_w_) / std::max(1, adapted_w_));
        const int next_ch = std::max(1, (crop_height * crop_h_) / std::max(1, adapted_h_));
        // Retain self via COM refcounts directly on texture_ / device_.
        return ::webrtc::make_ref_counted<WinSdkD3D11VideoFrameBuffer>(
            texture_, device_, scaled_width, scaled_height,
            next_cw, next_ch, next_x, next_y, nullptr, nullptr,
            ::webrtc::scoped_refptr<const VideoFrameBuffer>(this), subresource_index_, retained_sample_);
    }

    ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> GetMappedFrameBuffer(
        std::span<Type> types) override {
        bool wants_nv12 = false;
        bool wants_i420 = false;
        for (Type t : types) {
            if (t == Type::kNV12) wants_nv12 = true;
            if (t == Type::kI420) wants_i420 = true;
        }
        if (wants_nv12) {
            if (auto nv12 = ReadbackToNV12()) {
                return nv12;
            }
        }
        if (wants_i420) {
            return ToI420();
        }
        return nullptr;
    }

    ::webrtc::scoped_refptr<::webrtc::I420BufferInterface> ToI420() override {
        if (!texture_ || !device_) return nullptr;
        D3D11_TEXTURE2D_DESC src_desc{};
        texture_->GetDesc(&src_desc);

        ComPtr<ID3D11DeviceContext> ctx;
        device_->GetImmediateContext(&ctx);
        if (!ctx) return nullptr;

        D3D11_TEXTURE2D_DESC stg_desc = src_desc;
        stg_desc.MipLevels = 1;
        stg_desc.ArraySize = 1;
        stg_desc.SampleDesc.Count = 1;
        stg_desc.SampleDesc.Quality = 0;
        stg_desc.Usage = D3D11_USAGE_STAGING;
        stg_desc.BindFlags = 0;
        stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stg_desc.MiscFlags = 0;

        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device_->CreateTexture2D(&stg_desc, nullptr, &staging)) || !staging) {
            return nullptr;
        }
        const auto rb_t0 = std::chrono::steady_clock::now();
        ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture_.Get(), subresource_index_, nullptr);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return nullptr;
        }
        const auto rb_t1 = std::chrono::steady_clock::now();
        g_win_cpu_readback_count.fetch_add(1, std::memory_order_relaxed);
        g_win_cpu_readback_us.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(rb_t1 - rb_t0).count()),
            std::memory_order_relaxed);

        const int cx = std::max(0, std::min(crop_x_, static_cast<int>(src_desc.Width) - 1));
        const int cy = std::max(0, std::min(crop_y_, static_cast<int>(src_desc.Height) - 1));
        const int cw = std::max(1, std::min(crop_w_, static_cast<int>(src_desc.Width) - cx));
        const int ch = std::max(1, std::min(crop_h_, static_cast<int>(src_desc.Height) - cy));
        const int pitch = static_cast<int>(mapped.RowPitch);
        const auto* base = static_cast<const uint8_t*>(mapped.pData);

        auto roi_i420 = ::webrtc::I420Buffer::Create(cw, ch);
        bool ok = false;
        if (roi_i420) {
            if (src_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                const uint8_t* ptr = base + static_cast<size_t>(cy) * pitch + static_cast<size_t>(cx) * 4u;
                ok = (libyuv::ARGBToI420(ptr, pitch,
                                         roi_i420->MutableDataY(), roi_i420->StrideY(),
                                         roi_i420->MutableDataU(), roi_i420->StrideU(),
                                         roi_i420->MutableDataV(), roi_i420->StrideV(),
                                         cw, ch) == 0);
            } else if (src_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                const uint8_t* ptr = base + static_cast<size_t>(cy) * pitch + static_cast<size_t>(cx) * 4u;
                ok = (libyuv::ABGRToI420(ptr, pitch,
                                         roi_i420->MutableDataY(), roi_i420->StrideY(),
                                         roi_i420->MutableDataU(), roi_i420->StrideU(),
                                         roi_i420->MutableDataV(), roi_i420->StrideV(),
                                         cw, ch) == 0);
            } else if (src_desc.Format == DXGI_FORMAT_NV12) {
                const int cx_e = cx & ~1;
                const int cy_e = cy & ~1;
                const uint8_t* y_ptr = base + static_cast<size_t>(cy_e) * pitch + cx_e;
                const uint8_t* uv_ptr =
                    base + (static_cast<size_t>(src_desc.Height) + static_cast<size_t>(cy_e / 2)) * pitch + cx_e;
                ok = (libyuv::NV12ToI420(y_ptr, pitch, uv_ptr, pitch,
                                         roi_i420->MutableDataY(), roi_i420->StrideY(),
                                         roi_i420->MutableDataU(), roi_i420->StrideU(),
                                         roi_i420->MutableDataV(), roi_i420->StrideV(),
                                         cw, ch) == 0);
            }
        }
        ctx->Unmap(staging.Get(), 0);
        if (!ok || !roi_i420) return nullptr;
        if (cw == adapted_w_ && ch == adapted_h_) {
            return roi_i420;
        }
        auto scaled = ::webrtc::I420Buffer::Create(adapted_w_, adapted_h_);
        if (!scaled) return nullptr;
        scaled->ScaleFrom(*roi_i420);
        return scaled;
    }

protected:
    ~WinSdkD3D11VideoFrameBuffer() override {
        texture_.Reset();
        device_.Reset();
        if (release_fn_ && retain_token_) {
            release_fn_(retain_token_);
        }
    }

private:
    ::webrtc::scoped_refptr<::webrtc::NV12Buffer> ReadbackToNV12() {
        if (!texture_ || !device_) return nullptr;
        D3D11_TEXTURE2D_DESC src_desc{};
        texture_->GetDesc(&src_desc);
        if (src_desc.Format != DXGI_FORMAT_NV12) return nullptr;
        ComPtr<ID3D11DeviceContext> ctx;
        device_->GetImmediateContext(&ctx);
        if (!ctx) return nullptr;

        D3D11_TEXTURE2D_DESC stg_desc = src_desc;
        stg_desc.MipLevels = 1;
        stg_desc.ArraySize = 1;
        stg_desc.SampleDesc.Count = 1;
        stg_desc.SampleDesc.Quality = 0;
        stg_desc.Usage = D3D11_USAGE_STAGING;
        stg_desc.BindFlags = 0;
        stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stg_desc.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device_->CreateTexture2D(&stg_desc, nullptr, &staging)) || !staging) {
            return nullptr;
        }
        const auto rb_t0 = std::chrono::steady_clock::now();
        ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture_.Get(), subresource_index_, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return nullptr;
        }
        const auto rb_t1 = std::chrono::steady_clock::now();
        g_win_cpu_readback_count.fetch_add(1, std::memory_order_relaxed);
        g_win_cpu_readback_us.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(rb_t1 - rb_t0).count()),
            std::memory_order_relaxed);
        const int cx = std::max(0, crop_x_ & ~1);
        const int cy = std::max(0, crop_y_ & ~1);
        const int cw = std::max(1, std::min(crop_w_, static_cast<int>(src_desc.Width) - cx));
        const int ch = std::max(1, std::min(crop_h_, static_cast<int>(src_desc.Height) - cy));
        const int pitch = static_cast<int>(mapped.RowPitch);
        const auto* base = static_cast<const uint8_t*>(mapped.pData);
        const uint8_t* y_ptr = base + static_cast<size_t>(cy) * pitch + cx;
        const uint8_t* uv_ptr = base + (static_cast<size_t>(src_desc.Height) + static_cast<size_t>(cy / 2)) * pitch + cx;
        auto out = ::webrtc::NV12Buffer::Create(adapted_w_, adapted_h_);
        if (out) {
            if (cw == adapted_w_ && ch == adapted_h_) {
                libyuv::CopyPlane(y_ptr, pitch, out->MutableDataY(), out->StrideY(), adapted_w_, adapted_h_);
                libyuv::CopyPlane(uv_ptr, pitch, out->MutableDataUV(), out->StrideUV(),
                                  ((adapted_w_ + 1) / 2) * 2, (adapted_h_ + 1) / 2);
            } else {
                libyuv::NV12Scale(y_ptr, pitch, uv_ptr, pitch, cw, ch,
                                  out->MutableDataY(), out->StrideY(),
                                  out->MutableDataUV(), out->StrideUV(),
                                  adapted_w_, adapted_h_, libyuv::kFilterBox);
            }
        }
        ctx->Unmap(staging.Get(), 0);
        return out;
    }

    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11Device> device_;
    int adapted_w_{0};
    int adapted_h_{0};
    int crop_w_{0};
    int crop_h_{0};
    int crop_x_{0};
    int crop_y_{0};
    void* retain_token_{nullptr};
    void (*release_fn_)(void*){nullptr};
    ::webrtc::scoped_refptr<const VideoFrameBuffer> parent_ref_;
    UINT subresource_index_{0};
    ComPtr<IMFSample> retained_sample_;
};

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> TryCreateWinMfD3D11FrameBuffer(
    IMFSample* sample, int width, int height, int crop_x, int crop_y, int crop_width, int crop_height) {
    if (!sample || width <= 0 || height <= 0) return nullptr;
    ComPtr<IMFMediaBuffer> media_buffer;
    ComPtr<IMFDXGIBuffer> dxgi_buffer;
    if (FAILED(sample->GetBufferByIndex(0, &media_buffer)) || !media_buffer ||
        FAILED(media_buffer.As(&dxgi_buffer)) || !dxgi_buffer) return nullptr;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(dxgi_buffer->GetResource(IID_PPV_ARGS(&texture))) || !texture) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12) return nullptr;
    if (crop_width <= 0 || crop_height <= 0 || crop_x < 0 || crop_y < 0 ||
        (crop_x & 1) != 0 || (crop_y & 1) != 0 ||
        static_cast<UINT>(crop_x) >= desc.Width ||
        static_cast<UINT>(crop_y) >= desc.Height ||
        static_cast<UINT>(crop_width) > desc.Width - static_cast<UINT>(crop_x) ||
        static_cast<UINT>(crop_height) > desc.Height - static_cast<UINT>(crop_y)) {
        return nullptr;
    }
    UINT subresource_index = 0;
    if (FAILED(dxgi_buffer->GetSubresourceIndex(&subresource_index)) ||
        subresource_index >= desc.MipLevels * desc.ArraySize) return nullptr;
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    if (!device) return nullptr;
    ComPtr<IMFSample> retained_sample = sample;
    return ::webrtc::make_ref_counted<WinSdkD3D11VideoFrameBuffer>(
        std::move(texture), std::move(device), width, height,
        crop_width, crop_height, crop_x, crop_y, nullptr, nullptr, nullptr,
        subresource_index, std::move(retained_sample));
}

}  // namespace

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateWinVideoEncoderFactory(
    bool prefer_hw_codecs) {
    return std::make_unique<WinHardwareVideoEncoderFactory>(
        ::webrtc::CreateBuiltinVideoEncoderFactory(), prefer_hw_codecs);
}

std::unique_ptr<::webrtc::VideoDecoderFactory> CreateWinVideoDecoderFactory(
    bool prefer_hw_codecs) {
    return std::make_unique<WinHardwareVideoDecoderFactory>(
        ::webrtc::CreateBuiltinVideoDecoderFactory(), prefer_hw_codecs);
}

bool WinInspectAndRetainD3D11Texture(void* d3d11_texture2d,
                                      void* d3d11_device,
                                      int* out_width,
                                      int* out_height,
                                      int* out_pixel_format,
                                      void** out_retained_tex,
                                      void** out_retained_dev) {
    if (!d3d11_texture2d || !out_width || !out_height || !out_pixel_format ||
        !out_retained_tex || !out_retained_dev) {
        return false;
    }
    auto* tex = static_cast<ID3D11Texture2D*>(d3d11_texture2d);
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0 || desc.Width > 16384 || desc.Height > 16384) {
        return false;
    }
    int mapped_fmt = -1;
    if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        mapped_fmt = static_cast<int>(NativePixelFormat::BGRA);
    } else if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        mapped_fmt = static_cast<int>(NativePixelFormat::RGBA);
    } else if (desc.Format == DXGI_FORMAT_NV12) {
        mapped_fmt = static_cast<int>(NativePixelFormat::NV12);
    } else {
        return false;
    }
    ID3D11Device* dev = static_cast<ID3D11Device*>(d3d11_device);
    if (dev) {
        dev->AddRef();
    } else {
        tex->GetDevice(&dev);
    }
    if (!dev) return false;
    tex->AddRef();
    *out_width = static_cast<int>(desc.Width);
    *out_height = static_cast<int>(desc.Height);
    *out_pixel_format = mapped_fmt;
    *out_retained_tex = tex;
    *out_retained_dev = dev;
    return true;
}

void WinReleaseD3D11Texture(void* retained_tex, void* retained_dev) {
    if (retained_tex) {
        static_cast<ID3D11Texture2D*>(retained_tex)->Release();
    }
    if (retained_dev) {
        static_cast<ID3D11Device*>(retained_dev)->Release();
    }
}

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> WinWrapD3D11Texture(
    void* d3d11_texture2d,
    void* d3d11_device,
    int adapted_width,
    int adapted_height,
    int crop_width,
    int crop_height,
    int crop_x,
    int crop_y,
    void* retain_token,
    void* (*retain_fn)(void*),
    void (*release_fn)(void*)) {
    if (!d3d11_texture2d) return nullptr;
    auto* tex = static_cast<ID3D11Texture2D*>(d3d11_texture2d);
    ComPtr<ID3D11Device> dev;
    if (d3d11_device) {
        dev = static_cast<ID3D11Device*>(d3d11_device);
    } else {
        tex->GetDevice(&dev);
    }
    if (!dev) return nullptr;
    void* pinned = (retain_fn && retain_token) ? retain_fn(retain_token) : nullptr;
    return ::webrtc::make_ref_counted<WinSdkD3D11VideoFrameBuffer>(
        ComPtr<ID3D11Texture2D>(tex),
        std::move(dev),
        adapted_width,
        adapted_height,
        crop_width,
        crop_height,
        crop_x,
        crop_y,
        pinned,
        release_fn);
}

void WinProbeHardwareCodecSupport(bool prefer_hw_codecs,
                                  bool* h264_enc,
                                  bool* h264_dec,
                                  bool* h265_enc,
                                  bool* h265_dec,
                                  bool* av1_enc,
                                  bool* av1_dec,
                                  std::string& adapter_out) {
    const auto h264_e = ProbeFirstMft(MfCodecKind::kH264, /*is_encoder=*/true, prefer_hw_codecs);
    const auto h264_d = ProbeFirstMft(MfCodecKind::kH264, /*is_encoder=*/false, prefer_hw_codecs);
    const auto h265_e = ProbeFirstMft(MfCodecKind::kH265, /*is_encoder=*/true, prefer_hw_codecs);
    const auto h265_d = ProbeFirstMft(MfCodecKind::kH265, /*is_encoder=*/false, prefer_hw_codecs);
    const auto av1_e = ProbeFirstMft(MfCodecKind::kAv1, /*is_encoder=*/true, prefer_hw_codecs);
    const auto av1_d = ProbeFirstMft(MfCodecKind::kAv1, /*is_encoder=*/false, prefer_hw_codecs);
    if (h264_enc) *h264_enc = h264_e.is_hardware;
    if (h264_dec) *h264_dec = h264_d.is_hardware;
    if (h265_enc) *h265_enc = h265_e.is_hardware;
    if (h265_dec) *h265_dec = h265_d.is_hardware;
    if (av1_enc) *av1_enc = av1_e.is_hardware;
    if (av1_dec) *av1_dec = av1_d.is_hardware;
    adapter_out = !h264_e.name.empty() ? h264_e.name
                : (!h264_d.name.empty() ? h264_d.name : "MediaFoundation");
}

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
