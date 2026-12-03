#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include "capture_source.h"

#include <atomic>
#include <chrono>
#include <cstring>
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

} // namespace

struct WinCameraCaptureBackend::Impl {
    size_t device_index{0};
    ICaptureFrameSink* sink{nullptr};
    std::atomic<bool> running{false};
    std::thread worker;
    int width{1280};
    int height{720};
    int fps{30};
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

    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init = (hr_com == S_OK || hr_com == S_FALSE);
    if (FAILED(MFStartup(MF_VERSION))) {
        if (com_init) CoUninitialize();
        return false;
    }

    IMFAttributes* attrs = nullptr;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;

    HRESULT hr = MFCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) {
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
        return false;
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
        return false;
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
        return false;
    }

    IMFMediaType* type = nullptr;
    MFCreateMediaType(&type);
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type);
    SafeRelease(type);

    IMFMediaType* cur_type = nullptr;
    UINT32 actual_w = static_cast<UINT32>(width);
    UINT32 actual_h = static_cast<UINT32>(height);
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur_type)) && cur_type) {
        MFGetAttributeSize(cur_type, MF_MT_FRAME_SIZE, &actual_w, &actual_h);
        SafeRelease(cur_type);
    }

    if (FAILED(hr) || actual_w == 0 || actual_h == 0) {
        SafeRelease(reader);
        MFShutdown();
        if (com_init) CoUninitialize();
        return false;
    }

    impl_->sink = sink;
    impl_->width = static_cast<int>(actual_w);
    impl_->height = static_cast<int>(actual_h);
    impl_->fps = fps;
    impl_->running = true;

    impl_->worker = std::thread([this, reader, com_init]() {
        while (impl_->running) {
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
                        const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
                        if (cur_len >= expected && impl_->sink) {
                            auto frame = rocc::webrtc::VideoFrame::CreatePacked(
                                rocc::webrtc::PixelFormat::BGRA, w, h, NowSteadyMicros());
                            std::memcpy(frame.MutablePlaneY(), data, expected);
                            impl_->sink->OnCapturedFrame(frame);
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

    std::cout << "[Capture] Started Windows MediaFoundation camera [" << idx << "] ("
              << impl_->width << "x" << impl_->height << ")" << std::endl;
    return true;
}

void WinCameraCaptureBackend::Stop() {
    impl_->running = false;
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    impl_->sink = nullptr;
}

} // namespace webrtc_demo

#endif // _WIN32
