#pragma once

#if defined(__APPLE__) && ENABLE_MAC_UI

#include "video_renderer.h"

#include <memory>
#include <string>

namespace webrtc_demo {

// Native macOS AppKit preview window displaying local capture (left) and remote
// decoded peer video (right) when running without --headless.
class MacVideoWindow {
public:
    MacVideoWindow(int width = 1280, int height = 560);
    ~MacVideoWindow();

    MacVideoWindow(const MacVideoWindow&) = delete;
    MacVideoWindow& operator=(const MacVideoWindow&) = delete;

    bool Create(const std::string& title);
    void AttachLocalRenderer(std::shared_ptr<VideoRenderer> local_renderer);
    void AttachRemoteRenderer(std::shared_ptr<VideoRenderer> remote_renderer);

    // Pumps Cocoa events and refreshes dirty video panels. Returns false when closed.
    bool PollEventsAndRender();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace webrtc_demo

#endif
