#pragma once

// WebRTC cross-version and cross-platform compatibility layer
#include "api/scoped_refptr.h"
#include "api/video/video_sink_interface.h"
#include "api/video/video_source_interface.h"
#include "api/video/video_frame.h"
#include "api/ref_count.h"
#include "rtc_base/ref_counted_object.h"
#include "api/media_stream_interface.h"
#include "rtc_base/thread.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/copy_on_write_buffer.h"

#if __has_include("api/video/video_broadcaster.h")
#include "api/video/video_broadcaster.h"
#elif __has_include("media/base/video_broadcaster.h")
#include "media/base/video_broadcaster.h"
#endif

#if __has_include("api/audio_options.h")
#include "api/audio_options.h"
#endif

// Forward or alias legacy `rtc::` symbols to modern `webrtc::` namespace
namespace rtc {
    using ::webrtc::scoped_refptr;
    using ::webrtc::RefCountedObject;
    using ::webrtc::RefCountInterface;
    using ::webrtc::VideoSinkInterface;
    using ::webrtc::VideoSourceInterface;
    using ::webrtc::VideoSinkWants;
    using ::webrtc::VideoBroadcaster;
    using ::webrtc::Thread;
    using ::webrtc::CleanupSSL;
    using ::webrtc::InitializeSSL;
    using ::webrtc::make_ref_counted;
    using ::webrtc::CopyOnWriteBuffer;
}

namespace cricket {
    using ::webrtc::AudioOptions;
}
