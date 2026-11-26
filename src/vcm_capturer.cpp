#include "vcm_capturer.h"
#include "rtc_base/logging.h"

#include <iostream>

namespace webrtc_demo {

VcmCapturer::VcmCapturer()
    : webrtc::VideoTrackSource(/*remote=*/false) {}

VcmCapturer::~VcmCapturer() {
    StopCapture();
    if (vcm_) {
        vcm_->DeRegisterCaptureDataCallback();
        vcm_ = nullptr;
    }
}

rtc::scoped_refptr<VcmCapturer> VcmCapturer::Create(
    size_t width,
    size_t height,
    size_t target_fps,
    size_t capture_device_index) {
    
    // Allocate reference-counted instance
    rtc::scoped_refptr<VcmCapturer> capturer(new rtc::RefCountedObject<VcmCapturer>());
    if (!capturer->Init(width, height, target_fps, capture_device_index)) {
        RTC_LOG(LS_WARNING) << "Failed to initialize VcmCapturer on index " << capture_device_index;
        return nullptr;
    }
    return capturer;
}

bool VcmCapturer::Init(
    size_t width,
    size_t height,
    size_t target_fps,
    size_t capture_device_index) {

    // 1. Enumerate Windows webcam devices using WebRTC's factory
    std::unique_ptr<webrtc::VideoCaptureModule::DeviceInfo> info(
        webrtc::VideoCaptureFactory::CreateDeviceInfo());

    if (!info) {
        RTC_LOG(LS_ERROR) << "DirectShow / MediaFoundation device info creation failed";
        return false;
    }

    uint32_t num_devices = info->NumberOfDevices();
    if (num_devices == 0) {
        RTC_LOG(LS_WARNING) << "No video capture devices (webcams) found on system.";
        return false;
    }

    if (capture_device_index >= num_devices) {
        RTC_LOG(LS_WARNING) << "Requested camera index " << capture_device_index 
                            << " exceeds available count (" << num_devices << "). Falling back to 0.";
        capture_device_index = 0;
    }

    char device_name[256] = {0};
    char unique_id[256] = {0};
    if (info->GetDeviceName(static_cast<uint32_t>(capture_device_index),
                            device_name, sizeof(device_name),
                            unique_id, sizeof(unique_id)) != 0) {
        RTC_LOG(LS_ERROR) << "Failed to query device name for index " << capture_device_index;
        return false;
    }

    RTC_LOG(LS_INFO) << "Binding to Webcam: " << device_name << " (ID: " << unique_id << ")";

    // 2. Create the platform VideoCaptureModule
    vcm_ = webrtc::VideoCaptureFactory::Create(unique_id);
    if (!vcm_) {
        RTC_LOG(LS_ERROR) << "Failed to create VideoCaptureModule for: " << unique_id;
        return false;
    }

    // 3. Register ourselves as the frame sink
    vcm_->RegisterCaptureDataCallback(this);

    // 4. Configure capability (resolution and framerate)
    capability_.width = static_cast<int32_t>(width);
    capability_.height = static_cast<int32_t>(height);
    capability_.maxFPS = static_cast<int32_t>(target_fps);
    capability_.videoType = webrtc::VideoType::kI420;

    return StartCapture();
}

bool VcmCapturer::StartCapture() {
    if (!vcm_) {
        return false;
    }

    if (vcm_->CaptureStarted()) {
        return true;
    }

    int32_t result = vcm_->StartCapture(capability_);
    if (result != 0) {
        RTC_LOG(LS_ERROR) << "StartCapture failed with error code: " << result;
        return false;
    }

    RTC_LOG(LS_INFO) << "Webcam capture started successfully [" 
                     << capability_.width << "x" << capability_.height 
                     << " @ " << capability_.maxFPS << "fps]";
    return true;
}

void VcmCapturer::StopCapture() {
    if (vcm_ && vcm_->CaptureStarted()) {
        vcm_->StopCapture();
        RTC_LOG(LS_INFO) << "Webcam capture stopped.";
    }
}

void VcmCapturer::OnFrame(const webrtc::VideoFrame& frame) {
    // Deliver captured frame into the WebRTC pipeline via the broadcaster.
    // This broadcasts to any encoders/transceivers attached to this track as well as local sinks.
    broadcaster_.OnFrame(frame);
}

} // namespace webrtc_demo
