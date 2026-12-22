#pragma once

/**
 * @file video_frame.h
 * @brief Platform-independent raw video frame view, refcounted buffer, pool, and legacy frame value type.
 */

#include "rocc/webrtc/webrtc_export.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace rocc::webrtc {

enum class PixelFormat {
    I420 = 0,
    BGRA = 1,
    RGBA = 2,
    NV12 = 3
};

enum class VideoRotation {
    Rotation0 = 0,
    Rotation90 = 90,
    Rotation180 = 180,
    Rotation270 = 270
};

enum class NativeBufferType {
    None = 0,
    CvPixelBuffer = 1,
    D3D11Texture2D = 2,
    DmaBuf = 3
};

struct VideoFrame;
class VideoFrameBuffer;
class VideoFrameBufferPool;

/**
 * @brief Lightweight non-owning view describing planar or packed pixel planes.
 *
 * Callers retain ownership of the backing memory for the duration of the synchronous
 * PushFrame() or CopyFrom()/ConvertToI420() call.
 */
struct ROCC_WEBRTC_API VideoFrameView {
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::I420};
    VideoRotation rotation{VideoRotation::Rotation0};
    int64_t timestamp_us{0};
    const uint8_t* plane_y{nullptr};
    const uint8_t* plane_u{nullptr};
    const uint8_t* plane_v{nullptr};
    int stride_y{0};
    int stride_u{0};
    int stride_v{0};
    size_t data_size{0};

    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] bool CopyToBGRA(uint8_t* dst_bgra, int dst_stride_bytes) const noexcept;
    [[nodiscard]] static VideoFrameView FromFrame(const VideoFrame& frame) noexcept;
    [[nodiscard]] static VideoFrameView FromBuffer(
        const VideoFrameBuffer& buffer,
        int64_t timestamp_us = 0,
        VideoRotation rotation = VideoRotation::Rotation0) noexcept;
};

/**
 * @brief Refcounted immutable/reusable frame storage for zero-copy multi-peer fan-out.
 *
 * One VideoFrameBuffer (e.g. NV12 or I420) may be submitted via
 * VideoSource::PushFrame(shared_ptr<const VideoFrameBuffer>, ...) to multiple independent
 * Console VideoSources without duplicating pixel memory when resolution matches.
 */
class ROCC_WEBRTC_API VideoFrameBuffer {
public:
    class Impl;

    explicit VideoFrameBuffer(std::unique_ptr<Impl> impl);
    ~VideoFrameBuffer();

    VideoFrameBuffer(const VideoFrameBuffer&) = delete;
    VideoFrameBuffer& operator=(const VideoFrameBuffer&) = delete;
    VideoFrameBuffer(VideoFrameBuffer&&) = delete;
    VideoFrameBuffer& operator=(VideoFrameBuffer&&) = delete;

    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> CreateI420(int width, int height);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> CreateNV12(int width, int height);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> CreatePacked(PixelFormat format,
                                                                        int width,
                                                                        int height);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> CopyFrom(
        const VideoFrameView& view, VideoFrameBufferPool* pool = nullptr);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> ConvertToI420(
        const VideoFrameView& view, VideoFrameBufferPool* pool = nullptr);

    [[nodiscard]] int width() const noexcept;
    [[nodiscard]] int height() const noexcept;
    [[nodiscard]] PixelFormat format() const noexcept;
    [[nodiscard]] int stride_y() const noexcept;
    [[nodiscard]] int stride_u() const noexcept;
    [[nodiscard]] int stride_v() const noexcept;
    [[nodiscard]] bool IsValid() const noexcept;

    [[nodiscard]] const uint8_t* PlaneY() const noexcept;
    [[nodiscard]] uint8_t* MutablePlaneY() noexcept;
    [[nodiscard]] const uint8_t* PlaneU() const noexcept;
    [[nodiscard]] uint8_t* MutablePlaneU() noexcept;
    [[nodiscard]] const uint8_t* PlaneV() const noexcept;
    [[nodiscard]] uint8_t* MutablePlaneV() noexcept;
    [[nodiscard]] size_t DataSize() const noexcept;

    [[nodiscard]] VideoFrameView View(int64_t timestamp_us = 0,
                                      VideoRotation rotation = VideoRotation::Rotation0) const noexcept;

    // GPU-native zero-copy constructors (zero OS/D3D11/CoreVideo headers required by consumers).
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> FromCvPixelBuffer(
        void* cv_pixel_buffer);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> FromD3D11Texture2D(
        void* d3d11_texture2d, void* d3d11_device = nullptr);
    [[nodiscard]] static std::shared_ptr<VideoFrameBuffer> WrapNativeHandle(
        NativeBufferType type,
        int width,
        int height,
        PixelFormat format,
        void* native_handle,
        void (*release_fn)(void* handle, void* ctx) = nullptr,
        void* release_ctx = nullptr,
        void* aux_handle = nullptr);

    [[nodiscard]] NativeBufferType native_type() const noexcept;
    [[nodiscard]] void* native_handle() const noexcept;
    [[nodiscard]] void* native_aux_handle() const noexcept;

private:
    friend class VideoFrameBufferPool;
    friend class VideoSource;

    void* PinForBridge(const std::shared_ptr<const VideoFrameBuffer>& self) const;
    static void UnpinFromBridge(void* pinned) noexcept;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

/**
 * @brief Thread-safe pool recycling VideoFrameBuffer allocations for steady-state capture.
 */
class ROCC_WEBRTC_API VideoFrameBufferPool {
public:
    class Impl;

    explicit VideoFrameBufferPool(size_t max_cached_buffers = 8);
    ~VideoFrameBufferPool();

    VideoFrameBufferPool(const VideoFrameBufferPool&) = delete;
    VideoFrameBufferPool& operator=(const VideoFrameBufferPool&) = delete;

    [[nodiscard]] std::shared_ptr<VideoFrameBuffer> Acquire(PixelFormat format,
                                                            int width,
                                                            int height);
    void Clear();

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::shared_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

/**
 * @brief Value type holding raw pixel planes (tightly packed or custom strides) and timing metadata.
 *
 * For PixelFormat::I420, data stores contiguous Y, U, and V planes matching stride_y/u/v.
 * For PixelFormat::NV12, data stores Y plane (stride_y) followed by interleaved UV plane (stride_u).
 * For PixelFormat::BGRA / RGBA, data stores packed 4-byte-per-pixel rows of width*4 bytes (or stride_y).
 */
struct VideoFrame {
    int width{0};
    int height{0};
    PixelFormat format{PixelFormat::I420};
    VideoRotation rotation{VideoRotation::Rotation0};
    int64_t timestamp_us{0};
    int stride_y{0};
    int stride_u{0};
    int stride_v{0};
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::vector<uint8_t> data;
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    [[nodiscard]] ROCC_WEBRTC_API static VideoFrame CreateI420(int width,
                                                               int height,
                                                               int64_t timestamp_us = 0);
    [[nodiscard]] ROCC_WEBRTC_API static VideoFrame CreateNV12(int width,
                                                               int height,
                                                               int64_t timestamp_us = 0);
    [[nodiscard]] ROCC_WEBRTC_API static VideoFrame CreatePacked(PixelFormat format,
                                                                 int width,
                                                                 int height,
                                                                 int64_t timestamp_us = 0);
    ROCC_WEBRTC_API void PrepareI420(int w, int h, int64_t ts_us = 0);
    ROCC_WEBRTC_API void PrepareNV12(int w, int h, int64_t ts_us = 0);
    ROCC_WEBRTC_API void PreparePacked(PixelFormat fmt, int w, int h, int64_t ts_us = 0);

    [[nodiscard]] ROCC_WEBRTC_API bool IsValid() const noexcept;
    [[nodiscard]] ROCC_WEBRTC_API const uint8_t* PlaneY() const noexcept;
    [[nodiscard]] ROCC_WEBRTC_API uint8_t* MutablePlaneY() noexcept;
    [[nodiscard]] ROCC_WEBRTC_API const uint8_t* PlaneU() const noexcept;
    [[nodiscard]] ROCC_WEBRTC_API uint8_t* MutablePlaneU() noexcept;
    [[nodiscard]] ROCC_WEBRTC_API const uint8_t* PlaneV() const noexcept;
    [[nodiscard]] ROCC_WEBRTC_API uint8_t* MutablePlaneV() noexcept;

    /**
     * @brief Converts or copies this frame into tightly packed or strided 32-bit BGRA.
     */
    [[nodiscard]] ROCC_WEBRTC_API bool CopyToBGRA(uint8_t* dst_bgra,
                                                  int dst_stride_bytes) const noexcept;
};

}  // namespace rocc::webrtc
