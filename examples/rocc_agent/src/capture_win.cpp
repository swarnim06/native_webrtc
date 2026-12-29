#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include "capture_source.h"
#include "dxgi_dirty_rects.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace webrtc_demo {
namespace {

int64_t NowSteadyMicros() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return us > 0 ? us : 1;
}

template <typename T>
void SafeRelease(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void CopyPlaneRows(const uint8_t* src,
                   int src_stride,
                   uint8_t* dst,
                   int dst_stride,
                   int row_bytes,
                   int rows) {
    const int abs_stride = std::abs(src_stride);
    const uint8_t* row_ptr = (src_stride < 0)
        ? (src + static_cast<size_t>(abs_stride) * static_cast<size_t>(rows - 1))
        : src;
    const int step = (src_stride < 0) ? -abs_stride : abs_stride;
    for (int r = 0; r < rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * static_cast<size_t>(dst_stride),
                    row_ptr + static_cast<ptrdiff_t>(r) * static_cast<ptrdiff_t>(step),
                    static_cast<size_t>(row_bytes));
    }
}

struct CursorConstantBuffer {
    int32_t origin_x{0};
    int32_t origin_y{0};
    int32_t mode{0}; // 0=COLOR, 1=MONOCHROME, 2=MASKED_COLOR
    int32_t pad{0};
};

// Lightweight GPU cursor compositor that reads the clean persistent desktop SRV
// and writes the composited cursor directly into a ring slot RTV without ever
// mutating persistent_bgra or performing a desktop CPU readback.
class DxgiCursorCompositor {
public:
    DxgiCursorCompositor() = default;
    ~DxgiCursorCompositor() { Release(); }

    DxgiCursorCompositor(const DxgiCursorCompositor&) = delete;
    DxgiCursorCompositor& operator=(const DxgiCursorCompositor&) = delete;

    bool Init(ID3D11Device* device) {
        if (ready_) return true;
        if (init_failed_ || !device) return false;

        using D3DCompileFn = HRESULT(WINAPI*)(
            LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
            LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

        if (!compiler_dll_) {
            compiler_dll_ = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        auto compile_fn = compiler_dll_
            ? reinterpret_cast<D3DCompileFn>(GetProcAddress(compiler_dll_, "D3DCompile"))
            : nullptr;
        if (!compile_fn) {
            std::cerr << "[Capture] d3dcompiler_47.dll unavailable; GPU cursor compositing disabled."
                      << std::endl;
            init_failed_ = true;
            return false;
        }

        static constexpr char kVsSrc[] =
            "float4 main(uint vid : SV_VertexID) : SV_Position {\n"
            "    float2 uv = float2((vid & 1) ? 1.0 : 0.0, (vid & 2) ? 1.0 : 0.0);\n"
            "    return float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
            "}\n";

        static constexpr char kPsSrc[] =
            "cbuffer CursorParams : register(b0) {\n"
            "    int2 cursor_origin;\n"
            "    int cursor_mode;\n"
            "    int pad;\n"
            "};\n"
            "Texture2D<float4> baseTex : register(t0);\n"
            "Texture2D<float4> curTex  : register(t1);\n"
            "float4 main(float4 pos : SV_Position) : SV_Target {\n"
            "    int2 desk_px = int2(pos.xy);\n"
            "    int2 cur_px = desk_px - cursor_origin;\n"
            "    float4 base = baseTex.Load(int3(desk_px, 0));\n"
            "    float4 cur = curTex.Load(int3(cur_px, 0));\n"
            "    if (cursor_mode == 0) {\n"
            "        float3 rgb = cur.rgb * cur.a + base.rgb * (1.0 - cur.a);\n"
            "        return float4(rgb, 1.0);\n"
            "    } else if (cursor_mode == 1) {\n"
            "        float3 rgb = abs(base.rgb * cur.a - cur.r);\n"
            "        return float4(rgb, 1.0);\n"
            "    } else {\n"
            "        if (cur.a > 0.5) {\n"
            "            uint3 b = uint3(saturate(base.rgb) * 255.0 + 0.5);\n"
            "            uint3 c = uint3(saturate(cur.rgb) * 255.0 + 0.5);\n"
            "            return float4(float3(b ^ c) / 255.0, 1.0);\n"
            "        }\n"
            "        return float4(cur.rgb, 1.0);\n"
            "    }\n"
            "}\n";

        ID3DBlob* vs_blob = nullptr;
        ID3DBlob* ps_blob = nullptr;
        ID3DBlob* err_blob = nullptr;
        HRESULT hr = compile_fn(
            kVsSrc, sizeof(kVsSrc) - 1, "cursor_vs", nullptr, nullptr,
            "main", "vs_4_0", 0, 0, &vs_blob, &err_blob);
        SafeRelease(err_blob);
        if (SUCCEEDED(hr) && vs_blob) {
            hr = device->CreateVertexShader(
                vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs_);
        }
        SafeRelease(vs_blob);
        if (FAILED(hr) || !vs_) {
            init_failed_ = true;
            return false;
        }

        hr = compile_fn(
            kPsSrc, sizeof(kPsSrc) - 1, "cursor_ps", nullptr, nullptr,
            "main", "ps_4_0", 0, 0, &ps_blob, &err_blob);
        SafeRelease(err_blob);
        if (SUCCEEDED(hr) && ps_blob) {
            hr = device->CreatePixelShader(
                ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps_);
        }
        SafeRelease(ps_blob);
        if (FAILED(hr) || !ps_) {
            Release();
            init_failed_ = true;
            return false;
        }

        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth = sizeof(CursorConstantBuffer);
        cb_desc.Usage = D3D11_USAGE_DEFAULT;
        cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = device->CreateBuffer(&cb_desc, nullptr, &cb_);
        if (FAILED(hr) || !cb_) {
            Release();
            init_failed_ = true;
            return false;
        }

        ready_ = true;
        return true;
    }

    bool Ready() const { return ready_; }
    bool HasShape() const { return cursor_srv_ != nullptr && shape_w_ > 0 && shape_h_ > 0; }
    int32_t ShapeWidth() const { return shape_w_; }
    int32_t ShapeHeight() const { return shape_h_; }

    bool UpdateShape(ID3D11Device* device,
                     ID3D11DeviceContext* ctx,
                     const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info,
                     const std::vector<uint8_t>& raw) {
        if (!ready_ || !device || !ctx || info.Width == 0 || info.Height == 0) return false;

        int32_t mode = 0;
        int32_t w = static_cast<int32_t>(info.Width);
        int32_t h = static_cast<int32_t>(info.Height);
        if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
            mode = 1;
            h = static_cast<int32_t>(info.Height / 2);
            if (h <= 0 || info.Pitch < (static_cast<UINT>(w) + 7u) / 8u) return false;
            const size_t required = static_cast<size_t>(info.Pitch) * static_cast<size_t>(h) * 2u;
            if (raw.size() < required) return false;
            staging_bgra_.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
            for (int32_t y = 0; y < h; ++y) {
                const uint8_t* and_row = raw.data() + static_cast<size_t>(y) * info.Pitch;
                const uint8_t* xor_row = raw.data() + static_cast<size_t>(y + h) * info.Pitch;
                uint8_t* dst_row = staging_bgra_.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
                for (int32_t x = 0; x < w; ++x) {
                    const uint8_t mask = static_cast<uint8_t>(0x80u >> (x & 7));
                    const bool and_bit = (and_row[x >> 3] & mask) != 0;
                    const bool xor_bit = (xor_row[x >> 3] & mask) != 0;
                    const uint8_t xval = xor_bit ? 0xFF : 0x00;
                    const uint8_t aval = and_bit ? 0xFF : 0x00;
                    dst_row[x * 4 + 0] = xval;
                    dst_row[x * 4 + 1] = xval;
                    dst_row[x * 4 + 2] = xval;
                    dst_row[x * 4 + 3] = aval;
                }
            }
        } else if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ||
                   info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
            mode = (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) ? 0 : 2;
            const size_t row_bytes = static_cast<size_t>(w) * 4u;
            const size_t required = static_cast<size_t>(info.Pitch) * static_cast<size_t>(h);
            if (info.Pitch < row_bytes || raw.size() < required) return false;
            staging_bgra_.resize(row_bytes * static_cast<size_t>(h));
            for (int32_t y = 0; y < h; ++y) {
                std::memcpy(staging_bgra_.data() + static_cast<size_t>(y) * row_bytes,
                            raw.data() + static_cast<size_t>(y) * info.Pitch,
                            row_bytes);
            }
        } else {
            return false;
        }

        if (!cursor_tex_ || shape_w_ != w || shape_h_ != h) {
            SafeRelease(cursor_srv_);
            SafeRelease(cursor_tex_);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &cursor_tex_)) || !cursor_tex_) {
                SafeRelease(cursor_tex_);
                shape_w_ = shape_h_ = 0;
                return false;
            }
            if (FAILED(device->CreateShaderResourceView(cursor_tex_, nullptr, &cursor_srv_)) || !cursor_srv_) {
                SafeRelease(cursor_srv_);
                SafeRelease(cursor_tex_);
                shape_w_ = shape_h_ = 0;
                return false;
            }
        }

        ctx->UpdateSubresource(cursor_tex_, 0, nullptr, staging_bgra_.data(),
                               static_cast<UINT>(w * 4), 0);
        shape_w_ = w;
        shape_h_ = h;
        cursor_mode_ = mode;
        return true;
    }

    void Draw(ID3D11DeviceContext* ctx,
              ID3D11RenderTargetView* target_rtv,
              ID3D11ShaderResourceView* base_srv,
              int32_t origin_x,
              int32_t origin_y,
              const RectI& clamped_rect) {
        if (!ready_ || !HasShape() || !ctx || !target_rtv || !base_srv || clamped_rect.IsEmpty()) {
            return;
        }

        CursorConstantBuffer cb{};
        cb.origin_x = origin_x;
        cb.origin_y = origin_y;
        cb.mode = cursor_mode_;
        ctx->UpdateSubresource(cb_, 0, nullptr, &cb, 0, 0);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = static_cast<FLOAT>(clamped_rect.left);
        vp.TopLeftY = static_cast<FLOAT>(clamped_rect.top);
        vp.Width = static_cast<FLOAT>(clamped_rect.Width());
        vp.Height = static_cast<FLOAT>(clamped_rect.Height());
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        ID3D11ShaderResourceView* srvs[2] = {base_srv, cursor_srv_};
        ID3D11Buffer* null_vb = nullptr;
        UINT zero = 0;
        ctx->OMSetRenderTargets(1, &target_rtv, nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetVertexBuffers(0, 1, &null_vb, &zero, &zero);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(vs_, nullptr, 0);
        ctx->PSSetShader(ps_, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &cb_);
        ctx->PSSetShaderResources(0, 2, srvs);
        ctx->Draw(4, 0);

        // Unbind immediately so persistent_bgra has no dangling SRV hazard on next copy.
        ID3D11ShaderResourceView* null_srvs[2] = {nullptr, nullptr};
        ID3D11RenderTargetView* null_rtv = nullptr;
        ctx->PSSetShaderResources(0, 2, null_srvs);
        ctx->OMSetRenderTargets(1, &null_rtv, nullptr);
    }

    void Release() {
        SafeRelease(cursor_srv_);
        SafeRelease(cursor_tex_);
        SafeRelease(cb_);
        SafeRelease(ps_);
        SafeRelease(vs_);
        if (compiler_dll_) {
            FreeLibrary(compiler_dll_);
            compiler_dll_ = nullptr;
        }
        ready_ = false;
        shape_w_ = 0;
        shape_h_ = 0;
    }

private:
    HMODULE compiler_dll_{nullptr};
    ID3D11VertexShader* vs_{nullptr};
    ID3D11PixelShader* ps_{nullptr};
    ID3D11Buffer* cb_{nullptr};
    ID3D11Texture2D* cursor_tex_{nullptr};
    ID3D11ShaderResourceView* cursor_srv_{nullptr};
    std::vector<uint8_t> staging_bgra_;
    int32_t shape_w_{0};
    int32_t shape_h_{0};
    int32_t cursor_mode_{0};
    bool ready_{false};
    bool init_failed_{false};
};

} // namespace

struct WinCameraCaptureBackend::Impl {
    size_t device_index{0};
    std::mutex sink_mutex;
    ICaptureFrameSink* sink{nullptr};
    std::atomic<bool> running{false};
    std::thread worker;
    int width{1280};
    int height{720};
    int fps{30};
    int stride{0};
    bool is_nv12{false};
    rocc::webrtc::VideoFrame scratch_frame;
};

WinCameraCaptureBackend::WinCameraCaptureBackend(size_t device_index)
    : impl_(std::make_unique<Impl>()) {
    impl_->device_index = device_index;
}

WinCameraCaptureBackend::~WinCameraCaptureBackend() {
    Stop();
}

bool WinCameraCaptureBackend::Start(int width, int height, int fps, ICaptureFrameSink* sink) {
    Stop();
    if (!sink || width <= 0 || height <= 0) return false;

    {
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = sink;
    }
    impl_->fps = fps;
    impl_->running = true;

    std::promise<bool> started_promise;
    std::future<bool> started_future = started_promise.get_future();

    impl_->worker = std::thread([this, width, height, promise = std::move(started_promise)]() mutable {
        HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_init = (hr_com == S_OK || hr_com == S_FALSE);
        if (FAILED(MFStartup(MF_VERSION))) {
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        IMFAttributes* attrs = nullptr;
        IMFActivate** devices = nullptr;
        UINT32 count = 0;

        HRESULT hr = MFCreateAttributes(&attrs, 1);
        if (SUCCEEDED(hr) && attrs) {
            hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        }
        if (SUCCEEDED(hr)) {
            hr = MFEnumDeviceSources(attrs, &devices, &count);
        }
        SafeRelease(attrs);

        if (FAILED(hr) || count == 0) {
            std::cerr << "[Capture] No Windows MediaFoundation camera devices found." << std::endl;
            if (devices) CoTaskMemFree(devices);
            MFShutdown();
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        size_t idx = impl_->device_index;
        if (idx >= count) idx = 0;

        IMFMediaSource* source = nullptr;
        hr = devices[idx]->ActivateObject(IID_PPV_ARGS(&source));
        for (UINT32 i = 0; i < count; ++i) SafeRelease(devices[i]);
        CoTaskMemFree(devices);
        if (FAILED(hr) || !source) {
            MFShutdown();
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        IMFAttributes* reader_attrs = nullptr;
        MFCreateAttributes(&reader_attrs, 1);
        if (reader_attrs) {
            reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        }
        IMFSourceReader* reader = nullptr;
        hr = MFCreateSourceReaderFromMediaSource(source, reader_attrs, &reader);
        SafeRelease(reader_attrs);
        SafeRelease(source);
        if (FAILED(hr) || !reader) {
            MFShutdown();
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        auto try_set_subtype = [&](const GUID& subtype) -> bool {
            IMFMediaType* type = nullptr;
            if (FAILED(MFCreateMediaType(&type)) || !type) return false;
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            type->SetGUID(MF_MT_SUBTYPE, subtype);
            MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
            const HRESULT set_hr = reader->SetCurrentMediaType(
                MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type);
            SafeRelease(type);
            return SUCCEEDED(set_hr);
        };

        bool use_nv12 = false;
        if (try_set_subtype(MFVideoFormat_NV12)) {
            use_nv12 = true;
        } else if (!try_set_subtype(MFVideoFormat_RGB32)) {
            SafeRelease(reader);
            MFShutdown();
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        IMFMediaType* cur_type = nullptr;
        UINT32 actual_w = static_cast<UINT32>(width);
        UINT32 actual_h = static_cast<UINT32>(height);
        INT32 default_stride = use_nv12 ? static_cast<INT32>(width) : static_cast<INT32>(width * 4);
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur_type)) && cur_type) {
            MFGetAttributeSize(cur_type, MF_MT_FRAME_SIZE, &actual_w, &actual_h);
            UINT32 raw_stride = 0;
            if (SUCCEEDED(cur_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
                default_stride = static_cast<INT32>(raw_stride);
            } else {
                default_stride = use_nv12 ? static_cast<INT32>(actual_w) : static_cast<INT32>(actual_w * 4);
            }
            SafeRelease(cur_type);
        }

        if (actual_w == 0 || actual_h == 0) {
            SafeRelease(reader);
            MFShutdown();
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        impl_->width = static_cast<int>(actual_w);
        impl_->height = static_cast<int>(actual_h);
        impl_->stride = static_cast<int>(default_stride);
        impl_->is_nv12 = use_nv12;

        std::cout << "[Capture] Started Windows MediaFoundation camera [" << idx << "] ("
                  << impl_->width << "x" << impl_->height
                  << (impl_->is_nv12 ? " NV12" : " BGRA") << ")" << std::endl;
        promise.set_value(true);

        while (impl_->running.load(std::memory_order_acquire)) {
            DWORD stream_idx = 0;
            DWORD flags = 0;
            LONGLONG ts = 0;
            IMFSample* sample = nullptr;
            HRESULT read_hr = reader->ReadSample(
                MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream_idx, &flags, &ts, &sample);
            if (FAILED(read_hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                SafeRelease(sample);
                break;
            }
            if (sample) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* data = nullptr;
                    DWORD max_len = 0;
                    DWORD cur_len = 0;
                    if (SUCCEEDED(buf->Lock(&data, &max_len, &cur_len)) && data) {
                        const int w = impl_->width;
                        const int h = impl_->height;
                        const int src_stride = impl_->stride;
                        const int abs_stride = std::abs(src_stride);
                        const int64_t ts_us = NowSteadyMicros();
                        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
                        if (impl_->sink && impl_->running.load(std::memory_order_relaxed)) {
                            if (impl_->is_nv12) {
                                const int uv_h = (h + 1) / 2;
                                const int uv_row_bytes = ((w + 1) / 2) * 2;
                                const size_t expected = static_cast<size_t>(abs_stride) *
                                                        static_cast<size_t>(h + uv_h);
                                if (abs_stride >= w && cur_len >= expected) {
                                    impl_->scratch_frame.PrepareNV12(w, h, ts_us);
                                    CopyPlaneRows(data, src_stride,
                                                  impl_->scratch_frame.MutablePlaneY(),
                                                  impl_->scratch_frame.stride_y,
                                                  w, h);
                                    CopyPlaneRows(data + static_cast<size_t>(abs_stride) * static_cast<size_t>(h),
                                                  src_stride,
                                                  impl_->scratch_frame.MutablePlaneU(),
                                                  impl_->scratch_frame.stride_u,
                                                  uv_row_bytes, uv_h);
                                    impl_->sink->OnCapturedFrame(impl_->scratch_frame);
                                }
                            } else {
                                const int row_bytes = w * 4;
                                const size_t expected = static_cast<size_t>(abs_stride) * static_cast<size_t>(h);
                                if (abs_stride >= row_bytes && cur_len >= expected) {
                                    impl_->scratch_frame.PreparePacked(
                                        rocc::webrtc::PixelFormat::BGRA, w, h, ts_us);
                                    CopyPlaneRows(data, src_stride,
                                                  impl_->scratch_frame.MutablePlaneY(),
                                                  impl_->scratch_frame.stride_y,
                                                  row_bytes, h);
                                    impl_->sink->OnCapturedFrame(impl_->scratch_frame);
                                }
                            }
                        }
                        buf->Unlock();
                    }
                    SafeRelease(buf);
                }
                SafeRelease(sample);
            }
        }

        SafeRelease(reader);
        MFShutdown();
        if (com_init) CoUninitialize();
    });

    const bool ok = started_future.get();
    if (!ok) {
        if (impl_->worker.joinable()) {
            impl_->worker.join();
        }
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = nullptr;
    }
    return ok;
}

void WinCameraCaptureBackend::Stop() {
    impl_->running.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = nullptr;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

// -----------------------------------------------------------------------------
// WinScreenCaptureBackend (DXGI Desktop Duplication)
// -----------------------------------------------------------------------------

struct WinScreenCaptureBackend::Impl {
    size_t display_index{0};
    std::mutex sink_mutex;
    ICaptureFrameSink* sink{nullptr};
    std::atomic<bool> running{false};
    std::thread worker;
    int fps{30};
    rocc::webrtc::VideoFrame scratch_frame;
};

WinScreenCaptureBackend::WinScreenCaptureBackend(size_t display_index)
    : impl_(std::make_unique<Impl>()) {
    impl_->display_index = display_index;
}

WinScreenCaptureBackend::~WinScreenCaptureBackend() {
    Stop();
}

bool WinScreenCaptureBackend::Start(int /*width*/, int /*height*/, int fps, ICaptureFrameSink* sink) {
    Stop();
    if (!sink) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = sink;
    }
    impl_->fps = std::max(1, fps);
    impl_->running = true;

    std::promise<bool> started_promise;
    std::future<bool> started_future = started_promise.get_future();

    impl_->worker = std::thread([this, promise = std::move(started_promise)]() mutable {
        HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_init = (hr_com == S_OK || hr_com == S_FALSE);

        // Enumerate all DXGI adapters and outputs so displays attached to a secondary
        // adapter (e.g. hybrid Intel iGPU + discrete GPU) can be captured cleanly without
        // silently falling back to output 0.
        IDXGIFactory1* dxgi_factory = nullptr;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&dxgi_factory));
        IDXGIAdapter1* selected_adapter = nullptr;
        IDXGIOutput* dxgi_output = nullptr;
        IDXGIOutput1* dxgi_output1 = nullptr;
        DXGI_ADAPTER_DESC1 adapter_desc{};
        DXGI_OUTPUT_DESC output_desc{};
        if (SUCCEEDED(hr) && dxgi_factory) {
            size_t global_idx = 0;
            for (UINT ai = 0;; ++ai) {
                IDXGIAdapter1* adapter = nullptr;
                if (dxgi_factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) {
                    SafeRelease(adapter);
                    break;
                }
                for (UINT oi = 0;; ++oi) {
                    IDXGIOutput* out = nullptr;
                    if (adapter->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND || !out) {
                        SafeRelease(out);
                        break;
                    }
                    if (global_idx == impl_->display_index) {
                        selected_adapter = adapter;
                        adapter->AddRef();
                        dxgi_output = out;
                        dxgi_output->AddRef();
                        (void)selected_adapter->GetDesc1(&adapter_desc);
                        (void)dxgi_output->GetDesc(&output_desc);
                    }
                    SafeRelease(out);
                    ++global_idx;
                    if (dxgi_output) break;
                }
                SafeRelease(adapter);
                if (dxgi_output) break;
            }
        }
        SafeRelease(dxgi_factory);

        if (!selected_adapter || !dxgi_output) {
            std::cerr << "[Capture] DXGI display index " << impl_->display_index
                      << " not found across available adapters." << std::endl;
            SafeRelease(dxgi_output);
            SafeRelease(selected_adapter);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        ID3D11Device* d3d_device = nullptr;
        ID3D11DeviceContext* d3d_ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        UINT create_flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            selected_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, create_flags, nullptr, 0,
            D3D11_SDK_VERSION, &d3d_device, &fl, &d3d_ctx);
        if (FAILED(hr) || !d3d_device || !d3d_ctx) {
            std::cerr << "[Capture] D3D11CreateDevice with VIDEO_SUPPORT failed (hr=0x"
                      << std::hex << hr << std::dec
                      << "); retrying with BGRA_SUPPORT only." << std::endl;
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            hr = D3D11CreateDevice(
                selected_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, create_flags, nullptr, 0,
                D3D11_SDK_VERSION, &d3d_device, &fl, &d3d_ctx);
        }
        if (SUCCEEDED(hr) && dxgi_output) {
            hr = dxgi_output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&dxgi_output1));
        }

        IDXGIOutputDuplication* dup = nullptr;
        if (SUCCEEDED(hr) && d3d_device && dxgi_output1) {
            hr = dxgi_output1->DuplicateOutput(d3d_device, &dup);
        }

        SafeRelease(dxgi_output);
        SafeRelease(selected_adapter);

        if (FAILED(hr) || !dup || !d3d_device || !d3d_ctx || !dxgi_output1) {
            std::cerr << "[Capture] DXGI DuplicateOutput failed (hr=0x"
                      << std::hex << hr << std::dec << ")." << std::endl;
            SafeRelease(dup);
            SafeRelease(dxgi_output1);
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        struct CaptureRingSlot {
            ID3D11Texture2D* tex{nullptr};
            IDXGIKeyedMutex* keyed_mutex{nullptr};
            ID3D11RenderTargetView* rtv{nullptr};
            bool in_flight{false};
            // Capture-thread-only tracking of deltas pending for this slot + previous cursor bounds.
            DirtyRectAccumulator dirty{};
            RectI last_cursor_rect{};
        };

        struct CaptureRingState {
            std::mutex mutex;
            std::vector<CaptureRingSlot> slots;
            bool uses_keyed_mutex{false};
            bool supports_rtv{false};

            void Clear() {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& s : slots) {
                    SafeRelease(s.rtv);
                    SafeRelease(s.keyed_mutex);
                    SafeRelease(s.tex);
                }
                slots.clear();
                uses_keyed_mutex = false;
                supports_rtv = false;
            }

            ~CaptureRingState() { Clear(); }
        };

        struct SlotCookie {
            std::shared_ptr<CaptureRingState> state;
            size_t index{0};
        };

        auto release_ring_slot = [](void* /*handle*/, void* ctx) {
            std::unique_ptr<SlotCookie> cookie(static_cast<SlotCookie*>(ctx));
            if (!cookie || !cookie->state) return;
            std::lock_guard<std::mutex> lock(cookie->state->mutex);
            if (cookie->index < cookie->state->slots.size()) {
                auto& s = cookie->state->slots[cookie->index];
                if (s.keyed_mutex) {
                    // If downstream dropped the frame before acquiring key 1, reset it to 0
                    // non-blockingly so the slot does not stay stuck.
                    if (s.keyed_mutex->AcquireSync(1, 0) == S_OK) {
                        (void)s.keyed_mutex->ReleaseSync(0);
                    }
                }
                s.in_flight = false;
            }
        };

        const char* cpu_cap_env = std::getenv("ROCC_WIN_CPU_CAPTURE");
        const bool force_cpu_capture = (cpu_cap_env && std::strcmp(cpu_cap_env, "1") == 0);
        const char* disable_dirty_env = std::getenv("ROCC_WIN_DISABLE_DIRTY_RECTS");
        const bool enable_dirty_rects =
            !force_cpu_capture && !(disable_dirty_env && std::strcmp(disable_dirty_env, "1") == 0);

        int cap_w = 0;
        int cap_h = 0;
        bool non_identity_rotation = false;
        std::shared_ptr<CaptureRingState> ring_state = std::make_shared<CaptureRingState>();
        ID3D11Texture2D* persistent_bgra = nullptr;
        ID3D11ShaderResourceView* persistent_srv = nullptr;
        ID3D11Texture2D* move_scratch = nullptr;
        ID3D11Texture2D* staging = nullptr;
        DxgiCursorCompositor cursor_compositor;
        constexpr size_t kGpuRingSize = 4;

        auto ensure_move_scratch = [&]() -> bool {
            if (move_scratch) return true;
            if (cap_w <= 0 || cap_h <= 0) return false;
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = static_cast<UINT>(cap_w);
            sd.Height = static_cast<UINT>(cap_h);
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_DEFAULT;
            sd.BindFlags = 0;
            sd.MiscFlags = 0;
            if (FAILED(d3d_device->CreateTexture2D(&sd, nullptr, &move_scratch)) || !move_scratch) {
                SafeRelease(move_scratch);
                return false;
            }
            return true;
        };

        auto rebuild_surfaces = [&](int w, int h) -> bool {
            // Retire any previous ring cleanly so in-flight SlotCookies release their own
            // shared_ptr<CaptureRingState> safely without touching the new ring.
            ring_state = std::make_shared<CaptureRingState>();
            SafeRelease(persistent_srv);
            SafeRelease(persistent_bgra);
            SafeRelease(move_scratch);
            SafeRelease(staging);
            if (w <= 0 || h <= 0) return false;
            cap_w = w;
            cap_h = h;

            if (!force_cpu_capture) {
                auto try_alloc_ring = [&](UINT misc_flags, bool want_km, UINT bind_flags) -> bool {
                    const bool want_rtv = (bind_flags & D3D11_BIND_RENDER_TARGET) != 0;
                    D3D11_TEXTURE2D_DESC gpu_desc{};
                    gpu_desc.Width = static_cast<UINT>(cap_w);
                    gpu_desc.Height = static_cast<UINT>(cap_h);
                    gpu_desc.MipLevels = 1;
                    gpu_desc.ArraySize = 1;
                    gpu_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    gpu_desc.SampleDesc.Count = 1;
                    gpu_desc.Usage = D3D11_USAGE_DEFAULT;
                    gpu_desc.BindFlags = bind_flags;
                    gpu_desc.MiscFlags = misc_flags;
                    std::lock_guard<std::mutex> lock(ring_state->mutex);
                    ring_state->slots.clear();
                    ring_state->slots.resize(kGpuRingSize);
                    size_t created = 0;
                    for (size_t i = 0; i < kGpuRingSize; ++i) {
                        ID3D11Texture2D* gtex = nullptr;
                        if (FAILED(d3d_device->CreateTexture2D(&gpu_desc, nullptr, &gtex)) || !gtex) {
                            break;
                        }
                        IDXGIKeyedMutex* km = nullptr;
                        if (want_km) {
                            if (FAILED(gtex->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                                            reinterpret_cast<void**>(&km))) ||
                                !km) {
                                SafeRelease(gtex);
                                break;
                            }
                        }
                        ID3D11RenderTargetView* rtv = nullptr;
                        if (want_rtv) {
                            if (FAILED(d3d_device->CreateRenderTargetView(gtex, nullptr, &rtv)) || !rtv) {
                                SafeRelease(rtv);
                                SafeRelease(km);
                                SafeRelease(gtex);
                                break;
                            }
                        }
                        ring_state->slots[created].tex = gtex;
                        ring_state->slots[created].keyed_mutex = km;
                        ring_state->slots[created].rtv = rtv;
                        ring_state->slots[created].in_flight = false;
                        ring_state->slots[created].dirty.MarkFull();
                        ring_state->slots[created].last_cursor_rect = {};
                        ++created;
                    }
                    if (created == 0) {
                        for (auto& s : ring_state->slots) {
                            SafeRelease(s.rtv);
                            SafeRelease(s.keyed_mutex);
                            SafeRelease(s.tex);
                        }
                        ring_state->slots.clear();
                        return false;
                    }
                    ring_state->slots.resize(created);
                    ring_state->uses_keyed_mutex = want_km;
                    ring_state->supports_rtv = want_rtv;
                    return true;
                };

                const UINT rt_srv = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                if (!try_alloc_ring(D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, true,
                                    enable_dirty_rects ? rt_srv : D3D11_BIND_SHADER_RESOURCE) &&
                    !(enable_dirty_rects &&
                      try_alloc_ring(D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, true,
                                     D3D11_BIND_SHADER_RESOURCE))) {
                    std::cerr << "[Capture] D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX unavailable; "
                                 "falling back to D3D11_RESOURCE_MISC_SHARED." << std::endl;
                    if (!try_alloc_ring(D3D11_RESOURCE_MISC_SHARED, false,
                                        enable_dirty_rects ? rt_srv : D3D11_BIND_SHADER_RESOURCE) &&
                        enable_dirty_rects) {
                        (void)try_alloc_ring(D3D11_RESOURCE_MISC_SHARED, false,
                                             D3D11_BIND_SHADER_RESOURCE);
                    }
                }

                if (enable_dirty_rects && !ring_state->slots.empty()) {
                    D3D11_TEXTURE2D_DESC pd{};
                    pd.Width = static_cast<UINT>(cap_w);
                    pd.Height = static_cast<UINT>(cap_h);
                    pd.MipLevels = 1;
                    pd.ArraySize = 1;
                    pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    pd.SampleDesc.Count = 1;
                    pd.Usage = D3D11_USAGE_DEFAULT;
                    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    pd.MiscFlags = 0;
                    if (SUCCEEDED(d3d_device->CreateTexture2D(&pd, nullptr, &persistent_bgra)) &&
                        persistent_bgra) {
                        if (FAILED(d3d_device->CreateShaderResourceView(
                                persistent_bgra, nullptr, &persistent_srv))) {
                            SafeRelease(persistent_srv);
                        }
                    } else {
                        SafeRelease(persistent_bgra);
                    }
                    if (ring_state->supports_rtv && persistent_srv) {
                        (void)cursor_compositor.Init(d3d_device);
                    }
                }
            }

            // Allocate staging only when CPU capture is explicitly forced or GPU ring failed.
            if (ring_state->slots.empty()) {
                D3D11_TEXTURE2D_DESC staging_desc{};
                staging_desc.Width = static_cast<UINT>(cap_w);
                staging_desc.Height = static_cast<UINT>(cap_h);
                staging_desc.MipLevels = 1;
                staging_desc.ArraySize = 1;
                staging_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                staging_desc.SampleDesc.Count = 1;
                staging_desc.Usage = D3D11_USAGE_STAGING;
                staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(d3d_device->CreateTexture2D(&staging_desc, nullptr, &staging)) || !staging) {
                    SafeRelease(staging);
                    return false;
                }
            }
            return true;
        };

        DXGI_OUTDUPL_DESC dup_desc{};
        dup->GetDesc(&dup_desc);
        non_identity_rotation =
            (dup_desc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
             dup_desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED);
        if (!rebuild_surfaces(static_cast<int>(dup_desc.ModeDesc.Width),
                              static_cast<int>(dup_desc.ModeDesc.Height))) {
            cursor_compositor.Release();
            ring_state.reset();
            SafeRelease(persistent_srv);
            SafeRelease(persistent_bgra);
            SafeRelease(move_scratch);
            SafeRelease(staging);
            SafeRelease(dup);
            SafeRelease(dxgi_output1);
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        const bool dirty_active = enable_dirty_rects && persistent_bgra != nullptr;
        const char* dirty_mode_str = force_cpu_capture
            ? "cpu"
            : (dirty_active ? "on" : "off");

        char adapter_utf8[256] = {0};
        (void)WideCharToMultiByte(
            CP_UTF8, 0, adapter_desc.Description, -1, adapter_utf8, sizeof(adapter_utf8), nullptr, nullptr);
        std::cout << "[Capture] Started Windows DXGI screen capture display=" << impl_->display_index
                  << " adapter=\"" << adapter_utf8 << "\" vendor=0x" << std::hex << adapter_desc.VendorId
                  << " device=0x" << adapter_desc.DeviceId
                  << " luid=" << adapter_desc.AdapterLuid.HighPart << ":" << adapter_desc.AdapterLuid.LowPart
                  << std::dec << " (" << cap_w << "x" << cap_h << "@" << impl_->fps << "fps, mode="
                  << (!ring_state->slots.empty()
                          ? (ring_state->uses_keyed_mutex ? "gpu-d3d11-keyedmutex" : "gpu-d3d11-shared")
                          : "cpu-staging")
                  << ", dirtyMode=" << dirty_mode_str
                  << ", cursorGpu=" << (cursor_compositor.Ready() && ring_state->supports_rtv ? "on" : "off")
                  << ", rotation=" << static_cast<int>(dup_desc.Rotation)
                  << ")" << std::endl;
        promise.set_value(true);

        uint64_t frames_captured = 0;
        uint64_t ring_exhausted = 0;
        uint64_t access_loss_recoveries = 0;
        uint64_t cpu_readbacks = 0;
        uint64_t cpu_readback_us_total = 0;
        uint64_t full_frame_fallbacks = 0;
        uint64_t move_rects_total = 0;
        uint64_t dirty_rects_total = 0;
        uint64_t cursor_only_frames = 0;
        double dirty_area_pct_sum = 0.0;
        uint64_t dirty_area_samples = 0;

        bool force_full_frame = true;
        bool cursor_visible = false;
        int32_t cursor_x = 0;
        int32_t cursor_y = 0;
        std::vector<uint8_t> metadata_buf;
        std::vector<uint8_t> pointer_shape_buf;
        std::vector<MoveRectI> valid_moves;
        std::vector<RectI> valid_dirties;
        std::vector<RectI> frame_rects;

        auto last_stats_log = std::chrono::steady_clock::now();
        auto last_ring_warn = std::chrono::steady_clock::now() - std::chrono::seconds(10);

        auto log_stats = [&](const char* prefix) {
            const uint64_t avg_rb_us = cpu_readbacks > 0 ? (cpu_readback_us_total / cpu_readbacks) : 0;
            const double avg_dirty_pct =
                dirty_area_samples > 0 ? (dirty_area_pct_sum / static_cast<double>(dirty_area_samples)) : 0.0;
            std::cout << prefix << " display=" << impl_->display_index
                      << " frames=" << frames_captured
                      << " ringExhausted=" << ring_exhausted
                      << " accessLossRecoveries=" << access_loss_recoveries
                      << " cpuReadbacks=" << cpu_readbacks
                      << " avgReadbackUs=" << avg_rb_us
                      << " dirtyMode=" << dirty_mode_str
                      << " dirtyAreaPct=" << std::fixed << std::setprecision(1) << avg_dirty_pct
                      << std::defaultfloat
                      << " fullFrameFallbacks=" << full_frame_fallbacks
                      << " moveRects=" << move_rects_total
                      << " dirtyRects=" << dirty_rects_total
                      << " cursorOnlyFrames=" << cursor_only_frames << std::endl;
        };

        auto mark_all_slots_full = [&]() {
            for (auto& s : ring_state->slots) {
                s.dirty.MarkFull();
            }
        };

        auto copy_rect_box = [&](ID3D11Texture2D* dst, int32_t dst_x, int32_t dst_y,
                                 ID3D11Texture2D* src, const RectI& src_rect) {
            D3D11_BOX box{};
            box.left = static_cast<UINT>(src_rect.left);
            box.top = static_cast<UINT>(src_rect.top);
            box.front = 0;
            box.right = static_cast<UINT>(src_rect.right);
            box.bottom = static_cast<UINT>(src_rect.bottom);
            box.back = 1;
            d3d_ctx->CopySubresourceRegion(
                dst, 0, static_cast<UINT>(dst_x), static_cast<UINT>(dst_y), 0, src, 0, &box);
        };

        auto recover_duplication = [&]() -> bool {
            constexpr int kBackoffsMs[] = {100, 250, 500, 1000};
            SafeRelease(dup);
            for (int attempt = 0; impl_->running.load(std::memory_order_acquire); ++attempt) {
                const int delay_ms = kBackoffsMs[(std::min)(attempt, 3)];
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
                if (!impl_->running.load(std::memory_order_acquire)) return false;
                IDXGIOutputDuplication* new_dup = nullptr;
                const HRESULT rhr = dxgi_output1->DuplicateOutput(d3d_device, &new_dup);
                if (SUCCEEDED(rhr) && new_dup) {
                    dup = new_dup;
                    DXGI_OUTDUPL_DESC nd{};
                    dup->GetDesc(&nd);
                    non_identity_rotation =
                        (nd.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
                         nd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED);
                    const int nw = static_cast<int>(nd.ModeDesc.Width);
                    const int nh = static_cast<int>(nd.ModeDesc.Height);
                    if (nw != cap_w || nh != cap_h) {
                        if (!rebuild_surfaces(nw, nh)) {
                            std::cerr << "[Capture] Failed to rebuild surfaces after mode change ("
                                      << nw << "x" << nh << ")." << std::endl;
                            return false;
                        }
                    }
                    force_full_frame = true;
                    mark_all_slots_full();
                    ++access_loss_recoveries;
                    std::cout << "[Capture] DXGI duplication recovered display=" << impl_->display_index
                              << " (" << cap_w << "x" << cap_h << ", recovery #"
                              << access_loss_recoveries << ")." << std::endl;
                    return true;
                }
                SafeRelease(new_dup);
                if (attempt == 0 || (attempt % 5) == 4) {
                    std::cerr << "[Capture] DXGI DuplicateOutput retry " << (attempt + 1)
                              << " failed (hr=0x" << std::hex << rhr << std::dec << ")." << std::endl;
                }
            }
            return false;
        };

        const auto frame_interval = std::chrono::milliseconds(1000 / impl_->fps);
        while (impl_->running.load(std::memory_order_acquire)) {
            const auto tick_start = std::chrono::steady_clock::now();
            DXGI_OUTDUPL_FRAME_INFO frame_info{};
            IDXGIResource* desktop_res = nullptr;
            hr = dup->AcquireNextFrame(100, &frame_info, &desktop_res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                continue;
            }
            if (FAILED(hr)) {
                SafeRelease(desktop_res);
                if (hr == DXGI_ERROR_ACCESS_LOST) {
                    std::cerr << "[Capture] DXGI access lost on display=" << impl_->display_index
                              << "; attempting re-duplication." << std::endl;
                    if (recover_duplication()) continue;
                } else {
                    std::cerr << "[Capture] DXGI AcquireNextFrame failed (hr=0x"
                              << std::hex << hr << std::dec << ")." << std::endl;
                }
                break;
            }

            if (desktop_res) {
                ID3D11Texture2D* tex = nullptr;
                if (SUCCEEDED(desktop_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                          reinterpret_cast<void**>(&tex))) && tex) {
                    const int64_t ts_us = NowSteadyMicros();
                    const bool has_desktop_update = (frame_info.LastPresentTime.QuadPart != 0);
                    const bool has_mouse_update = (frame_info.LastMouseUpdateTime.QuadPart != 0);

                    if (has_mouse_update) {
                        cursor_visible = (frame_info.PointerPosition.Visible != FALSE);
                        cursor_x = frame_info.PointerPosition.Position.x;
                        cursor_y = frame_info.PointerPosition.Position.y;
                        if (frame_info.PointerShapeBufferSize > 0 && cursor_compositor.Ready()) {
                            UINT req_size = frame_info.PointerShapeBufferSize;
                            if (pointer_shape_buf.size() < req_size) {
                                pointer_shape_buf.resize(req_size);
                            }
                            DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
                            HRESULT phr = dup->GetFramePointerShape(
                                static_cast<UINT>(pointer_shape_buf.size()),
                                pointer_shape_buf.data(), &req_size, &shape_info);
                            if (phr == DXGI_ERROR_MORE_DATA && req_size > 0) {
                                pointer_shape_buf.resize(req_size);
                                phr = dup->GetFramePointerShape(
                                    req_size, pointer_shape_buf.data(), &req_size, &shape_info);
                            }
                            if (SUCCEEDED(phr)) {
                                (void)cursor_compositor.UpdateShape(
                                    d3d_device, d3d_ctx, shape_info, pointer_shape_buf);
                            }
                        }
                    }

                    ICaptureFrameSink* sink_ptr = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
                        if (impl_->running.load(std::memory_order_relaxed)) {
                            sink_ptr = impl_->sink;
                        }
                    }

                    const bool use_dirty_this_frame =
                        enable_dirty_rects && persistent_bgra != nullptr && !ring_state->slots.empty();
                    const bool should_emit =
                        !use_dirty_this_frame || force_full_frame || has_desktop_update || has_mouse_update;

                    if (sink_ptr && should_emit) {
                        if (!ring_state->slots.empty()) {
                            if (use_dirty_this_frame) {
                                if (has_desktop_update || force_full_frame) {
                                    bool do_full = force_full_frame || non_identity_rotation;
                                    valid_moves.clear();
                                    valid_dirties.clear();
                                    frame_rects.clear();

                                    if (!do_full && frame_info.TotalMetadataBufferSize > 0) {
                                        if (metadata_buf.size() < frame_info.TotalMetadataBufferSize) {
                                            metadata_buf.resize(frame_info.TotalMetadataBufferSize);
                                        }
                                        UINT move_bytes = 0;
                                        HRESULT mhr = dup->GetFrameMoveRects(
                                            frame_info.TotalMetadataBufferSize,
                                            reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(metadata_buf.data()),
                                            &move_bytes);
                                        if (FAILED(mhr) || move_bytes > frame_info.TotalMetadataBufferSize) {
                                            do_full = true;
                                        } else {
                                            UINT dirty_bytes = 0;
                                            const UINT remaining = frame_info.TotalMetadataBufferSize - move_bytes;
                                            HRESULT dhr = dup->GetFrameDirtyRects(
                                                remaining,
                                                reinterpret_cast<RECT*>(metadata_buf.data() + move_bytes),
                                                &dirty_bytes);
                                            if (FAILED(dhr)) {
                                                do_full = true;
                                            } else {
                                                const size_t move_count = move_bytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
                                                const auto* moves =
                                                    reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(metadata_buf.data());
                                                for (size_t i = 0; i < move_count; ++i) {
                                                    MoveRectI raw{
                                                        moves[i].SourcePoint.x,
                                                        moves[i].SourcePoint.y,
                                                        {moves[i].DestinationRect.left,
                                                         moves[i].DestinationRect.top,
                                                         moves[i].DestinationRect.right,
                                                         moves[i].DestinationRect.bottom},
                                                    };
                                                    MoveRectI clamped{};
                                                    if (ClampMoveRect(raw, cap_w, cap_h, clamped)) {
                                                        valid_moves.push_back(clamped);
                                                        const RectI aligned_dst =
                                                            ClampAndAlignRectEven2x2(clamped.dst, cap_w, cap_h);
                                                        if (!aligned_dst.IsEmpty()) {
                                                            frame_rects.push_back(aligned_dst);
                                                        }
                                                    }
                                                }

                                                const size_t dirty_count = dirty_bytes / sizeof(RECT);
                                                const auto* dirties =
                                                    reinterpret_cast<const RECT*>(metadata_buf.data() + move_bytes);
                                                for (size_t i = 0; i < dirty_count; ++i) {
                                                    const RectI aligned = ClampAndAlignRectEven2x2(
                                                        {dirties[i].left, dirties[i].top,
                                                         dirties[i].right, dirties[i].bottom},
                                                        cap_w, cap_h);
                                                    if (!aligned.IsEmpty()) {
                                                        valid_dirties.push_back(aligned);
                                                        frame_rects.push_back(aligned);
                                                    }
                                                }
                                            }
                                        }
                                    } else if (!do_full && frame_info.TotalMetadataBufferSize == 0) {
                                        // Present reported with zero metadata: keep persistent_bgra as-is.
                                    }

                                    if (!do_full && !frame_rects.empty()) {
                                        const int64_t union_area = ComputeUnionArea(frame_rects);
                                        if (ShouldFallbackToFullFrame(union_area, cap_w, cap_h, 0.55)) {
                                            do_full = true;
                                        } else {
                                            bool move_ok = true;
                                            if (!valid_moves.empty()) {
                                                if (!ensure_move_scratch()) {
                                                    move_ok = false;
                                                } else {
                                                    // Two-pass move via scratch preserves exactness when
                                                    // multiple move rects overlap each other or themselves.
                                                    for (const auto& m : valid_moves) {
                                                        copy_rect_box(move_scratch, m.dst.left, m.dst.top,
                                                                      persistent_bgra, MoveSourceRect(m));
                                                    }
                                                    for (const auto& m : valid_moves) {
                                                        copy_rect_box(persistent_bgra, m.dst.left, m.dst.top,
                                                                      move_scratch, m.dst);
                                                    }
                                                }
                                            }
                                            if (!move_ok) {
                                                do_full = true;
                                            } else {
                                                // Apply dirty rects strictly after move rects; avoid
                                                // re-copying moved destinations from tex.
                                                for (const auto& r : valid_dirties) {
                                                    copy_rect_box(persistent_bgra, r.left, r.top, tex, r);
                                                }
                                                for (auto& s : ring_state->slots) {
                                                    s.dirty.AddRects(frame_rects, cap_w, cap_h);
                                                }
                                                dirty_area_pct_sum +=
                                                    ComputeAreaFraction(union_area, cap_w, cap_h) * 100.0;
                                                ++dirty_area_samples;
                                                move_rects_total += valid_moves.size();
                                                dirty_rects_total += valid_dirties.size();
                                            }
                                        }
                                    }

                                    if (do_full) {
                                        d3d_ctx->CopyResource(persistent_bgra, tex);
                                        mark_all_slots_full();
                                        ++full_frame_fallbacks;
                                        dirty_area_pct_sum += 100.0;
                                        ++dirty_area_samples;
                                    }
                                    force_full_frame = false;
                                } else if (has_mouse_update) {
                                    ++cursor_only_frames;
                                }
                            }

                            size_t slot_idx = ring_state->slots.size();
                            ID3D11Texture2D* slot_tex = nullptr;
                            IDXGIKeyedMutex* slot_km = nullptr;
                            ID3D11RenderTargetView* slot_rtv = nullptr;
                            {
                                std::lock_guard<std::mutex> rlock(ring_state->mutex);
                                for (size_t i = 0; i < ring_state->slots.size(); ++i) {
                                    auto& s = ring_state->slots[i];
                                    if (!s.tex || s.in_flight) {
                                        continue;
                                    }
                                    if (s.keyed_mutex && s.keyed_mutex->AcquireSync(0, 0) != S_OK) {
                                        continue;
                                    }
                                    s.in_flight = true;
                                    slot_idx = i;
                                    slot_tex = s.tex;
                                    slot_km = s.keyed_mutex;
                                    slot_rtv = s.rtv;
                                    break;
                                }
                            }
                            if (slot_tex) {
                                if (use_dirty_this_frame) {
                                    auto& slot = ring_state->slots[slot_idx];
                                    if (!slot.last_cursor_rect.IsEmpty()) {
                                        slot.dirty.AddRect(slot.last_cursor_rect, cap_w, cap_h);
                                    }
                                    if (slot.dirty.NeedsFull()) {
                                        d3d_ctx->CopyResource(slot_tex, persistent_bgra);
                                    } else {
                                        for (const auto& r : slot.dirty.Rects()) {
                                            copy_rect_box(slot_tex, r.left, r.top, persistent_bgra, r);
                                        }
                                    }
                                    slot.dirty.Clear();

                                    RectI new_cursor_rect{};
                                    if (cursor_visible && cursor_compositor.HasShape() &&
                                        slot_rtv && persistent_srv) {
                                        new_cursor_rect = ClampRect(
                                            {cursor_x, cursor_y,
                                             cursor_x + cursor_compositor.ShapeWidth(),
                                             cursor_y + cursor_compositor.ShapeHeight()},
                                            cap_w, cap_h);
                                        if (!new_cursor_rect.IsEmpty()) {
                                            cursor_compositor.Draw(
                                                d3d_ctx, slot_rtv, persistent_srv,
                                                cursor_x, cursor_y, new_cursor_rect);
                                        }
                                    }
                                    slot.last_cursor_rect = new_cursor_rect;
                                } else {
                                    d3d_ctx->CopyResource(slot_tex, tex);
                                }

                                if (slot_km) {
                                    // Hand ownership to key 1 (encoder); ReleaseSync provides cross-device
                                    // visibility without requiring an unconditional Flush().
                                    (void)slot_km->ReleaseSync(1);
                                } else {
                                    d3d_ctx->Flush();
                                }
                                auto* cookie = new SlotCookie{ring_state, slot_idx};
                                if (auto gpu_buf = rocc::webrtc::VideoFrameBuffer::WrapNativeHandle(
                                        rocc::webrtc::NativeBufferType::D3D11Texture2D,
                                        cap_w,
                                        cap_h,
                                        rocc::webrtc::PixelFormat::BGRA,
                                        slot_tex,
                                        release_ring_slot,
                                        cookie,
                                        d3d_device)) {
                                    sink_ptr->OnCapturedFrameBuffer(gpu_buf, ts_us);
                                    ++frames_captured;
                                }
                            } else {
                                // Drop instead of stalling the DXGI capture thread on a synchronous
                                // 1440p/4K CPU staging readback.
                                ++ring_exhausted;
                                const auto now = std::chrono::steady_clock::now();
                                if (now - last_ring_warn >= std::chrono::seconds(2)) {
                                    last_ring_warn = now;
                                    std::cerr << "[Capture] GPU ring exhausted on display="
                                              << impl_->display_index << "; dropped frame (total="
                                              << ring_exhausted << ")." << std::endl;
                                }
                            }
                        } else if (staging) {
                            const auto rb_t0 = std::chrono::steady_clock::now();
                            d3d_ctx->CopyResource(staging, tex);
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            if (SUCCEEDED(d3d_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                                impl_->scratch_frame.PreparePacked(
                                    rocc::webrtc::PixelFormat::BGRA, cap_w, cap_h, ts_us);
                                CopyPlaneRows(static_cast<const uint8_t*>(mapped.pData),
                                              static_cast<int>(mapped.RowPitch),
                                              impl_->scratch_frame.MutablePlaneY(),
                                              impl_->scratch_frame.stride_y,
                                              cap_w * 4,
                                              cap_h);
                                d3d_ctx->Unmap(staging, 0);
                                const auto rb_t1 = std::chrono::steady_clock::now();
                                ++cpu_readbacks;
                                cpu_readback_us_total += static_cast<uint64_t>(
                                    std::chrono::duration_cast<std::chrono::microseconds>(rb_t1 - rb_t0).count());
                                sink_ptr->OnCapturedFrame(impl_->scratch_frame);
                                ++frames_captured;
                            }
                        }
                    }
                    SafeRelease(tex);
                }
                SafeRelease(desktop_res);
            }
            (void)dup->ReleaseFrame();

            const auto now = std::chrono::steady_clock::now();
            if (now - last_stats_log >= std::chrono::seconds(5)) {
                last_stats_log = now;
                log_stats("[CaptureStats]");
            }

            const auto elapsed = std::chrono::steady_clock::now() - tick_start;
            if (elapsed < frame_interval && impl_->running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(frame_interval - elapsed);
            }
        }

        log_stats("[CaptureStats] stop");

        cursor_compositor.Release();
        ring_state.reset();
        SafeRelease(persistent_srv);
        SafeRelease(persistent_bgra);
        SafeRelease(move_scratch);
        SafeRelease(staging);
        SafeRelease(dup);
        SafeRelease(dxgi_output1);
        SafeRelease(d3d_ctx);
        SafeRelease(d3d_device);
        if (com_init) CoUninitialize();
    });

    const bool ok = started_future.get();
    if (!ok) {
        if (impl_->worker.joinable()) {
            impl_->worker.join();
        }
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = nullptr;
    }
    return ok;
}

void WinScreenCaptureBackend::Stop() {
    impl_->running.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
        impl_->sink = nullptr;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

} // namespace webrtc_demo

#endif // _WIN32
