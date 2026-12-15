#include "capture_macos.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>

namespace webrtc_demo {
namespace {

struct MacSinkState {
    std::mutex mutex;
    ICaptureFrameSink* sink{nullptr};
    bool stopped{false};
    rocc::webrtc::VideoFrame scratch_frame;
};

int64_t NowSteadyMicros() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return us > 0 ? us : 1;
}

void DeliverCvPixelBufferToSink(CVPixelBufferRef pixel_buffer,
                                const std::shared_ptr<MacSinkState>& state) {
    if (!pixel_buffer || !state) return;

    const int width = static_cast<int>(CVPixelBufferGetWidth(pixel_buffer));
    const int height = static_cast<int>(CVPixelBufferGetHeight(pixel_buffer));
    if (width <= 0 || height <= 0) return;

    if (CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return;
    }

    const OSType fmt = CVPixelBufferGetPixelFormatType(pixel_buffer);
    const int64_t ts_us = NowSteadyMicros();
    ICaptureFrameSink* target_sink = nullptr;
    bool converted = false;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->stopped && state->sink) {
            target_sink = state->sink;
            if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
                const uint8_t* y_ptr =
                    static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
                const int y_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
                const uint8_t* uv_ptr =
                    static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
                const int uv_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
                if (y_ptr && uv_ptr) {
                    state->scratch_frame.PrepareNV12(width, height, ts_us);
                    uint8_t* dst_y = state->scratch_frame.MutablePlaneY();
                    uint8_t* dst_uv = state->scratch_frame.MutablePlaneU();
                    if (y_stride == width) {
                        std::memcpy(dst_y, y_ptr, static_cast<size_t>(width) * static_cast<size_t>(height));
                    } else {
                        for (int r = 0; r < height; ++r) {
                            std::memcpy(dst_y + r * state->scratch_frame.stride_y,
                                        y_ptr + r * y_stride,
                                        static_cast<size_t>(width));
                        }
                    }
                    const int uv_h = (height + 1) / 2;
                    const int uv_row_bytes = ((width + 1) / 2) * 2;
                    if (uv_stride == uv_row_bytes && state->scratch_frame.stride_u == uv_row_bytes) {
                        std::memcpy(dst_uv, uv_ptr, static_cast<size_t>(uv_row_bytes) * static_cast<size_t>(uv_h));
                    } else {
                        for (int r = 0; r < uv_h; ++r) {
                            std::memcpy(dst_uv + r * state->scratch_frame.stride_u,
                                        uv_ptr + r * uv_stride,
                                        static_cast<size_t>(uv_row_bytes));
                        }
                    }
                    converted = state->scratch_frame.IsValid();
                }
            } else if (fmt == kCVPixelFormatType_32BGRA) {
                const uint8_t* bgra_ptr =
                    static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
                const int bgra_stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pixel_buffer));
                if (bgra_ptr) {
                    state->scratch_frame.PreparePacked(
                        rocc::webrtc::PixelFormat::BGRA, width, height, ts_us);
                    uint8_t* dst = state->scratch_frame.MutablePlaneY();
                    const size_t row_bytes = static_cast<size_t>(width) * 4;
                    if (bgra_stride == static_cast<int>(row_bytes)) {
                        std::memcpy(dst, bgra_ptr, row_bytes * static_cast<size_t>(height));
                    } else {
                        for (int r = 0; r < height; ++r) {
                            std::memcpy(dst + r * state->scratch_frame.stride_y,
                                        bgra_ptr + r * bgra_stride,
                                        row_bytes);
                        }
                    }
                    converted = state->scratch_frame.IsValid();
                }
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);

    if (converted && target_sink) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->stopped && state->sink) {
            state->sink->OnCapturedFrame(state->scratch_frame);
        }
    }
}

bool EnsureAvMediaPermission(AVMediaType media_type, const char* label, const char* settings_pane) {
    AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:media_type];
    if (status == AVAuthorizationStatusAuthorized) {
        return true;
    }
    if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted) {
        std::cerr << "[Capture] macOS " << label << " permission denied/restricted. Enable "
                  << label << " access for your terminal/app in System Settings -> Privacy & Security -> "
                  << settings_pane << "." << std::endl;
        return false;
    }

    __block BOOL granted = NO;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [AVCaptureDevice requestAccessForMediaType:media_type completionHandler:^(BOOL ok) {
        granted = ok;
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_SEC));
    if (!granted) {
        std::cerr << "[Capture] macOS " << label << " permission not granted." << std::endl;
    }
    return granted == YES;
}

bool EnsureCameraPermission() {
    return EnsureAvMediaPermission(AVMediaTypeVideo, "Camera", "Camera");
}

} // namespace

bool EnsureMacMicrophonePermission() {
    return EnsureAvMediaPermission(AVMediaTypeAudio, "Microphone", "Microphone");
}
} // namespace webrtc_demo

// -----------------------------------------------------------------------------
// Objective-C Delegates
// -----------------------------------------------------------------------------

@interface RoccMacCameraDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
- (void)setSinkState:(std::shared_ptr<webrtc_demo::MacSinkState>)state;
@end

@implementation RoccMacCameraDelegate {
    std::shared_ptr<webrtc_demo::MacSinkState> _sinkState;
}
- (void)setSinkState:(std::shared_ptr<webrtc_demo::MacSinkState>)state {
    _sinkState = std::move(state);
}
- (void)captureOutput:(AVCaptureOutput*)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection*)connection {
    (void)output;
    (void)connection;
    std::shared_ptr<webrtc_demo::MacSinkState> state = _sinkState;
    if (!state) return;
    CVImageBufferRef imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imageBuffer) return;
    webrtc_demo::DeliverCvPixelBufferToSink(imageBuffer, state);
}
@end

API_AVAILABLE(macos(12.3))
@interface RoccMacScreenDelegate : NSObject <SCStreamOutput, SCStreamDelegate>
- (void)setSinkState:(std::shared_ptr<webrtc_demo::MacSinkState>)state;
@end

@implementation RoccMacScreenDelegate {
    std::shared_ptr<webrtc_demo::MacSinkState> _sinkState;
}
- (void)setSinkState:(std::shared_ptr<webrtc_demo::MacSinkState>)state {
    _sinkState = std::move(state);
}
- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    std::shared_ptr<webrtc_demo::MacSinkState> state = _sinkState;
    if (type != SCStreamOutputTypeScreen || !state) return;
    if (!CMSampleBufferDataIsReady(sampleBuffer)) return;

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
        if (dict) {
            CFTypeRef statusVal = CFDictionaryGetValue(dict, (__bridge const void*)SCStreamFrameInfoStatus);
            if (statusVal && CFGetTypeID(statusVal) == CFNumberGetTypeID()) {
                NSInteger statusInt = 0;
                CFNumberGetValue(static_cast<CFNumberRef>(statusVal), kCFNumberNSIntegerType, &statusInt);
                if (statusInt != SCFrameStatusComplete) {
                    return;
                }
            }
        }
    }

    CVImageBufferRef imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!imageBuffer) return;
    webrtc_demo::DeliverCvPixelBufferToSink(imageBuffer, state);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    if (error) {
        std::cerr << "[Capture] macOS ScreenCaptureKit stream stopped with error: "
                  << [[error localizedDescription] UTF8String] << std::endl;
    }
}
@end

namespace webrtc_demo {

// -----------------------------------------------------------------------------
// MacCameraCaptureBackend
// -----------------------------------------------------------------------------

struct MacCameraCaptureBackend::Impl {
    size_t device_index{0};
    std::shared_ptr<MacSinkState> sink_state;
    AVCaptureSession* session{nil};
    RoccMacCameraDelegate* delegate{nil};
    dispatch_queue_t queue{nil};
};

MacCameraCaptureBackend::MacCameraCaptureBackend(size_t device_index)
    : impl_(std::make_unique<Impl>()) {
    impl_->device_index = device_index;
}

MacCameraCaptureBackend::~MacCameraCaptureBackend() {
    Stop();
}

bool MacCameraCaptureBackend::Start(int width,
                                    int height,
                                    int fps,
                                    ICaptureFrameSink* sink) {
    Stop();
    if (!sink) return false;

    @autoreleasepool {
        if (!EnsureCameraPermission()) {
            return false;
        }

        NSMutableArray<AVCaptureDeviceType>* types = [NSMutableArray arrayWithObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
        if (@available(macOS 14.0, *)) {
            [types addObject:AVCaptureDeviceTypeExternal];
            [types addObject:AVCaptureDeviceTypeContinuityCamera];
        }
        AVCaptureDeviceDiscoverySession* discovery = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:types
                                  mediaType:AVMediaTypeVideo
                                   position:AVCaptureDevicePositionUnspecified];

        NSArray<AVCaptureDevice*>* devices = discovery.devices;
        if (devices.count == 0) {
            std::cerr << "[Capture] No macOS camera devices found." << std::endl;
            return false;
        }

        std::cout << "[Capture] Found " << devices.count << " macOS camera(s):" << std::endl;
        for (NSUInteger i = 0; i < devices.count; ++i) {
            std::cout << "  [" << i << "] " << [devices[i].localizedName UTF8String] << std::endl;
        }

        NSUInteger idx = impl_->device_index;
        if (idx >= devices.count) {
            std::cerr << "[Capture] Camera index " << impl_->device_index
                      << " out of range; using index 0." << std::endl;
            idx = 0;
        }
        AVCaptureDevice* device = devices[idx];

        NSError* inputError = nil;
        AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&inputError];
        if (!input || inputError) {
            std::cerr << "[Capture] Failed to create AVCaptureDeviceInput: "
                      << (inputError ? [[inputError localizedDescription] UTF8String] : "unknown") << std::endl;
            return false;
        }

        AVCaptureSession* session = [[AVCaptureSession alloc] init];
        [session beginConfiguration];

        if (width >= 1920 && height >= 1080 && [session canSetSessionPreset:AVCaptureSessionPreset1920x1080]) {
            session.sessionPreset = AVCaptureSessionPreset1920x1080;
        } else if (width >= 1280 && height >= 720 && [session canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
            session.sessionPreset = AVCaptureSessionPreset1280x720;
        } else if ([session canSetSessionPreset:AVCaptureSessionPresetHigh]) {
            session.sessionPreset = AVCaptureSessionPresetHigh;
        }

        if (![session canAddInput:input]) {
            [session commitConfiguration];
            std::cerr << "[Capture] Cannot add camera input to AVCaptureSession." << std::endl;
            return false;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput* output = [[AVCaptureVideoDataOutput alloc] init];
        output.alwaysDiscardsLateVideoFrames = YES;
        output.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        };

        auto sink_state = std::make_shared<MacSinkState>();
        sink_state->sink = sink;

        RoccMacCameraDelegate* delegate = [[RoccMacCameraDelegate alloc] init];
        [delegate setSinkState:sink_state];

        dispatch_queue_t queue = dispatch_queue_create("com.rocc.webrtc.mac_camera", DISPATCH_QUEUE_SERIAL);
        [output setSampleBufferDelegate:delegate queue:queue];

        if (![session canAddOutput:output]) {
            [session commitConfiguration];
            std::cerr << "[Capture] Cannot add video output to AVCaptureSession." << std::endl;
            return false;
        }
        [session addOutput:output];
        [session commitConfiguration];

        // Best-effort frame duration lock
        if (fps > 0 && [device lockForConfiguration:nil]) {
            CMTime frameDuration = CMTimeMake(1, fps);
            for (AVFrameRateRange* range in device.activeFormat.videoSupportedFrameRateRanges) {
                if (fps >= range.minFrameRate && fps <= range.maxFrameRate) {
                    device.activeVideoMinFrameDuration = frameDuration;
                    device.activeVideoMaxFrameDuration = frameDuration;
                    break;
                }
            }
            [device unlockForConfiguration];
        }

        impl_->sink_state = std::move(sink_state);
        impl_->session = session;
        impl_->delegate = delegate;
        impl_->queue = queue;

        [session startRunning];
        std::cout << "[Capture] Started macOS camera [" << idx << "] '"
                  << [device.localizedName UTF8String] << "'" << std::endl;
        return session.running == YES;
    }
}

void MacCameraCaptureBackend::Stop() {
    AVCaptureSession* session = impl_->session;
    RoccMacCameraDelegate* delegate = impl_->delegate;
    auto state = std::move(impl_->sink_state);
    if (state) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stopped = true;
        state->sink = nullptr;
    }
    if (delegate) {
        [delegate setSinkState:nullptr];
    }
    if (session) {
        if (session.running) {
            [session stopRunning];
        }
        impl_->session = nil;
    }
    impl_->delegate = nil;
    impl_->queue = nil;
}

// -----------------------------------------------------------------------------
// MacScreenCaptureBackend
// -----------------------------------------------------------------------------

struct MacScreenCaptureBackend::Impl {
    size_t display_index{0};
    std::shared_ptr<MacSinkState> sink_state;
    id stream{nil};
    id delegate{nil};
    dispatch_queue_t queue{nil};
};

MacScreenCaptureBackend::MacScreenCaptureBackend(size_t display_index)
    : impl_(std::make_unique<Impl>()) {
    impl_->display_index = display_index;
}

MacScreenCaptureBackend::~MacScreenCaptureBackend() {
    Stop();
}

bool MacScreenCaptureBackend::Start(int width,
                                    int height,
                                    int fps,
                                    ICaptureFrameSink* sink) {
    Stop();
    if (!sink) return false;

    if (@available(macOS 12.3, *)) {
        @autoreleasepool {
            if (!CGPreflightScreenCaptureAccess()) {
                CGRequestScreenCaptureAccess();
            }

            __block SCShareableContent* capturedContent = nil;
            __block NSError* contentError = nil;
            dispatch_semaphore_t contentSem = dispatch_semaphore_create(0);

            [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                      onScreenWindowsOnly:YES
                                                        completionHandler:^(SCShareableContent* content, NSError* error) {
                capturedContent = content;
                contentError = error;
                dispatch_semaphore_signal(contentSem);
            }];
            dispatch_semaphore_wait(contentSem, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC));

            if (contentError || !capturedContent || capturedContent.displays.count == 0) {
                std::cerr << "[Capture] macOS ScreenCaptureKit failed to enumerate displays"
                          << (contentError ? std::string(": ") + [[contentError localizedDescription] UTF8String] : "")
                          << ". Enable Screen Recording permission for your terminal app in System Settings -> Privacy & Security."
                          << std::endl;
                return false;
            }

            NSArray<SCDisplay*>* displays = capturedContent.displays;
            std::cout << "[Capture] Found " << displays.count << " macOS display(s):" << std::endl;
            for (NSUInteger i = 0; i < displays.count; ++i) {
                std::cout << "  [" << i << "] displayID=" << displays[i].displayID
                          << " (" << displays[i].width << "x" << displays[i].height << ")" << std::endl;
            }

            NSUInteger idx = impl_->display_index;
            if (idx >= displays.count) {
                std::cerr << "[Capture] Display index " << impl_->display_index
                          << " out of range; using index 0." << std::endl;
                idx = 0;
            }
            SCDisplay* targetDisplay = displays[idx];

            SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay excludingWindows:@[]];
            SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
            config.width = static_cast<size_t>(std::max(16, width));
            config.height = static_cast<size_t>(std::max(16, height));
            config.minimumFrameInterval = CMTimeMake(1, std::max(1, fps));
            config.pixelFormat = kCVPixelFormatType_32BGRA;
            config.showsCursor = YES;
            config.queueDepth = 4;

            auto sink_state = std::make_shared<MacSinkState>();
            sink_state->sink = sink;

            RoccMacScreenDelegate* delegate = [[RoccMacScreenDelegate alloc] init];
            [delegate setSinkState:sink_state];

            dispatch_queue_t queue = dispatch_queue_create("com.rocc.webrtc.mac_screen", DISPATCH_QUEUE_SERIAL);
            SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:delegate];

            NSError* addErr = nil;
            if (![stream addStreamOutput:delegate type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&addErr] || addErr) {
                std::cerr << "[Capture] SCStream addStreamOutput failed: "
                          << (addErr ? [[addErr localizedDescription] UTF8String] : "unknown") << std::endl;
                return false;
            }

            __block NSError* startErr = nil;
            dispatch_semaphore_t startSem = dispatch_semaphore_create(0);
            [stream startCaptureWithCompletionHandler:^(NSError* err) {
                startErr = err;
                dispatch_semaphore_signal(startSem);
            }];
            dispatch_semaphore_wait(startSem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC));

            if (startErr) {
                {
                    std::lock_guard<std::mutex> lock(sink_state->mutex);
                    sink_state->stopped = true;
                    sink_state->sink = nullptr;
                }
                [delegate setSinkState:nullptr];
                std::cerr << "[Capture] SCStream startCapture failed: "
                          << [[startErr localizedDescription] UTF8String] << std::endl;
                return false;
            }

            impl_->sink_state = std::move(sink_state);
            impl_->stream = stream;
            impl_->delegate = delegate;
            impl_->queue = queue;
            std::cout << "[Capture] Started macOS ScreenCaptureKit on display [" << idx << "] ("
                      << config.width << "x" << config.height << "@" << fps << "fps)" << std::endl;
            return true;
        }
    }

    std::cerr << "[Capture] ScreenCaptureKit requires macOS 12.3 or newer." << std::endl;
    return false;
}

void MacScreenCaptureBackend::Stop() {
    id streamObj = impl_->stream;
    id delegateObj = impl_->delegate;
    auto state = std::move(impl_->sink_state);
    if (state) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stopped = true;
        state->sink = nullptr;
    }
    if (delegateObj) {
        if (@available(macOS 12.3, *)) {
            RoccMacScreenDelegate* del = static_cast<RoccMacScreenDelegate*>(delegateObj);
            [del setSinkState:nullptr];
        }
    }
    if (streamObj) {
        if (@available(macOS 12.3, *)) {
            SCStream* stream = static_cast<SCStream*>(streamObj);
            dispatch_semaphore_t stopSem = dispatch_semaphore_create(0);
            [stream stopCaptureWithCompletionHandler:^(NSError* err) {
                (void)err;
                dispatch_semaphore_signal(stopSem);
            }];
            dispatch_semaphore_wait(stopSem, dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC));
        }
        impl_->stream = nil;
    }
    impl_->delegate = nil;
    impl_->queue = nil;
}

} // namespace webrtc_demo
