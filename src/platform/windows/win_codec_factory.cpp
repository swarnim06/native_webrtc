#include "platform/windows/win_codec_factory.h"

#ifdef _WIN32

#include <windows.h>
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
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/video_encoder_software_fallback_wrapper.h"
#include "common_video/h264/h264_common.h"
#include "modules/video_coding/codecs/h264/include/h264_globals.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "third_party/libyuv/include/libyuv/convert_from.h"
#include "third_party/libyuv/include/libyuv/planar_functions.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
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
    if (upper == "VP9") return 3;
    if (upper == "VP8") return 4;
    if (upper == "AV1") return 5;
    return 10;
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

std::string ProbeFirstHardwareH264Name() {
    ComMtaScope com;
    if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        return {};
    }
    struct MfShutdownGuard {
        ~MfShutdownGuard() { ::MFShutdown(); }
    } mf_guard;

    MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT hr = ::MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr,
        &out_info,
        &activates,
        &count);
    if (FAILED(hr) || !activates || count == 0) {
        if (activates) ::CoTaskMemFree(activates);
        return {};
    }

    std::string found_name = ReadActivateFriendlyName(activates[0]);
    if (found_name.empty()) {
        found_name = "Hardware H.264 MFT";
    }
    for (UINT32 i = 0; i < count; ++i) {
        if (activates[i]) activates[i]->Release();
    }
    ::CoTaskMemFree(activates);
    return found_name;
}

class WinMfH264VideoEncoder final : public ::webrtc::VideoEncoder {
public:
    explicit WinMfH264VideoEncoder(::webrtc::SdpVideoFormat format)
        : format_(std::move(format)), adapter_name_(ProbeFirstHardwareH264Name()) {}

    ~WinMfH264VideoEncoder() override {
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
        if (!codec_settings || codec_settings->codecType != ::webrtc::kVideoCodecH264 ||
            codec_settings->width == 0 || codec_settings->height == 0) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }
        if ((codec_settings->width & 1) != 0 || (codec_settings->height & 1) != 0) {
            return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
        }
        if (codec_settings->numberOfSimulcastStreams > 1) {
            return WEBRTC_VIDEO_CODEC_ERR_SIMULCAST_PARAMETERS_NOT_SUPPORTED;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        ReleaseLocked();

        ComMtaScope com;
        if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
        }
        mf_started_ = true;

        if (!CreateAndConfigureMftLocked(*codec_settings)) {
            ReleaseLocked();
            return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
        }

        width_ = codec_settings->width;
        height_ = codec_settings->height;
        fps_ = std::max<uint32_t>(1, codec_settings->maxFramerate > 0 ? codec_settings->maxFramerate : 30);
        target_bitrate_bps_ = std::max<uint32_t>(
            150'000,
            (codec_settings->startBitrate > 0 ? codec_settings->startBitrate : 2'000) * 1000u);
        frame_index_ = 0;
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
            return WEBRTC_VIDEO_CODEC_ERR_SIZE;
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

        ComPtr<IMFSample> input_sample = CreateInputSampleLocked(frame);
        if (!input_sample) {
            return WEBRTC_VIDEO_CODEC_ERROR;
        }

        PendingFrameMeta meta;
        meta.rtp_timestamp = frame.rtp_timestamp();
        meta.capture_time_ms = frame.render_time_ms();
        meta.ntp_time_ms = frame.ntp_time_ms();
        meta.width = static_cast<uint32_t>(frame.width());
        meta.height = static_cast<uint32_t>(frame.height());
        meta.rotation = frame.rotation();
        meta.encode_start_ms = frame.render_time_ms();
        pending_frames_.push_back(meta);

        HRESULT hr = S_OK;
        if (is_async_) {
            if (!WaitForAsyncNeedInputAndDrainOutputsLocked()) {
                pending_frames_.pop_back();
                return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
            }
            hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            if (FAILED(hr)) {
                pending_frames_.pop_back();
                return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
            }
            if (need_input_count_ > 0) --need_input_count_;
            DrainAsyncOutputsLocked(/*wait_first_ms=*/0);
        } else {
            hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                DrainSyncOutputsLocked();
                hr = transform_->ProcessInput(input_stream_id_, input_sample.Get(), 0);
            }
            if (FAILED(hr)) {
                pending_frames_.pop_back();
                return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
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
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitrate, &v);
            ::VariantClear(&v);
        }
        if (parameters.framerate_fps > 0.5) {
            fps_ = static_cast<uint32_t>(parameters.framerate_fps + 0.5);
        }
    }

    EncoderInfo GetEncoderInfo() const override {
        EncoderInfo info;
        info.implementation_name = adapter_name_.empty()
            ? "MediaFoundation-HW"
            : ("MediaFoundation-HW (" + adapter_name_ + ")");
        info.is_hardware_accelerated = true;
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
    struct PendingFrameMeta {
        uint32_t rtp_timestamp{0};
        int64_t capture_time_ms{0};
        int64_t ntp_time_ms{0};
        uint32_t width{0};
        uint32_t height{0};
        ::webrtc::VideoRotation rotation{::webrtc::kVideoRotation_0};
        int64_t encode_start_ms{0};
    };

    void ReleaseLocked() {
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
        pending_frames_.clear();
        initialized_ = false;
    }

    bool CreateAndConfigureMftLocked(const ::webrtc::VideoCodec& codec_settings) {
        MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Video, MFVideoFormat_H264};
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = ::MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            nullptr,
            &out_info,
            &activates,
            &count);
        if (FAILED(hr) || !activates || count == 0) {
            if (activates) ::CoTaskMemFree(activates);
            return false;
        }

        for (UINT32 i = 0; i < count; ++i) {
            if (!transform_ && activates[i]) {
                ComPtr<IMFTransform> candidate;
                if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&candidate))) && candidate) {
                    activate_ = activates[i];
                    transform_ = candidate;
                    adapter_name_ = ReadActivateFriendlyName(activates[i]);
                }
            }
            if (activates[i]) activates[i]->Release();
        }
        ::CoTaskMemFree(activates);
        if (!transform_) return false;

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
            } else {
                input_stream_id_ = 0;
                output_stream_id_ = 0;
            }
        }

        // Bind a D3D11 device manager if supported by this hardware MFT.
        UINT create_flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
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

        const uint32_t fps = std::max<uint32_t>(
            1, codec_settings.maxFramerate > 0 ? codec_settings.maxFramerate : 30);
        const uint32_t start_bps = std::max<uint32_t>(
            150'000,
            (codec_settings.startBitrate > 0 ? codec_settings.startBitrate : 2'000) * 1000u);

        // Configure Output H.264 MediaType first (required by MF encoders).
        ComPtr<IMFMediaType> out_type;
        if (FAILED(::MFCreateMediaType(&out_type)) || !out_type) return false;
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out_type->SetUINT32(MF_MT_AVG_BITRATE, start_bps);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out_type->SetUINT32(MF_MT_MPEG2_PROFILE, MapH264ProfileToMf(format_));
        ::MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, codec_settings.width, codec_settings.height);
        ::MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, fps, 1);

        hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
        if (FAILED(hr)) {
            // Retry with ConstrainedBase / Base if High/Main was rejected by this driver.
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
            hr = transform_->SetOutputType(output_stream_id_, out_type.Get(), 0);
            if (FAILED(hr)) return false;
        }

        // Configure Input MediaType (prefer NV12, fallback IYUV).
        auto try_set_input = [&](const GUID& subtype) -> bool {
            ComPtr<IMFMediaType> in_type;
            if (FAILED(::MFCreateMediaType(&in_type)) || !in_type) return false;
            in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_type->SetGUID(MF_MT_SUBTYPE, subtype);
            in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            ::MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, codec_settings.width, codec_settings.height);
            ::MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, fps, 1);
            return SUCCEEDED(transform_->SetInputType(input_stream_id_, in_type.Get(), 0));
        };

        if (try_set_input(MFVideoFormat_NV12)) {
            input_is_nv12_ = true;
        } else if (try_set_input(MFVideoFormat_IYUV)) {
            input_is_nv12_ = false;
        } else {
            return false;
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
            v.ulVal = eAVEncCommonRateControlMode_CBR;
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            ::VariantClear(&v);

            ::VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = start_bps;
            (void)codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitrate, &v);
            ::VariantClear(&v);

            const int kf_interval = codec_settings.H264().keyFrameInterval > 0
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

    void ForceKeyFrameLocked() {
        if (!codec_api_) return;
        VARIANT v;
        ::VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = 1;
        (void)codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        ::VariantClear(&v);
    }

    ComPtr<IMFSample> CreateInputSampleLocked(const ::webrtc::VideoFrame& frame) {
        const size_t w = width_;
        const size_t h = height_;
        const size_t y_bytes = w * h;
        const size_t uv_bytes = (w * h) / 2;
        const size_t total_bytes = y_bytes + uv_bytes;

        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(::MFCreateMemoryBuffer(static_cast<DWORD>(total_bytes), &buffer)) || !buffer) {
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

        ComPtr<IMFSample> sample;
        if (FAILED(::MFCreateSample(&sample)) || !sample) return nullptr;
        sample->AddBuffer(buffer.Get());
        const LONGLONG dur_100ns = 10'000'000LL / static_cast<LONGLONG>(std::max<uint32_t>(1, fps_));
        sample->SetSampleTime(static_cast<LONGLONG>(frame_index_++) * dur_100ns);
        sample->SetSampleDuration(dur_100ns);
        return sample;
    }

    bool WaitForAsyncNeedInputAndDrainOutputsLocked() {
        if (!event_gen_) return false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        while (need_input_count_ == 0) {
            ComPtr<IMFMediaEvent> ev;
            HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                ::Sleep(1);
                continue;
            }
            if (FAILED(hr) || !ev) return false;
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            if (type == METransformNeedInput) {
                ++need_input_count_;
            } else if (type == METransformHaveOutput) {
                PullSingleOutputLocked();
            } else if (type == MEError) {
                return false;
            }
        }
        return true;
    }

    void DrainAsyncOutputsLocked(int /*wait_first_ms*/) {
        if (!event_gen_) return;
        for (int spin = 0; spin < 64; ++spin) {
            ComPtr<IMFMediaEvent> ev;
            const HRESULT hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE || FAILED(hr) || !ev) break;
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            if (type == METransformNeedInput) {
                ++need_input_count_;
            } else if (type == METransformHaveOutput) {
                PullSingleOutputLocked();
            }
        }
    }

    void DrainSyncOutputsLocked() {
        for (int i = 0; i < 16; ++i) {
            if (!PullSingleOutputLocked()) break;
        }
    }

    bool PullSingleOutputLocked() {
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
            const DWORD alloc_sz = std::max<DWORD>(stream_info.cbSize, 256 * 1024);
            if (FAILED(::MFCreateMemoryBuffer(alloc_sz, &mem)) || !mem) return false;
            local_sample->AddBuffer(mem.Get());
            out_buf.pSample = local_sample.Get();
        }

        DWORD status = 0;
        HRESULT hr = transform_->ProcessOutput(0, 1, &out_buf, &status);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> new_out;
            if (SUCCEEDED(transform_->GetOutputAvailableType(output_stream_id_, 0, &new_out)) && new_out) {
                (void)transform_->SetOutputType(output_stream_id_, new_out.Get(), 0);
            }
            if (out_buf.pEvents) out_buf.pEvents->Release();
            if (mft_allocates && out_buf.pSample) out_buf.pSample->Release();
            return PullSingleOutputLocked();
        }
        if (out_buf.pEvents) out_buf.pEvents->Release();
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
        bool is_idr = (clean_point != 0);
        const auto nalus = ::webrtc::H264::FindNaluIndices(
            std::span<const uint8_t>(data, static_cast<size_t>(cur_len)));
        for (const auto& nalu : nalus) {
            if (nalu.payload_start_offset < cur_len &&
                ::webrtc::H264::ParseNaluType(data[nalu.payload_start_offset]) == ::webrtc::H264::kIdr) {
                is_idr = true;
                break;
            }
        }

        ::webrtc::EncodedImage encoded;
        encoded.SetEncodedData(::webrtc::EncodedImageBuffer::Create(data, static_cast<size_t>(cur_len)));
        contiguous->Unlock();

        PendingFrameMeta meta;
        if (!pending_frames_.empty()) {
            meta = pending_frames_.front();
            pending_frames_.pop_front();
        }
        encoded.SetRtpTimestamp(meta.rtp_timestamp);
        encoded.capture_time_ms_ = meta.capture_time_ms;
        encoded.ntp_time_ms_ = meta.ntp_time_ms;
        encoded._encodedWidth = meta.width > 0 ? meta.width : width_;
        encoded._encodedHeight = meta.height > 0 ? meta.height : height_;
        encoded.rotation_ = meta.rotation;
        encoded.set_frame_type(is_idr ? ::webrtc::VideoFrameType::kVideoFrameKey
                                      : ::webrtc::VideoFrameType::kVideoFrameDelta);

        ::webrtc::CodecSpecificInfo info;
        info.codecType = ::webrtc::kVideoCodecH264;
        info.codecSpecific.H264.packetization_mode = ::webrtc::H264PacketizationMode::NonInterleaved;
        info.codecSpecific.H264.temporal_idx = ::webrtc::kNoTemporalIdx;
        info.codecSpecific.H264.idr_frame = is_idr;
        info.codecSpecific.H264.base_layer_sync = false;

        (void)callback_->OnEncodedImage(encoded, &info);
    }

    ::webrtc::SdpVideoFormat format_;
    std::string adapter_name_;
    std::mutex mutex_;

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
    uint64_t frame_index_{0};
    std::deque<PendingFrameMeta> pending_frames_;

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<ICodecAPI> codec_api_;
    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
};

class WinHardwareVideoEncoderFactory final : public ::webrtc::VideoEncoderFactory {
public:
    WinHardwareVideoEncoderFactory(
        std::unique_ptr<::webrtc::VideoEncoderFactory> builtin,
        bool prefer_hw_codecs)
        : builtin_(std::move(builtin)),
          prefer_hw_codecs_(prefer_hw_codecs),
          hw_h264_name_(prefer_hw_codecs ? ProbeFirstHardwareH264Name() : std::string{}) {}

    std::vector<::webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        auto formats = builtin_->GetSupportedFormats();
        if (prefer_hw_codecs_ && !hw_h264_name_.empty()) {
            // Ensure H.264 High profile is advertised if OpenH264 didn't emit High.
            const bool has_h264 = std::any_of(formats.begin(), formats.end(), [](const auto& f) {
                return absl::EqualsIgnoreCase(f.name, "H264");
            });
            if (!has_h264) {
                formats.insert(formats.begin(), ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42e01f"}}));
            }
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
        if (prefer_hw_codecs_ && !hw_h264_name_.empty() && absl::EqualsIgnoreCase(format.name, "H264")) {
            return {.is_supported = true, .is_power_efficient = true};
        }
        return builtin_->QueryCodecSupport(format, std::move(scalability_mode), resolution);
    }

    std::unique_ptr<::webrtc::VideoEncoder> Create(
        const ::webrtc::Environment& env,
        const ::webrtc::SdpVideoFormat& format) override {
        if (prefer_hw_codecs_ && !hw_h264_name_.empty() && absl::EqualsIgnoreCase(format.name, "H264")) {
            auto hw = std::make_unique<WinMfH264VideoEncoder>(format);
            auto sw = builtin_->Create(env, format);
            if (!sw) {
                sw = builtin_->Create(env, ::webrtc::SdpVideoFormat(
                    "H264", {{"level-asymmetry-allowed", "1"}, {"packetization-mode", "1"}, {"profile-level-id", "42e01f"}}));
            }
            if (sw) {
                return ::webrtc::CreateVideoEncoderSoftwareFallbackWrapper(
                    env, std::move(sw), std::move(hw), /*prefer_temporal_support=*/false);
            }
            return hw;
        }
        return builtin_->Create(env, format);
    }

    std::unique_ptr<EncoderSelectorInterface> GetEncoderSelector() const override {
        return builtin_->GetEncoderSelector();
    }

private:
    std::unique_ptr<::webrtc::VideoEncoderFactory> builtin_;
    bool prefer_hw_codecs_{true};
    std::string hw_h264_name_;
};

}  // namespace

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateWinVideoEncoderFactory(
    bool prefer_hw_codecs) {
    return std::make_unique<WinHardwareVideoEncoderFactory>(
        ::webrtc::CreateBuiltinVideoEncoderFactory(), prefer_hw_codecs);
}

std::unique_ptr<::webrtc::VideoDecoderFactory> CreateWinVideoDecoderFactory() {
    return ::webrtc::CreateBuiltinVideoDecoderFactory();
}

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
