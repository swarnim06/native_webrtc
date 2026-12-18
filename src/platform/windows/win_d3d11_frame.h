#pragma once

#ifdef _WIN32

#include "api/video/video_frame_buffer.h"

#include <d3d11.h>

namespace rocc::webrtc::internal {

// Internal interface implemented by WinD3D11VideoFrameBuffer (Type::kNative) so
// WinMfVideoEncoder can consume ID3D11Texture2D handles directly without CPU readback.
class WinD3D11NativeFrameBuffer : public ::webrtc::VideoFrameBuffer {
public:
    virtual ID3D11Texture2D* D3D11Texture() const noexcept = 0;
    virtual ID3D11Device* D3D11Device() const noexcept = 0;
    virtual UINT D3D11SubresourceIndex() const noexcept { return 0; }
    virtual int CropX() const noexcept = 0;
    virtual int CropY() const noexcept = 0;
    virtual int CropWidth() const noexcept = 0;
    virtual int CropHeight() const noexcept = 0;
    virtual bool IsD3D11Marker() const noexcept { return true; }
};

}  // namespace rocc::webrtc::internal

#endif  // _WIN32
