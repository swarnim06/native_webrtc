#pragma once

/**
 * @file video_frame.h
 * @brief Platform-independent raw video frame buffer for SDK media sources and sinks.
 */

#include "rocc/webrtc/webrtc_export.h"

#include <cstdint>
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
    std::vector<uint8_t> data;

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
