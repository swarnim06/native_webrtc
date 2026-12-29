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

        // Enumerate all DXGI adapters and outputs so displays attached to a secondary
        // adapter (e.g. hybrid Intel iGPU + discrete GPU) can be captured cleanly without
        // silently falling back to output 0.
        IDXGIFactory1* dxgi_factory = nullptr;
        hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&dxgi_factory));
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
            bool in_flight{false};
        };

        struct CaptureRingState {
            std::mutex mutex;
            std::vector<CaptureRingSlot> slots;
            bool uses_keyed_mutex{false};

            void Clear() {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& s : slots) {
                    SafeRelease(s.keyed_mutex);
                    SafeRelease(s.tex);
                }
                slots.clear();
                uses_keyed_mutex = false;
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

        int cap_w = 0;
        int cap_h = 0;
        std::shared_ptr<CaptureRingState> ring_state = std::make_shared<CaptureRingState>();
        ID3D11Texture2D* staging = nullptr;
        constexpr size_t kGpuRingSize = 4;

        auto rebuild_surfaces = [&](int w, int h) -> bool {
            // Retire any previous ring cleanly so in-flight SlotCookies release their own
            // shared_ptr<CaptureRingState> safely without touching the new ring.
            ring_state = std::make_shared<CaptureRingState>();
            SafeRelease(staging);
            if (w <= 0 || h <= 0) return false;
            cap_w = w;
            cap_h = h;

            if (!force_cpu_capture) {
                auto try_alloc_ring = [&](UINT misc_flags, bool want_km) -> bool {
                    D3D11_TEXTURE2D_DESC gpu_desc{};
                    gpu_desc.Width = static_cast<UINT>(cap_w);
                    gpu_desc.Height = static_cast<UINT>(cap_h);
                    gpu_desc.MipLevels = 1;
                    gpu_desc.ArraySize = 1;
                    gpu_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    gpu_desc.SampleDesc.Count = 1;
                    gpu_desc.Usage = D3D11_USAGE_DEFAULT;
                    gpu_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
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
                        ring_state->slots[created].tex = gtex;
                        ring_state->slots[created].keyed_mutex = km;
                        ring_state->slots[created].in_flight = false;
                        ++created;
                    }
                    if (created == 0) {
                        for (auto& s : ring_state->slots) {
                            SafeRelease(s.keyed_mutex);
                            SafeRelease(s.tex);
                        }
                        ring_state->slots.clear();
                        return false;
                    }
                    ring_state->slots.resize(created);
                    ring_state->uses_keyed_mutex = want_km;
                    return true;
                };

                if (!try_alloc_ring(D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, true)) {
                    std::cerr << "[Capture] D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX unavailable; "
                                 "falling back to D3D11_RESOURCE_MISC_SHARED." << std::endl;
                    (void)try_alloc_ring(D3D11_RESOURCE_MISC_SHARED, false);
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
        if (!rebuild_surfaces(static_cast<int>(dup_desc.ModeDesc.Width),
                              static_cast<int>(dup_desc.ModeDesc.Height))) {
            ring_state.reset();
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
                  << ")" << std::endl;
        promise.set_value(true);

        uint64_t frames_captured = 0;
        uint64_t ring_exhausted = 0;
        uint64_t access_loss_recoveries = 0;
        uint64_t cpu_readbacks = 0;
        uint64_t cpu_readback_us_total = 0;
        auto last_stats_log = std::chrono::steady_clock::now();
        auto last_ring_warn = std::chrono::steady_clock::now() - std::chrono::seconds(10);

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
                    const int nw = static_cast<int>(nd.ModeDesc.Width);
                    const int nh = static_cast<int>(nd.ModeDesc.Height);
                    if (nw != cap_w || nh != cap_h) {
                        if (!rebuild_surfaces(nw, nh)) {
                            std::cerr << "[Capture] Failed to rebuild surfaces after mode change ("
                                      << nw << "x" << nh << ")." << std::endl;
                            return false;
                        }
                    }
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
                    ICaptureFrameSink* sink_ptr = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(impl_->sink_mutex);
                        if (impl_->running.load(std::memory_order_relaxed)) {
                            sink_ptr = impl_->sink;
                        }
                    }
                    if (!ring_state->slots.empty()) {
                        size_t slot_idx = ring_state->slots.size();
                        ID3D11Texture2D* slot_tex = nullptr;
                        IDXGIKeyedMutex* slot_km = nullptr;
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
                                break;
                            }
                        }
                        if (slot_tex) {
                            d3d_ctx->CopyResource(slot_tex, tex);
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
                                if (sink_ptr) {
                                    sink_ptr->OnCapturedFrameBuffer(gpu_buf, ts_us);
                                    ++frames_captured;
                                }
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
                            if (sink_ptr) {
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
                const uint64_t avg_rb_us = cpu_readbacks > 0 ? (cpu_readback_us_total / cpu_readbacks) : 0;
                std::cout << "[CaptureStats] display=" << impl_->display_index
                          << " frames=" << frames_captured
                          << " ringExhausted=" << ring_exhausted
                          << " accessLossRecoveries=" << access_loss_recoveries
                          << " cpuReadbacks=" << cpu_readbacks
                          << " avgReadbackUs=" << avg_rb_us << std::endl;
            }

            const auto elapsed = std::chrono::steady_clock::now() - tick_start;
            if (elapsed < frame_interval && impl_->running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(frame_interval - elapsed);
            }
        }

        const uint64_t avg_rb_us = cpu_readbacks > 0 ? (cpu_readback_us_total / cpu_readbacks) : 0;
        std::cout << "[CaptureStats] stop display=" << impl_->display_index
                  << " frames=" << frames_captured
                  << " ringExhausted=" << ring_exhausted
                  << " accessLossRecoveries=" << access_loss_recoveries
                  << " cpuReadbacks=" << cpu_readbacks
                  << " avgReadbackUs=" << avg_rb_us << std::endl;

        ring_state.reset();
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
