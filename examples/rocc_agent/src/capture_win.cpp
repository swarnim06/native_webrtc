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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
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

        ID3D11Device* d3d_device = nullptr;
        ID3D11DeviceContext* d3d_ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &d3d_device, &fl, &d3d_ctx);
        if (FAILED(hr) || !d3d_device || !d3d_ctx) {
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        IDXGIDevice* dxgi_device = nullptr;
        IDXGIAdapter* dxgi_adapter = nullptr;
        IDXGIOutput* dxgi_output = nullptr;
        IDXGIOutput1* dxgi_output1 = nullptr;
        IDXGIOutputDuplication* dup = nullptr;

        hr = d3d_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_device));
        if (SUCCEEDED(hr) && dxgi_device) {
            hr = dxgi_device->GetAdapter(&dxgi_adapter);
        }
        if (SUCCEEDED(hr) && dxgi_adapter) {
            hr = dxgi_adapter->EnumOutputs(static_cast<UINT>(impl_->display_index), &dxgi_output);
            if (FAILED(hr) && impl_->display_index != 0) {
                hr = dxgi_adapter->EnumOutputs(0, &dxgi_output);
            }
        }
        if (SUCCEEDED(hr) && dxgi_output) {
            hr = dxgi_output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&dxgi_output1));
        }
        if (SUCCEEDED(hr) && dxgi_output1) {
            hr = dxgi_output1->DuplicateOutput(d3d_device, &dup);
        }

        SafeRelease(dxgi_output1);
        SafeRelease(dxgi_output);
        SafeRelease(dxgi_adapter);
        SafeRelease(dxgi_device);

        if (FAILED(hr) || !dup) {
            std::cerr << "[Capture] DXGI DuplicateOutput failed (hr=0x"
                      << std::hex << hr << std::dec << ")." << std::endl;
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        DXGI_OUTDUPL_DESC dup_desc{};
        dup->GetDesc(&dup_desc);
        const int cap_w = static_cast<int>(dup_desc.ModeDesc.Width);
        const int cap_h = static_cast<int>(dup_desc.ModeDesc.Height);
        if (cap_w <= 0 || cap_h <= 0) {
            SafeRelease(dup);
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        D3D11_TEXTURE2D_DESC gpu_desc{};
        gpu_desc.Width = static_cast<UINT>(cap_w);
        gpu_desc.Height = static_cast<UINT>(cap_h);
        gpu_desc.MipLevels = 1;
        gpu_desc.ArraySize = 1;
        gpu_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        gpu_desc.SampleDesc.Count = 1;
        gpu_desc.Usage = D3D11_USAGE_DEFAULT;
        gpu_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        gpu_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

        constexpr size_t kGpuRingSize = 4;
        std::vector<ID3D11Texture2D*> gpu_ring;
        const char* cpu_cap_env = std::getenv("ROCC_WIN_CPU_CAPTURE");
        const bool force_cpu_capture = (cpu_cap_env && std::strcmp(cpu_cap_env, "1") == 0);
        if (!force_cpu_capture) {
            for (size_t i = 0; i < kGpuRingSize; ++i) {
                ID3D11Texture2D* gtex = nullptr;
                if (SUCCEEDED(d3d_device->CreateTexture2D(&gpu_desc, nullptr, &gtex)) && gtex) {
                    gpu_ring.push_back(gtex);
                }
            }
        }

        D3D11_TEXTURE2D_DESC staging_desc{};
        staging_desc.Width = static_cast<UINT>(cap_w);
        staging_desc.Height = static_cast<UINT>(cap_h);
        staging_desc.MipLevels = 1;
        staging_desc.ArraySize = 1;
        staging_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        staging_desc.SampleDesc.Count = 1;
        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        ID3D11Texture2D* staging = nullptr;
        hr = d3d_device->CreateTexture2D(&staging_desc, nullptr, &staging);
        if (FAILED(hr) || !staging) {
            for (auto* gtex : gpu_ring) SafeRelease(gtex);
            SafeRelease(dup);
            SafeRelease(d3d_ctx);
            SafeRelease(d3d_device);
            if (com_init) CoUninitialize();
            impl_->running = false;
            promise.set_value(false);
            return;
        }

        std::cout << "[Capture] Started Windows DXGI screen capture ("
                  << cap_w << "x" << cap_h << "@" << impl_->fps << "fps, mode="
                  << (!gpu_ring.empty() ? "gpu-d3d11" : "cpu-staging") << ")" << std::endl;
        promise.set_value(true);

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
                    std::cerr << "[Capture] DXGI access lost during screen capture." << std::endl;
                }
                break;
            }

            if (desktop_res) {
                ID3D11Texture2D* tex = nullptr;
                if (SUCCEEDED(desktop_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                          reinterpret_cast<void**>(&tex))) && tex) {
                    const int64_t ts_us = NowSteadyMicros();
                    bool pushed_gpu = false;
                    if (!gpu_ring.empty()) {
                        ID3D11Texture2D* free_slot = nullptr;
                        for (auto* slot : gpu_ring) {
                            slot->AddRef();
                            if (slot->Release() == 1) {
                                free_slot = slot;
                                break;
                            }
                        }
                        if (free_slot) {
                            d3d_ctx->CopyResource(free_slot, tex);
                            d3d_ctx->Flush();
                            if (auto gpu_buf = rocc::webrtc::VideoFrameBuffer::FromD3D11Texture2D(
                                    free_slot, d3d_device)) {
                                std::lock_guard<std::mutex> lock(impl_->sink_mutex);
                                if (impl_->sink && impl_->running.load(std::memory_order_relaxed)) {
                                    impl_->sink->OnCapturedFrameBuffer(gpu_buf, ts_us);
                                    pushed_gpu = true;
                                }
                            }
                        }
                    }
                    if (!pushed_gpu) {
                        d3d_ctx->CopyResource(staging, tex);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(d3d_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                            std::lock_guard<std::mutex> lock(impl_->sink_mutex);
                            if (impl_->sink && impl_->running.load(std::memory_order_relaxed)) {
                                impl_->scratch_frame.PreparePacked(
                                    rocc::webrtc::PixelFormat::BGRA, cap_w, cap_h, ts_us);
                                CopyPlaneRows(static_cast<const uint8_t*>(mapped.pData),
                                              static_cast<int>(mapped.RowPitch),
                                              impl_->scratch_frame.MutablePlaneY(),
                                              impl_->scratch_frame.stride_y,
                                              cap_w * 4,
                                              cap_h);
                                impl_->sink->OnCapturedFrame(impl_->scratch_frame);
                            }
                            d3d_ctx->Unmap(staging, 0);
                        }
                    }
                    SafeRelease(tex);
                }
                SafeRelease(desktop_res);
            }
            (void)dup->ReleaseFrame();

            const auto elapsed = std::chrono::steady_clock::now() - tick_start;
            if (elapsed < frame_interval && impl_->running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(frame_interval - elapsed);
            }
        }

        for (auto* gtex : gpu_ring) SafeRelease(gtex);
        SafeRelease(staging);
        SafeRelease(dup);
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
