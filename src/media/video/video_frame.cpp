#include "rocc/webrtc/media/video_frame.h"
#include "adapters/libwebrtc/native_bridge.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

namespace rocc::webrtc {
namespace {

bool CheckedMulSize(size_t a, size_t b, size_t& out) noexcept {
    if (a > 0 && b > (std::numeric_limits<size_t>::max)() / a) {
        return false;
    }
    out = a * b;
    return true;
}

bool CheckedAddSize(size_t a, size_t b, size_t& out) noexcept {
    if (a > (std::numeric_limits<size_t>::max)() - b) {
        return false;
    }
    out = a + b;
    return true;
}

bool ValidI420Dims(int width, int height) {
    constexpr int kMaxVideoDimension = 16384;
    return width > 0 && height > 0 && width <= kMaxVideoDimension && height <= kMaxVideoDimension;
}

constexpr size_t kMaxPreparedFrameBytes = 512ULL * 1024ULL * 1024ULL;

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
    size_t y_size = 0, uv_single = 0, uv_pair = 0, total = 0;
    if (!CheckedMulSize(static_cast<size_t>(w), static_cast<size_t>(h), y_size) ||
        !CheckedMulSize(static_cast<size_t>(uv_width), static_cast<size_t>(uv_height), uv_single) ||
        !CheckedMulSize(uv_single, 2u, uv_pair) ||
        !CheckedAddSize(y_size, uv_pair, total) ||
        total > kMaxPreparedFrameBytes) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    data.resize(total);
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
    size_t y_size = 0, uv_size = 0, total = 0;
    if (!CheckedMulSize(static_cast<size_t>(w), static_cast<size_t>(h), y_size) ||
        !CheckedMulSize(static_cast<size_t>(uv_stride), static_cast<size_t>(uv_height), uv_size) ||
        !CheckedAddSize(y_size, uv_size, total) ||
        total > kMaxPreparedFrameBytes) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    data.resize(total);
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
    if (!ValidI420Dims(w, h)) {
        width = 0;
        height = 0;
        data.clear();
        return;
    }
    const int packed_stride = w * 4;
    size_t required = 0;
    if (!CheckedMulSize(static_cast<size_t>(packed_stride), static_cast<size_t>(h), required) ||
        required > kMaxPreparedFrameBytes) {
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
    stride_y = packed_stride;
    stride_u = 0;
    stride_v = 0;
    data.resize(required);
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
    if (!ValidI420Dims(width, height) || data.empty()) {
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
        size_t yb = 0, ub = 0, vb = 0, yub = 0, required = 0;
        if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(height), yb) ||
            !CheckedMulSize(static_cast<size_t>(su), uv_rows, ub) ||
            !CheckedMulSize(static_cast<size_t>(sv), uv_rows, vb) ||
            !CheckedAddSize(yb, ub, yub) ||
            !CheckedAddSize(yub, vb, required)) {
            return false;
        }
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
        size_t yb = 0, uvb = 0, required = 0;
        if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(height), yb) ||
            !CheckedMulSize(static_cast<size_t>(su), uv_rows, uvb) ||
            !CheckedAddSize(yb, uvb, required)) {
            return false;
        }
        return data.size() >= required;
    }
    if (width > (std::numeric_limits<int>::max)() / 4) {
        return false;
    }
    const int min_stride = width * 4;
    const int stride = stride_y > 0 ? stride_y : min_stride;
    if (stride < min_stride) {
        return false;
    }
    size_t required = 0;
    if (!CheckedMulSize(static_cast<size_t>(stride), static_cast<size_t>(height), required)) {
        return false;
    }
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

bool VideoFrameView::CopyToBGRA(uint8_t* dst_bgra, int dst_stride_bytes) const noexcept {
    if (!IsValid() || !dst_bgra || width > (std::numeric_limits<int>::max)() / 4 ||
        dst_stride_bytes < width * 4) {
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
        plane_y,
        sy,
        plane_u,
        su,
        plane_v,
        sv,
        dst_bgra,
        dst_stride_bytes);
}

bool VideoFrame::CopyToBGRA(uint8_t* dst_bgra, int dst_stride_bytes) const noexcept {
    return VideoFrameView::FromFrame(*this).CopyToBGRA(dst_bgra, dst_stride_bytes);
}

namespace {

bool ComputeBufferSpec(PixelFormat fmt,
                       int w,
                       int h,
                       int& out_sy,
                       int& out_su,
                       int& out_sv,
                       size_t& out_bytes) {
    if (!ValidI420Dims(w, h)) return false;
    if (fmt == PixelFormat::I420) {
        const int uv_w = (w + 1) / 2;
        const int uv_h = (h + 1) / 2;
        size_t ys = 0, uvs = 0, uvp = 0, tot = 0;
        if (!CheckedMulSize(static_cast<size_t>(w), static_cast<size_t>(h), ys) ||
            !CheckedMulSize(static_cast<size_t>(uv_w), static_cast<size_t>(uv_h), uvs) ||
            !CheckedMulSize(uvs, 2u, uvp) ||
            !CheckedAddSize(ys, uvp, tot) ||
            tot > kMaxPreparedFrameBytes) {
            return false;
        }
        out_sy = w;
        out_su = uv_w;
        out_sv = uv_w;
        out_bytes = tot;
        return true;
    }
    if (fmt == PixelFormat::NV12) {
        const int uv_s = static_cast<int>(Nv12MinUvStride(w));
        const int uv_h = (h + 1) / 2;
        size_t ys = 0, uvs = 0, tot = 0;
        if (!CheckedMulSize(static_cast<size_t>(w), static_cast<size_t>(h), ys) ||
            !CheckedMulSize(static_cast<size_t>(uv_s), static_cast<size_t>(uv_h), uvs) ||
            !CheckedAddSize(ys, uvs, tot) ||
            tot > kMaxPreparedFrameBytes) {
            return false;
        }
        out_sy = w;
        out_su = uv_s;
        out_sv = 0;
        out_bytes = tot;
        return true;
    }
    if (fmt == PixelFormat::BGRA || fmt == PixelFormat::RGBA) {
        if (w > (std::numeric_limits<int>::max)() / 4) return false;
        const int sy = w * 4;
        size_t tot = 0;
        if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(h), tot) ||
            tot > kMaxPreparedFrameBytes) {
            return false;
        }
        out_sy = sy;
        out_su = 0;
        out_sv = 0;
        out_bytes = tot;
        return true;
    }
    return false;
}

void CopyPlaneRows(const uint8_t* src,
                   int src_stride,
                   uint8_t* dst,
                   int dst_stride,
                   int row_bytes,
                   int rows) {
    if (!src || !dst || row_bytes <= 0 || rows <= 0) return;
    if (src_stride == row_bytes && dst_stride == row_bytes) {
        std::memcpy(dst, src, static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
        return;
    }
    for (int r = 0; r < rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * static_cast<size_t>(dst_stride),
                    src + static_cast<size_t>(r) * static_cast<size_t>(src_stride),
                    static_cast<size_t>(row_bytes));
    }
}

}  // namespace

class VideoFrameBuffer::Impl {
public:
    ~Impl() {
        if (native_release_fn && native_handle) {
            native_release_fn(native_handle, native_release_ctx);
            native_handle = nullptr;
            native_aux_handle = nullptr;
        }
    }

    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::I420};
    int stride_y{0};
    int stride_u{0};
    int stride_v{0};
    size_t y_offset{0};
    size_t u_offset{0};
    size_t v_offset{0};
    NativeBufferType native_type{NativeBufferType::None};
    void* native_handle{nullptr};
    void* native_aux_handle{nullptr};
    void (*native_release_fn)(void*, void*){nullptr};
    void* native_release_ctx{nullptr};
    std::vector<uint8_t> data;
    std::mutex pin_mutex;
    std::shared_ptr<const VideoFrameBuffer> self_pin;
    size_t pin_count{0};
};

class VideoFrameBufferPool::Impl : public std::enable_shared_from_this<VideoFrameBufferPool::Impl> {
public:
    explicit Impl(size_t max_cached) : max_cached_(max_cached) {}

    std::vector<uint8_t> Take(size_t bytes) {
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < free_lists_.size(); ++i) {
            if (free_lists_[i].size() == bytes || free_lists_[i].capacity() >= bytes) {
                auto vec = std::move(free_lists_[i]);
                free_lists_.erase(free_lists_.begin() + static_cast<ptrdiff_t>(i));
                if (vec.size() < bytes) vec.resize(bytes);
                return vec;
            }
        }
        return std::vector<uint8_t>(bytes);
    }

    void Recycle(std::vector<uint8_t>&& vec) {
        if (vec.empty() || max_cached_ == 0) return;
        std::lock_guard<std::mutex> lock(mu_);
        if (free_lists_.size() >= max_cached_) {
            free_lists_.erase(free_lists_.begin());
        }
        free_lists_.push_back(std::move(vec));
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mu_);
        free_lists_.clear();
    }

private:
    size_t max_cached_;
    std::mutex mu_;
    std::vector<std::vector<uint8_t>> free_lists_;
};

bool VideoFrameView::IsValid() const noexcept {
    if (!ValidI420Dims(width, height) || !plane_y) return false;
    if (format == PixelFormat::I420) {
        if (!plane_u || !plane_v) return false;
        const int sy = stride_y > 0 ? stride_y : width;
        const int min_uv = static_cast<int>(I420MinUvStride(width));
        const int su = stride_u > 0 ? stride_u : min_uv;
        const int sv = stride_v > 0 ? stride_v : min_uv;
        if (sy < width || su < min_uv || sv < min_uv) return false;
        if (data_size > 0) {
            const size_t uv_rows = I420ChromaHeight(height);
            size_t yb = 0, ub = 0, vb = 0, yub = 0, req = 0;
            if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(height), yb) ||
                !CheckedMulSize(static_cast<size_t>(su), uv_rows, ub) ||
                !CheckedMulSize(static_cast<size_t>(sv), uv_rows, vb) ||
                !CheckedAddSize(yb, ub, yub) ||
                !CheckedAddSize(yub, vb, req) ||
                data_size < req) {
                return false;
            }
        }
        return true;
    }
    if (format == PixelFormat::NV12) {
        if (!plane_u) return false;
        const int sy = stride_y > 0 ? stride_y : width;
        const int min_uv = static_cast<int>(Nv12MinUvStride(width));
        const int su = stride_u > 0 ? stride_u : min_uv;
        if (sy < width || su < min_uv) return false;
        if (data_size > 0) {
            const size_t uv_rows = I420ChromaHeight(height);
            size_t yb = 0, uvb = 0, req = 0;
            if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(height), yb) ||
                !CheckedMulSize(static_cast<size_t>(su), uv_rows, uvb) ||
                !CheckedAddSize(yb, uvb, req) ||
                data_size < req) {
                return false;
            }
        }
        return true;
    }
    if (format == PixelFormat::BGRA || format == PixelFormat::RGBA) {
        if (width > (std::numeric_limits<int>::max)() / 4) return false;
        const int sy = stride_y > 0 ? stride_y : width * 4;
        if (sy < width * 4) return false;
        if (data_size > 0) {
            size_t req = 0;
            if (!CheckedMulSize(static_cast<size_t>(sy), static_cast<size_t>(height), req) ||
                data_size < req) {
                return false;
            }
        }
        return true;
    }
    return false;
}

VideoFrameView VideoFrameView::FromFrame(const VideoFrame& frame) noexcept {
    VideoFrameView view;
    view.width = frame.width;
    view.height = frame.height;
    view.format = frame.format;
    view.rotation = frame.rotation;
    view.timestamp_us = frame.timestamp_us;
    view.data_size = frame.data.size();
    if (!frame.IsValid()) return view;

    if (frame.format == PixelFormat::I420) {
        view.stride_y = frame.stride_y > 0 ? frame.stride_y : frame.width;
        const int min_uv = static_cast<int>(I420MinUvStride(frame.width));
        view.stride_u = frame.stride_u > 0 ? frame.stride_u : min_uv;
        view.stride_v = frame.stride_v > 0 ? frame.stride_v : min_uv;
        view.plane_y = frame.PlaneY();
        view.plane_u = frame.PlaneU();
        view.plane_v = frame.PlaneV();
    } else if (frame.format == PixelFormat::NV12) {
        view.stride_y = frame.stride_y > 0 ? frame.stride_y : frame.width;
        view.stride_u = frame.stride_u > 0 ? frame.stride_u : static_cast<int>(Nv12MinUvStride(frame.width));
        view.plane_y = frame.PlaneY();
        view.plane_u = frame.PlaneU();
    } else {
        view.stride_y = frame.stride_y > 0 ? frame.stride_y : frame.width * 4;
        view.plane_y = frame.PlaneY();
    }
    return view;
}

VideoFrameView VideoFrameView::FromBuffer(const VideoFrameBuffer& buffer,
                                          int64_t timestamp_us,
                                          VideoRotation rotation) noexcept {
    return buffer.View(timestamp_us, rotation);
}

VideoFrameBuffer::VideoFrameBuffer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VideoFrameBuffer::~VideoFrameBuffer() = default;

namespace {

std::shared_ptr<VideoFrameBuffer> AllocatePooledBuffer(PixelFormat fmt,
                                                       int w,
                                                       int h,
                                                       VideoFrameBufferPool* pool) {
    if (pool) {
        return pool->Acquire(fmt, w, h);
    }
    int sy = 0, su = 0, sv = 0;
    size_t total = 0;
    if (!ComputeBufferSpec(fmt, w, h, sy, su, sv, total)) return nullptr;
    auto impl = std::make_unique<VideoFrameBuffer::Impl>();
    impl->width = w;
    impl->height = h;
    impl->format = fmt;
    impl->stride_y = sy;
    impl->stride_u = su;
    impl->stride_v = sv;
    impl->data.resize(total);
    if (fmt == PixelFormat::I420) {
        impl->u_offset = static_cast<size_t>(sy) * static_cast<size_t>(h);
        impl->v_offset = impl->u_offset + static_cast<size_t>(su) * I420ChromaHeight(h);
    } else if (fmt == PixelFormat::NV12) {
        impl->u_offset = static_cast<size_t>(sy) * static_cast<size_t>(h);
    }
    return std::make_shared<VideoFrameBuffer>(std::move(impl));
}

}  // namespace

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::CreateI420(int width, int height) {
    return AllocatePooledBuffer(PixelFormat::I420, width, height, nullptr);
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::CreateNV12(int width, int height) {
    return AllocatePooledBuffer(PixelFormat::NV12, width, height, nullptr);
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::CreatePacked(PixelFormat format,
                                                                 int width,
                                                                 int height) {
    return AllocatePooledBuffer(format, width, height, nullptr);
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::CopyFrom(
    const VideoFrameView& view, VideoFrameBufferPool* pool) {
    if (!view.IsValid()) return nullptr;
    auto buf = AllocatePooledBuffer(view.format, view.width, view.height, pool);
    if (!buf || !buf->IsValid()) return nullptr;

    if (view.format == PixelFormat::I420) {
        const int sy = view.stride_y > 0 ? view.stride_y : view.width;
        const int min_uv = static_cast<int>(I420MinUvStride(view.width));
        const int su = view.stride_u > 0 ? view.stride_u : min_uv;
        const int sv = view.stride_v > 0 ? view.stride_v : min_uv;
        const int uv_h = static_cast<int>(I420ChromaHeight(view.height));
        CopyPlaneRows(view.plane_y, sy, buf->MutablePlaneY(), buf->stride_y(), view.width, view.height);
        CopyPlaneRows(view.plane_u, su, buf->MutablePlaneU(), buf->stride_u(), min_uv, uv_h);
        CopyPlaneRows(view.plane_v, sv, buf->MutablePlaneV(), buf->stride_v(), min_uv, uv_h);
    } else if (view.format == PixelFormat::NV12) {
        const int sy = view.stride_y > 0 ? view.stride_y : view.width;
        const int min_uv = static_cast<int>(Nv12MinUvStride(view.width));
        const int su = view.stride_u > 0 ? view.stride_u : min_uv;
        const int uv_h = static_cast<int>(I420ChromaHeight(view.height));
        CopyPlaneRows(view.plane_y, sy, buf->MutablePlaneY(), buf->stride_y(), view.width, view.height);
        CopyPlaneRows(view.plane_u, su, buf->MutablePlaneU(), buf->stride_u(), min_uv, uv_h);
    } else {
        const int sy = view.stride_y > 0 ? view.stride_y : view.width * 4;
        CopyPlaneRows(view.plane_y, sy, buf->MutablePlaneY(), buf->stride_y(), view.width * 4, view.height);
    }
    return buf;
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::ConvertToI420(
    const VideoFrameView& view, VideoFrameBufferPool* pool) {
    if (!view.IsValid()) return nullptr;
    if (view.format == PixelFormat::I420) {
        return CopyFrom(view, pool);
    }
    auto buf = AllocatePooledBuffer(PixelFormat::I420, view.width, view.height, pool);
    if (!buf || !buf->IsValid()) return nullptr;

    int sy = view.stride_y;
    int su = view.stride_u;
    int sv = view.stride_v;
    if (view.format == PixelFormat::NV12) {
        if (sy <= 0) sy = view.width;
        if (su <= 0) su = static_cast<int>(Nv12MinUvStride(view.width));
    } else {
        if (sy <= 0) sy = view.width * 4;
    }

    if (!internal::NativeVideoFrame_ConvertToI420(static_cast<int>(view.format),
                                                  view.width,
                                                  view.height,
                                                  view.plane_y,
                                                  sy,
                                                  view.plane_u,
                                                  su,
                                                  view.plane_v,
                                                  sv,
                                                  buf->MutablePlaneY(),
                                                  buf->stride_y(),
                                                  buf->MutablePlaneU(),
                                                  buf->stride_u(),
                                                  buf->MutablePlaneV(),
                                                  buf->stride_v())) {
        return nullptr;
    }
    return buf;
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::FromCvPixelBuffer(
    void* cv_pixel_buffer) {
    int w = 0, h = 0, fmt = 0;
    void* retained = nullptr;
    if (!internal::NativeVideoBuffer_InspectCvPixelBuffer(
            cv_pixel_buffer, &w, &h, &fmt, &retained) ||
        !retained || !ValidI420Dims(w, h)) {
        if (retained) {
            internal::NativeVideoBuffer_ReleaseCvPixelBuffer(retained);
        }
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->width = w;
    impl->height = h;
    impl->format = static_cast<PixelFormat>(fmt);
    impl->native_type = NativeBufferType::CvPixelBuffer;
    impl->native_handle = retained;
    impl->native_release_fn = [](void* handle, void*) {
        internal::NativeVideoBuffer_ReleaseCvPixelBuffer(handle);
    };
    return std::make_shared<VideoFrameBuffer>(std::move(impl));
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::FromD3D11Texture2D(
    void* d3d11_texture2d, void* d3d11_device) {
    int w = 0, h = 0, fmt = 0;
    void* retained_tex = nullptr;
    void* retained_dev = nullptr;
    if (!internal::NativeVideoBuffer_InspectD3D11Texture(
            d3d11_texture2d, d3d11_device, &w, &h, &fmt, &retained_tex, &retained_dev) ||
        !retained_tex || !ValidI420Dims(w, h)) {
        if (retained_tex || retained_dev) {
            internal::NativeVideoBuffer_ReleaseD3D11Texture(retained_tex, retained_dev);
        }
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->width = w;
    impl->height = h;
    impl->format = static_cast<PixelFormat>(fmt);
    impl->native_type = NativeBufferType::D3D11Texture2D;
    impl->native_handle = retained_tex;
    impl->native_aux_handle = retained_dev;
    impl->native_release_ctx = retained_dev;
    impl->native_release_fn = [](void* tex, void* dev) {
        internal::NativeVideoBuffer_ReleaseD3D11Texture(tex, dev);
    };
    return std::make_shared<VideoFrameBuffer>(std::move(impl));
}

std::shared_ptr<VideoFrameBuffer> VideoFrameBuffer::WrapNativeHandle(
    NativeBufferType type,
    int width,
    int height,
    PixelFormat format,
    void* native_handle,
    void (*release_fn)(void* handle, void* ctx),
    void* release_ctx,
    void* aux_handle) {
    if (type == NativeBufferType::None || !native_handle || !ValidI420Dims(width, height)) {
        if (release_fn && native_handle) {
            release_fn(native_handle, release_ctx);
        }
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->width = width;
    impl->height = height;
    impl->format = format;
    impl->native_type = type;
    impl->native_handle = native_handle;
    impl->native_aux_handle = aux_handle;
    impl->native_release_fn = release_fn;
    impl->native_release_ctx = release_ctx;
    return std::make_shared<VideoFrameBuffer>(std::move(impl));
}

int VideoFrameBuffer::width() const noexcept { return impl_ ? impl_->width : 0; }
int VideoFrameBuffer::height() const noexcept { return impl_ ? impl_->height : 0; }
PixelFormat VideoFrameBuffer::format() const noexcept { return impl_ ? impl_->format : PixelFormat::I420; }
int VideoFrameBuffer::stride_y() const noexcept { return impl_ ? impl_->stride_y : 0; }
int VideoFrameBuffer::stride_u() const noexcept { return impl_ ? impl_->stride_u : 0; }
int VideoFrameBuffer::stride_v() const noexcept { return impl_ ? impl_->stride_v : 0; }
size_t VideoFrameBuffer::DataSize() const noexcept { return impl_ ? impl_->data.size() : 0; }
NativeBufferType VideoFrameBuffer::native_type() const noexcept { return impl_ ? impl_->native_type : NativeBufferType::None; }
void* VideoFrameBuffer::native_handle() const noexcept { return impl_ ? impl_->native_handle : nullptr; }
void* VideoFrameBuffer::native_aux_handle() const noexcept { return impl_ ? impl_->native_aux_handle : nullptr; }

void* VideoFrameBuffer::PinForBridge(const std::shared_ptr<const VideoFrameBuffer>& self) const {
    if (!impl_ || !self || self.get() != this) return nullptr;
    std::lock_guard<std::mutex> lock(impl_->pin_mutex);
    if (impl_->pin_count++ == 0) {
        impl_->self_pin = self;
    }
    return const_cast<void*>(static_cast<const void*>(this));
}

void VideoFrameBuffer::UnpinFromBridge(void* pinned) noexcept {
    if (!pinned) return;
    auto* buf = static_cast<const VideoFrameBuffer*>(pinned);
    if (!buf->impl_) return;
    std::shared_ptr<const VideoFrameBuffer> drop;
    {
        std::lock_guard<std::mutex> lock(buf->impl_->pin_mutex);
        if (buf->impl_->pin_count > 0 && --buf->impl_->pin_count == 0) {
            drop = std::move(buf->impl_->self_pin);
        }
    }
}

bool VideoFrameBuffer::IsValid() const noexcept {
    if (!impl_ || !ValidI420Dims(impl_->width, impl_->height)) {
        return false;
    }
    if (!impl_->data.empty()) {
        return true;
    }
    return impl_->native_type != NativeBufferType::None && impl_->native_handle != nullptr;
}

const uint8_t* VideoFrameBuffer::PlaneY() const noexcept {
    return (IsValid() && !impl_->data.empty()) ? impl_->data.data() + impl_->y_offset : nullptr;
}
uint8_t* VideoFrameBuffer::MutablePlaneY() noexcept {
    return (IsValid() && !impl_->data.empty()) ? impl_->data.data() + impl_->y_offset : nullptr;
}
const uint8_t* VideoFrameBuffer::PlaneU() const noexcept {
    return (IsValid() && !impl_->data.empty() &&
            (impl_->format == PixelFormat::I420 || impl_->format == PixelFormat::NV12))
               ? impl_->data.data() + impl_->u_offset
               : nullptr;
}
uint8_t* VideoFrameBuffer::MutablePlaneU() noexcept {
    return (IsValid() && !impl_->data.empty() &&
            (impl_->format == PixelFormat::I420 || impl_->format == PixelFormat::NV12))
               ? impl_->data.data() + impl_->u_offset
               : nullptr;
}
const uint8_t* VideoFrameBuffer::PlaneV() const noexcept {
    return (IsValid() && !impl_->data.empty() && impl_->format == PixelFormat::I420)
               ? impl_->data.data() + impl_->v_offset
               : nullptr;
}
uint8_t* VideoFrameBuffer::MutablePlaneV() noexcept {
    return (IsValid() && !impl_->data.empty() && impl_->format == PixelFormat::I420)
               ? impl_->data.data() + impl_->v_offset
               : nullptr;
}

VideoFrameView VideoFrameBuffer::View(int64_t timestamp_us,
                                      VideoRotation rotation) const noexcept {
    VideoFrameView view;
    if (!IsValid() || impl_->data.empty()) return view;
    view.width = impl_->width;
    view.height = impl_->height;
    view.format = impl_->format;
    view.rotation = rotation;
    view.timestamp_us = timestamp_us;
    view.plane_y = PlaneY();
    view.plane_u = PlaneU();
    view.plane_v = PlaneV();
    view.stride_y = impl_->stride_y;
    view.stride_u = impl_->stride_u;
    view.stride_v = impl_->stride_v;
    view.data_size = impl_->data.size();
    return view;
}

VideoFrameBufferPool::VideoFrameBufferPool(size_t max_cached_buffers)
    : impl_(std::make_shared<Impl>(max_cached_buffers)) {}

VideoFrameBufferPool::~VideoFrameBufferPool() = default;

std::shared_ptr<VideoFrameBuffer> VideoFrameBufferPool::Acquire(
    PixelFormat format, int width, int height) {
    int sy = 0, su = 0, sv = 0;
    size_t total = 0;
    if (!ComputeBufferSpec(format, width, height, sy, su, sv, total)) {
        return nullptr;
    }
    auto impl = std::make_unique<VideoFrameBuffer::Impl>();
    impl->width = width;
    impl->height = height;
    impl->format = format;
    impl->stride_y = sy;
    impl->stride_u = su;
    impl->stride_v = sv;
    impl->data = impl_ ? impl_->Take(total) : std::vector<uint8_t>(total);
    if (format == PixelFormat::I420) {
        impl->u_offset = static_cast<size_t>(sy) * static_cast<size_t>(height);
        impl->v_offset = impl->u_offset + static_cast<size_t>(su) * I420ChromaHeight(height);
    } else if (format == PixelFormat::NV12) {
        impl->u_offset = static_cast<size_t>(sy) * static_cast<size_t>(height);
    }

    std::weak_ptr<Impl> weak_pool = impl_;
    return std::shared_ptr<VideoFrameBuffer>(
        new VideoFrameBuffer(std::move(impl)),
        [weak_pool](VideoFrameBuffer* raw) {
            if (raw) {
                if (auto pool = weak_pool.lock()) {
                    if (raw->impl_) {
                        pool->Recycle(std::move(raw->impl_->data));
                    }
                }
                delete raw;
            }
        });
}

void VideoFrameBufferPool::Clear() {
    if (impl_) impl_->Clear();
}

}  // namespace rocc::webrtc
