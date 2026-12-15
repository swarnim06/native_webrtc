#if ENABLE_WIN32_UI

#include "win32_window.h"
#include <cstring>
#include <iostream>

namespace webrtc_demo {

namespace {
constexpr const wchar_t* WINDOW_CLASS_NAME = L"NativeWebRtcWindowClass";
constexpr UINT WM_NEW_FRAME = WM_USER + 101;
}

Win32Window::Win32Window(HINSTANCE instance, int width, int height)
    : hinstance_(instance), width_(width), height_(height) {}

Win32Window::~Win32Window() {
    if (auto local = local_panel_.renderer.lock()) {
        local->SetFrameCallback(nullptr);
    }
    if (auto remote = remote_panel_.renderer.lock()) {
        remote->SetFrameCallback(nullptr);
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    UnregisterClassW(WINDOW_CLASS_NAME, hinstance_);
}

bool Win32Window::Create(const std::wstring& title) {
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = Win32Window::WndProcSetup;
    wc.hInstance = hinstance_;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = WINDOW_CLASS_NAME;

    if (!RegisterClassExW(&wc)) {
        std::cerr << "[Win32Window] Failed to register window class." << std::endl;
        return false;
    }

    RECT rc = {0, 0, width_, height_};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    hwnd_ = CreateWindowExW(
        0,
        WINDOW_CLASS_NAME,
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left,
        rc.bottom - rc.top,
        nullptr, nullptr,
        hinstance_,
        this
    );

    if (!hwnd_) {
        std::cerr << "[Win32Window] Failed to create native window." << std::endl;
        return false;
    }

    return true;
}

void Win32Window::Show(int cmd_show) {
    if (hwnd_) {
        ShowWindow(hwnd_, cmd_show);
        UpdateWindow(hwnd_);
    }
}

int Win32Window::RunMessageLoop() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void Win32Window::AttachLocalRenderer(std::shared_ptr<VideoRenderer> local_renderer) {
    if (!local_renderer) return;
    local_panel_.renderer = local_renderer;

    local_renderer->SetFrameCallback([this](const uint8_t* argb, int w, int h, size_t stride) {
        if (!argb || w <= 0 || h <= 0) return;
        {
            std::lock_guard<std::mutex> lock(local_panel_.mutex);
            local_panel_.width = w;
            local_panel_.height = h;
            const size_t row_bytes = static_cast<size_t>(w) * 4;
            const size_t size = row_bytes * static_cast<size_t>(h);
            if (local_panel_.buffer.size() != size) {
                local_panel_.buffer.resize(size);
            }
            if (stride == row_bytes) {
                std::memcpy(local_panel_.buffer.data(), argb, size);
            } else {
                for (int r = 0; r < h; ++r) {
                    std::memcpy(local_panel_.buffer.data() + static_cast<size_t>(r) * row_bytes,
                                argb + static_cast<size_t>(r) * stride,
                                row_bytes);
                }
            }

            // Configure top-down DIB header (negative biHeight indicates top-down ARGB)
            BITMAPINFOHEADER& bih = local_panel_.bmi.bmiHeader;
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = w;
            bih.biHeight = -h; // Top-down
            bih.biPlanes = 1;
            bih.biBitCount = 32;
            bih.biCompression = BI_RGB;
        }

        if (hwnd_) {
            PostMessageW(hwnd_, WM_NEW_FRAME, 0, 0);
        }
    });
}

void Win32Window::AttachRemoteRenderer(std::shared_ptr<VideoRenderer> remote_renderer) {
    if (!remote_renderer) return;
    remote_panel_.renderer = remote_renderer;

    remote_renderer->SetFrameCallback([this](const uint8_t* argb, int w, int h, size_t stride) {
        if (!argb || w <= 0 || h <= 0) return;
        {
            std::lock_guard<std::mutex> lock(remote_panel_.mutex);
            remote_panel_.width = w;
            remote_panel_.height = h;
            const size_t row_bytes = static_cast<size_t>(w) * 4;
            const size_t size = row_bytes * static_cast<size_t>(h);
            if (remote_panel_.buffer.size() != size) {
                remote_panel_.buffer.resize(size);
            }
            if (stride == row_bytes) {
                std::memcpy(remote_panel_.buffer.data(), argb, size);
            } else {
                for (int r = 0; r < h; ++r) {
                    std::memcpy(remote_panel_.buffer.data() + static_cast<size_t>(r) * row_bytes,
                                argb + static_cast<size_t>(r) * stride,
                                row_bytes);
                }
            }

            BITMAPINFOHEADER& bih = remote_panel_.bmi.bmiHeader;
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = w;
            bih.biHeight = -h; // Top-down
            bih.biPlanes = 1;
            bih.biBitCount = 32;
            bih.biCompression = BI_RGB;
        }

        if (hwnd_) {
            PostMessageW(hwnd_, WM_NEW_FRAME, 0, 0);
        }
    });
}

LRESULT CALLBACK Win32Window::WndProcSetup(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        auto cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        auto window = reinterpret_cast<Win32Window*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window));
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(Win32Window::WndProcThunk));
        return window->HandleMessage(hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK Win32Window::WndProcThunk(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto window = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (window) {
        return window->HandleMessage(hwnd, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT Win32Window::HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_NEW_FRAME: {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_PAINT: {
            OnPaint(hwnd);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1; // Handled in OnPaint double buffering to eliminate flicker

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void Win32Window::OnPaint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT client_rect;
    GetClientRect(hwnd, &client_rect);
    int total_width = client_rect.right - client_rect.left;
    int total_height = client_rect.bottom - client_rect.top;
    int half_width = total_width / 2;

    // Double buffering using Memory DC
    HDC mem_dc = CreateCompatibleDC(hdc);
    HBITMAP mem_bitmap = CreateCompatibleBitmap(hdc, total_width, total_height);
    HBITMAP old_bitmap = (HBITMAP)SelectObject(mem_dc, mem_bitmap);

    // Clear background with dark aesthetic
    HBRUSH bg_brush = CreateSolidBrush(RGB(20, 24, 30));
    FillRect(mem_dc, &client_rect, bg_brush);
    DeleteObject(bg_brush);

    // Set text styling
    SetBkMode(mem_dc, TRANSPARENT);
    SetTextColor(mem_dc, RGB(220, 220, 220));

    // 1. Draw Local Video Feed (Left Side)
    {
        std::lock_guard<std::mutex> lock(local_panel_.mutex);
        if (!local_panel_.buffer.empty() && local_panel_.width > 0 && local_panel_.height > 0) {
            SetStretchBltMode(mem_dc, HALFTONE);
            StretchDIBits(
                mem_dc,
                0, 30, half_width, total_height - 30,
                0, 0, local_panel_.width, local_panel_.height,
                local_panel_.buffer.data(),
                &local_panel_.bmi,
                DIB_RGB_COLORS,
                SRCCOPY
            );
        } else {
            RECT local_placeholder = {0, 30, half_width, total_height};
            DrawTextW(mem_dc, L"Waiting for local webcam feed...", -1, &local_placeholder, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
    RECT title_left = {10, 5, half_width, 25};
    DrawTextW(mem_dc, L"[Local Preview] Windows Webcam", -1, &title_left, DT_LEFT | DT_SINGLELINE);

    // Divider line
    HPEN pen = CreatePen(PS_SOLID, 2, RGB(50, 60, 75));
    HPEN old_pen = (HPEN)SelectObject(mem_dc, pen);
    MoveToEx(mem_dc, half_width, 0, nullptr);
    LineTo(mem_dc, half_width, total_height);

    // 2. Draw Remote Video Feed (Right Side)
    {
        std::lock_guard<std::mutex> lock(remote_panel_.mutex);
        if (!remote_panel_.buffer.empty() && remote_panel_.width > 0 && remote_panel_.height > 0) {
            SetStretchBltMode(mem_dc, HALFTONE);
            StretchDIBits(
                mem_dc,
                half_width + 1, 30, half_width, total_height - 30,
                0, 0, remote_panel_.width, remote_panel_.height,
                remote_panel_.buffer.data(),
                &remote_panel_.bmi,
                DIB_RGB_COLORS,
                SRCCOPY
            );
        } else {
            RECT remote_placeholder = {half_width, 30, total_width, total_height};
            DrawTextW(mem_dc, L"Waiting for remote browser stream...", -1, &remote_placeholder, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
    RECT title_right = {half_width + 10, 5, total_width, 25};
    DrawTextW(mem_dc, L"[Remote Stream] Web Browser", -1, &title_right, DT_LEFT | DT_SINGLELINE);

    // Blit to screen
    BitBlt(hdc, 0, 0, total_width, total_height, mem_dc, 0, 0, SRCCOPY);

    // Cleanup GDI handles
    SelectObject(mem_dc, old_pen);
    DeleteObject(pen);
    SelectObject(mem_dc, old_bitmap);
    DeleteObject(mem_bitmap);
    DeleteDC(mem_dc);

    EndPaint(hwnd, &ps);
}

} // namespace webrtc_demo

#endif // ENABLE_WIN32_UI
