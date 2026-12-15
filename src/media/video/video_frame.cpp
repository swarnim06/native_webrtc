#include "rocc/webrtc/media/video_frame.h"
#include "adapters/libwebrtc/native_bridge.h"

#include <cstring>

namespace rocc::webrtc {
namespace {

bool ValidI420Dims(int width, int height) {
    return width > 0 && height > 0;
}

size_t I420PlaneYBytes(int width, int height, int stride_y) {
    return static_cast<size_t>(stride_y > 0 ? stride_y : width) * static_cast<size_t>(height);
}

size_t I420ChromaHeight(int height) {
    return static_cast<size_t>((height + 1) / 2);
}

size_t I420MinUvStride(int width) {
    return static_cast<size_t>((width + 1) / 2);
}

size_t Nv12MinUvStride(int width) {
    return static_cast<size_t>((width + 1) / 2) * 2;
}

}  // namespace

void VideoFrame::PrepareI420(int w, int h, int64_t ts_us) {
    if (!ValidI420Dims(w, h)) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    const int uv_width = (w + 1) / 2;
    const int uv_height = (h + 1) / 2;
    width = w;
    height = h;
    format = PixelFormat::I420;
    rotation = VideoRotation::Rotation0;
    timestamp_us = ts_us;
    stride_y = w;
    stride_u = uv_width;
    stride_v = uv_width;
    const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t uv_size = static_cast<size_t>(uv_width) * static_cast<size_t>(uv_height);
    data.resize(y_size + uv_size * 2);
}

void VideoFrame::PrepareNV12(int w, int h, int64_t ts_us) {
    if (!ValidI420Dims(w, h)) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    const int uv_stride = static_cast<int>(Nv12MinUvStride(w));
    const int uv_height = (h + 1) / 2;
    width = w;
    height = h;
    format = PixelFormat::NV12;
    rotation = VideoRotation::Rotation0;
    timestamp_us = ts_us;
    stride_y = w;
    stride_u = uv_stride;
    stride_v = 0;
    const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t uv_size = static_cast<size_t>(uv_stride) * static_cast<size_t>(uv_height);
    data.resize(y_size + uv_size);
}

void VideoFrame::PreparePacked(PixelFormat fmt, int w, int h, int64_t ts_us) {
    if (fmt == PixelFormat::I420) {
        PrepareI420(w, h, ts_us);
        return;
    }
    if (fmt == PixelFormat::NV12) {
        PrepareNV12(w, h, ts_us);
        return;
    }
    if (w <= 0 || h <= 0) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    width = w;
    height = h;
    format = fmt;
    rotation = VideoRotation::Rotation0;
    timestamp_us = ts_us;
    stride_y = w * 4;
    stride_u = 0;
    stride_v = 0;
    data.resize(static_cast<size_t>(stride_y) * static_cast<size_t>(h));
}

VideoFrame VideoFrame::CreateI420(int width, int height, int64_t timestamp_us) {
    VideoFrame frame;
    frame.PrepareI420(width, height, timestamp_us);
    return frame;
}

VideoFrame VideoFrame::CreateNV12(int width, int height, int64_t timestamp_us) {
    VideoFrame frame;
    frame.PrepareNV12(width, height, timestamp_us);
    return frame;
}

VideoFrame VideoFrame::CreatePacked(
    PixelFormat format, int width, int height, int64_t timestamp_us) {
    VideoFrame frame;
    frame.PreparePacked(format, width, height, timestamp_us);
    return frame;
}

bool VideoFrame::IsValid() const noexcept {
    if (width <= 0 || height <= 0 || data.empty()) {
        return false;
    }
    if (format == PixelFormat::I420) {
        const int sy = stride_y > 0 ? stride_y : width;
        const int min_uv = static_cast<int>(I420MinUvStride(width));
        const int su = stride_u > 0 ? stride_u : min_uv;
        const int sv = stride_v > 0 ? stride_v : min_uv;
        if (sy < width || su < min_uv || sv < min_uv) {
            return false;
        }
        const size_t uv_rows = I420ChromaHeight(height);
        const size_t required = static_cast<size_t>(sy) * static_cast<size_t>(height) +
                                static_cast<size_t>(su) * uv_rows +
                                static_cast<size_t>(sv) * uv_rows;
        return data.size() >= required;
    }
    if (format == PixelFormat::NV12) {
        const int sy = stride_y > 0 ? stride_y : width;
        const int min_uv = static_cast<int>(Nv12MinUvStride(width));
        const int su = stride_u > 0 ? stride_u : min_uv;
        if (sy < width || su < min_uv) {
            return false;
        }
        const size_t uv_rows = I420ChromaHeight(height);
        const size_t required = static_cast<size_t>(sy) * static_cast<size_t>(height) +
                                static_cast<size_t>(su) * uv_rows;
        return data.size() >= required;
    }
    const int stride = stride_y > 0 ? stride_y : width * 4;
    if (stride < width * 4) {
        return false;
    }
    const size_t required = static_cast<size_t>(stride) * static_cast<size_t>(height);
    return data.size() >= required;
}

const uint8_t* VideoFrame::PlaneY() const noexcept {
    return IsValid() ? data.data() : nullptr;
}

uint8_t* VideoFrame::MutablePlaneY() noexcept {
    return IsValid() ? data.data() : nullptr;
}

const uint8_t* VideoFrame::PlaneU() const noexcept {
    if (!IsValid() || (format != PixelFormat::I420 && format != PixelFormat::NV12)) {
        return nullptr;
    }
    return data.data() + I420PlaneYBytes(width, height, stride_y);
}

uint8_t* VideoFrame::MutablePlaneU() noexcept {
    if (!IsValid() || (format != PixelFormat::I420 && format != PixelFormat::NV12)) {
        return nullptr;
    }
    return data.data() + I420PlaneYBytes(width, height, stride_y);
}

const uint8_t* VideoFrame::PlaneV() const noexcept {
    if (!IsValid() || format != PixelFormat::I420) {
        return nullptr;
    }
    const int su = stride_u > 0 ? stride_u : static_cast<int>(I420MinUvStride(width));
    const size_t y_bytes = I420PlaneYBytes(width, height, stride_y);
    const size_t u_bytes = static_cast<size_t>(su) * I420ChromaHeight(height);
    return data.data() + y_bytes + u_bytes;
}

uint8_t* VideoFrame::MutablePlaneV() noexcept {
    if (!IsValid() || format != PixelFormat::I420) {
        return nullptr;
    }
    const int su = stride_u > 0 ? stride_u : static_cast<int>(I420MinUvStride(width));
    const size_t y_bytes = I420PlaneYBytes(width, height, stride_y);
    const size_t u_bytes = static_cast<size_t>(su) * I420ChromaHeight(height);
    return data.data() + y_bytes + u_bytes;
}

bool VideoFrame::CopyToBGRA(uint8_t* dst_bgra, int dst_stride_bytes) const noexcept {
    if (!IsValid() || !dst_bgra || dst_stride_bytes < width * 4) {
        return false;
    }
    int sy = stride_y;
    int su = stride_u;
    int sv = stride_v;
    if (format == PixelFormat::I420) {
        if (sy <= 0) sy = width;
        if (su <= 0) su = static_cast<int>(I420MinUvStride(width));
        if (sv <= 0) sv = static_cast<int>(I420MinUvStride(width));
    } else if (format == PixelFormat::NV12) {
        if (sy <= 0) sy = width;
        if (su <= 0) su = static_cast<int>(Nv12MinUvStride(width));
    } else {
        if (sy <= 0) sy = width * 4;
    }
    return internal::NativeVideoFrame_ConvertToBgra(
        static_cast<int>(format),
        width,
        height,
        PlaneY(),
        sy,
        PlaneU(),
        su,
        PlaneV(),
        sv,
        dst_bgra,
        dst_stride_bytes);
}

}  // namespace rocc::webrtc
