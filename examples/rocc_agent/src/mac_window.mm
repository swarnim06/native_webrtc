#if defined(__APPLE__) && ENABLE_MAC_UI

#import "mac_window.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <cstdint>
#include <vector>

@interface RoccMacWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) BOOL windowClosed;
@end

@implementation RoccMacWindowDelegate
- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    self.windowClosed = YES;
}
@end

namespace webrtc_demo {
namespace {

struct PanelState {
    NSImageView* image_view{nil};
    NSTextField* title_label{nil};
    std::shared_ptr<VideoRenderer> renderer;
    std::vector<uint8_t> buffer;
    uint64_t last_sequence{0};
    bool has_frames{false};
};

NSTextField* CreateHeaderLabel(NSRect frame, NSString* text) {
    NSTextField* label = [[NSTextField alloc] initWithFrame:frame];
    [label setStringValue:text];
    [label setBezeled:NO];
    [label setDrawsBackground:NO];
    [label setEditable:NO];
    [label setSelectable:NO];
    [label setTextColor:[NSColor colorWithCalibratedRed:0.75 green:0.84 blue:0.95 alpha:1.0]];
    [label setFont:[NSFont monospacedSystemFontOfSize:12.0 weight:NSFontWeightMedium]];
    return label;
}

void UpdatePanelImage(PanelState& panel, const char* prefix) {
    if (!panel.renderer || !panel.image_view) return;

    int w = 0;
    int h = 0;
    if (!panel.renderer->GetLatestFrame(panel.buffer, w, h, &panel.last_sequence)) {
        return;
    }
    if (w <= 0 || h <= 0 || panel.buffer.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) {
        return;
    }

    NSData* pixel_data = [NSData dataWithBytes:panel.buffer.data() length:panel.buffer.size()];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixel_data);
    if (!provider) return;

    CGColorSpaceRef color_space = CGColorSpaceCreateDeviceRGB();
    const CGBitmapInfo bitmap_info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
        static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst);

    CGImageRef cg_image = CGImageCreate(
        static_cast<size_t>(w),
        static_cast<size_t>(h),
        8,
        32,
        static_cast<size_t>(w) * 4,
        color_space,
        bitmap_info,
        provider,
        nullptr,
        false,
        kCGRenderingIntentDefault);

    CGColorSpaceRelease(color_space);
    CGDataProviderRelease(provider);

    if (!cg_image) return;

    NSImage* ns_image = [[NSImage alloc] initWithCGImage:cg_image
                                                    size:NSMakeSize(w, h)];
    CGImageRelease(cg_image);
    [panel.image_view setImage:ns_image];

    if (panel.title_label && (!panel.has_frames || (panel.last_sequence % 30 == 0))) {
        panel.has_frames = true;
        [panel.title_label setStringValue:
            [NSString stringWithFormat:@"%s (%dx%d)", prefix, w, h]];
    }
}

} // namespace

struct MacVideoWindow::Impl {
    int width{1280};
    int height{560};
    NSWindow* window{nil};
    RoccMacWindowDelegate* delegate{nil};
    PanelState local_panel;
    PanelState remote_panel;
};

MacVideoWindow::MacVideoWindow(int width, int height)
    : impl_(std::make_unique<Impl>()) {
    impl_->width = width;
    impl_->height = height;
}

MacVideoWindow::~MacVideoWindow() {
    @autoreleasepool {
        if (impl_ && impl_->window) {
            [impl_->window setDelegate:nil];
            [impl_->window close];
            impl_->window = nil;
        }
    }
}

bool MacVideoWindow::Create(const std::string& title) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        const NSRect frame = NSMakeRect(0, 0, impl_->width, impl_->height);
        const NSWindowStyleMask style =
            NSWindowStyleMaskTitled |
            NSWindowStyleMaskClosable |
            NSWindowStyleMaskMiniaturizable |
            NSWindowStyleMaskResizable;

        impl_->window = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        if (!impl_->window) {
            return false;
        }

        impl_->delegate = [[RoccMacWindowDelegate alloc] init];
        [impl_->window setDelegate:impl_->delegate];
        [impl_->window setTitle:[NSString stringWithUTF8String:title.c_str()]];
        [impl_->window setBackgroundColor:
            [NSColor colorWithCalibratedRed:0.05 green:0.07 blue:0.11 alpha:1.0]];
        [impl_->window center];

        NSView* content = [impl_->window contentView];
        const CGFloat margin = 12.0;
        const CGFloat header_h = 22.0;
        const CGFloat panel_w = (impl_->width - margin * 3.0) * 0.5;
        const CGFloat panel_h = impl_->height - margin * 2.0 - header_h;

        impl_->local_panel.title_label = CreateHeaderLabel(
            NSMakeRect(margin, impl_->height - margin - header_h, panel_w, header_h),
            @"LOCAL (Native Camera / Screen) — waiting for frames...");
        [impl_->local_panel.title_label setAutoresizingMask:
            NSViewMaxXMargin | NSViewWidthSizable | NSViewMinYMargin];
        [content addSubview:impl_->local_panel.title_label];

        impl_->local_panel.image_view = [[NSImageView alloc] initWithFrame:
            NSMakeRect(margin, margin, panel_w, panel_h)];
        [impl_->local_panel.image_view setImageScaling:NSImageScaleProportionallyUpOrDown];
        [impl_->local_panel.image_view setWantsLayer:YES];
        impl_->local_panel.image_view.layer.backgroundColor =
            [NSColor colorWithCalibratedRed:0.02 green:0.03 blue:0.05 alpha:1.0].CGColor;
        [impl_->local_panel.image_view setAutoresizingMask:
            NSViewMaxXMargin | NSViewWidthSizable | NSViewHeightSizable];
        [content addSubview:impl_->local_panel.image_view];

        const CGFloat right_x = margin * 2.0 + panel_w;
        impl_->remote_panel.title_label = CreateHeaderLabel(
            NSMakeRect(right_x, impl_->height - margin - header_h, panel_w, header_h),
            @"REMOTE (Browser / Peer Video) — waiting for remote video...");
        [impl_->remote_panel.title_label setAutoresizingMask:
            NSViewMinXMargin | NSViewWidthSizable | NSViewMinYMargin];
        [content addSubview:impl_->remote_panel.title_label];

        impl_->remote_panel.image_view = [[NSImageView alloc] initWithFrame:
            NSMakeRect(right_x, margin, panel_w, panel_h)];
        [impl_->remote_panel.image_view setImageScaling:NSImageScaleProportionallyUpOrDown];
        [impl_->remote_panel.image_view setWantsLayer:YES];
        impl_->remote_panel.image_view.layer.backgroundColor =
            [NSColor colorWithCalibratedRed:0.02 green:0.03 blue:0.05 alpha:1.0].CGColor;
        [impl_->remote_panel.image_view setAutoresizingMask:
            NSViewMinXMargin | NSViewWidthSizable | NSViewHeightSizable];
        [content addSubview:impl_->remote_panel.image_view];

        [impl_->window makeKeyAndOrderFront:nil];
        [NSApp finishLaunching];
        [NSApp activateIgnoringOtherApps:YES];
        return true;
    }
}

void MacVideoWindow::AttachLocalRenderer(std::shared_ptr<VideoRenderer> local_renderer) {
    impl_->local_panel.renderer = std::move(local_renderer);
}

void MacVideoWindow::AttachRemoteRenderer(std::shared_ptr<VideoRenderer> remote_renderer) {
    impl_->remote_panel.renderer = std::move(remote_renderer);
}

bool MacVideoWindow::PollEventsAndRender() {
    @autoreleasepool {
        if (!impl_->window || (impl_->delegate && impl_->delegate.windowClosed)) {
            return false;
        }

        NSDate* wait_until = [NSDate dateWithTimeIntervalSinceNow:0.016];
        while (NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                   untilDate:wait_until
                                                      inMode:NSDefaultRunLoopMode
                                                     dequeue:YES]) {
            [NSApp sendEvent:event];
            [NSApp updateWindows];
            wait_until = [NSDate distantPast];
        }

        if (impl_->delegate && impl_->delegate.windowClosed) {
            return false;
        }

        UpdatePanelImage(impl_->local_panel, "LOCAL (Native)");
        UpdatePanelImage(impl_->remote_panel, "REMOTE (Browser / Peer)");
        return true;
    }
}

} // namespace webrtc_demo

#endif
