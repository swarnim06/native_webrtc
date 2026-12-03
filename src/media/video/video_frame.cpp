#include "rocc/webrtc/media/video_frame.h"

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

}  // namespace

VideoFrame VideoFrame::CreateI420(int width, int height, int64_t timestamp_us) {
    VideoFrame frame;
    if (!ValidI420Dims(width, height)) {
        return frame;
    }
    const int uv_width = (width + 1) / 2;
    const int uv_height = (height + 1) / 2;
    frame.width = width;
    frame.height = height;
    frame.format = PixelFormat::I420;
    frame.rotation = VideoRotation::Rotation0;
    frame.timestamp_us = timestamp_us;
    frame.stride_y = width;
    frame.stride_u = uv_width;
    frame.stride_v = uv_width;
    const size_t y_size = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t uv_size = static_cast<size_t>(uv_width) * static_cast<size_t>(uv_height);
    frame.data.assign(y_size + uv_size * 2, 0);
    return frame;
}

VideoFrame VideoFrame::CreatePacked(
    PixelFormat format, int width, int height, int64_t timestamp_us) {
    VideoFrame frame;
    if (format == PixelFormat::I420) {
        return CreateI420(width, height, timestamp_us);
    }
    if (width <= 0 || height <= 0) {
        return frame;
    }
    frame.width = width;
    frame.height = height;
    frame.format = format;
    frame.rotation = VideoRotation::Rotation0;
    frame.timestamp_us = timestamp_us;
    frame.stride_y = width * 4;
    frame.stride_u = 0;
    frame.stride_v = 0;
    frame.data.assign(static_cast<size_t>(frame.stride_y) * static_cast<size_t>(height), 0);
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
    if (!IsValid() || format != PixelFormat::I420) {
        return nullptr;
    }
    return data.data() + I420PlaneYBytes(width, height, stride_y);
}

uint8_t* VideoFrame::MutablePlaneU() noexcept {
    if (!IsValid() || format != PixelFormat::I420) {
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

}  // namespace rocc::webrtc
