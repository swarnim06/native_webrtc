#pragma once

#if ENABLE_WIN32_UI

#include <windows.h>
#include <memory>
#include <vector>
#include <mutex>
#include <string>

#include "video_renderer.h"

namespace webrtc_demo {

// ============================================================================
// Win32Window
// Lightweight native Windows desktop window using pure Win32 GDI.
// Displays the local webcam feed (left panel) and remote browser feed (right panel).
//
// [HEADLESS ARCHITECTURE NOTE]:
// This entire class, along with win32_window.cpp, is completely decoupled from
// the WebRTC core logic. To run headlessly:
//  - Set CMake option ENABLE_UI=OFF
//  - Or in main.cpp, run without creating this window.
// ============================================================================
class Win32Window {
public:
    Win32Window(HINSTANCE instance, int width = 1280, int height = 540);
    ~Win32Window();

    bool Create(const std::wstring& title);
    void Show(int cmd_show);
    int RunMessageLoop();

    // Attach VideoRenderers to automatically update UI panels
    void AttachLocalRenderer(rtc::scoped_refptr<VideoRenderer> local_renderer);
    void AttachRemoteRenderer(rtc::scoped_refptr<VideoRenderer> remote_renderer);

private:
    static LRESULT CALLBACK WndProcSetup(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK WndProcThunk(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void OnPaint(HWND hwnd);

    struct VideoPanel {
        std::mutex mutex;
        std::vector<uint8_t> buffer;
        int width{0};
        int height{0};
        BITMAPINFO bmi{};
    };

    HINSTANCE hinstance_{nullptr};
    HWND hwnd_{nullptr};
    int width_;
    int height_;

    VideoPanel local_panel_;
    VideoPanel remote_panel_;
};

} // namespace webrtc_demo

#endif // ENABLE_WIN32_UI
