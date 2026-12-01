#include "codec_factory_macos.h"

#import <Foundation/Foundation.h>
#import "sdk/objc/base/RTCVideoCodecInfo.h"
#import "sdk/objc/components/video_codec/RTCDefaultVideoDecoderFactory.h"
#import "sdk/objc/components/video_codec/RTCDefaultVideoEncoderFactory.h"
#include "sdk/objc/native/api/video_decoder_factory.h"
#include "sdk/objc/native/api/video_encoder_factory.h"

namespace webrtc_demo {

std::unique_ptr<webrtc::VideoEncoderFactory> CreateMacVideoEncoderFactory(
    const std::string& preferred_codec) {
    RTCDefaultVideoEncoderFactory* factory = [[RTCDefaultVideoEncoderFactory alloc] init];
    if (!preferred_codec.empty()) {
        NSString* target = [NSString stringWithUTF8String:preferred_codec.c_str()];
        for (RTCVideoCodecInfo* info in [RTCDefaultVideoEncoderFactory supportedCodecs]) {
            if (target && [info.name caseInsensitiveCompare:target] == NSOrderedSame) {
                factory.preferredCodec = info;
                break;
            }
        }
    }
    return webrtc::ObjCToNativeVideoEncoderFactory(factory);
}

std::unique_ptr<webrtc::VideoDecoderFactory> CreateMacVideoDecoderFactory() {
    return webrtc::ObjCToNativeVideoDecoderFactory([[RTCDefaultVideoDecoderFactory alloc] init]);
}

} // namespace webrtc_demo
