#include "platform/macos/mac_codec_factory.h"

#import <Foundation/Foundation.h>
#import "sdk/objc/components/video_codec/RTCDefaultVideoDecoderFactory.h"
#import "sdk/objc/components/video_codec/RTCDefaultVideoEncoderFactory.h"
#include "sdk/objc/native/api/video_decoder_factory.h"
#include "sdk/objc/native/api/video_encoder_factory.h"

namespace {

int RoccCodecRank(RTC_OBJC_TYPE(RTCVideoCodecInfo) * info) {
    NSString* upper = [info.name uppercaseString];
    if ([upper isEqualToString:@"RTX"] || [upper isEqualToString:@"RED"] ||
        [upper isEqualToString:@"ULPFEC"] || [upper isEqualToString:@"FLEXFEC-03"]) {
        return 100;
    }
    if ([upper isEqualToString:@"H264"]) {
        NSString* plid = info.parameters[@"profile-level-id"];
        if (plid != nil) {
            NSString* lowerPlid = [plid lowercaseString];
            if ([lowerPlid hasPrefix:@"640c"] || [lowerPlid hasPrefix:@"6400"]) return 0;
            if ([lowerPlid hasPrefix:@"42e0"]) return 1;
        }
        return 2;
    }
    if ([upper isEqualToString:@"H265"] || [upper isEqualToString:@"HEVC"]) return 3;
    if ([upper isEqualToString:@"VP9"]) return 4;
    if ([upper isEqualToString:@"VP8"]) return 5;
    if ([upper isEqualToString:@"AV1"]) return 6;
    return 10;
}

NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *SortCodecsForHw(
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *codecs) {
    return [codecs sortedArrayWithOptions:NSSortStable
                          usingComparator:^NSComparisonResult(
                              RTC_OBJC_TYPE(RTCVideoCodecInfo) * a,
                              RTC_OBJC_TYPE(RTCVideoCodecInfo) * b) {
                              const int ra = RoccCodecRank(a);
                              const int rb = RoccCodecRank(b);
                              if (ra < rb) return NSOrderedAscending;
                              if (ra > rb) return NSOrderedDescending;
                              return NSOrderedSame;
                          }];
}

}  // namespace

@interface RoccMacHwEncoderFactory : NSObject <RTC_OBJC_TYPE(RTCVideoEncoderFactory)>
- (instancetype)initWithInner:(id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)>)inner
                preferHwCodec:(BOOL)preferHwCodec;
@end

@implementation RoccMacHwEncoderFactory {
    id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)> _inner;
    BOOL _preferHwCodec;
}

- (instancetype)initWithInner:(id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)>)inner
                preferHwCodec:(BOOL)preferHwCodec {
    if (self = [super init]) {
        _inner = inner;
        _preferHwCodec = preferHwCodec;
    }
    return self;
}

- (nullable id<RTC_OBJC_TYPE(RTCVideoEncoder)>)createEncoder:
    (RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info {
    // RTCDefaultVideoEncoderFactory advertises H.264 at level 3.1 (e.g. 42e01f / 640c1f),
    // which causes VideoToolbox to fail with kVTParameterErr (-12902) above 720p@30fps
    // and silently fall back to software VP9. Upgrade the encoder's profile-level-id
    // level byte to 5.2 (0x34) when instantiating VideoToolbox so 1080p/1440p@60fps work.
    if (info != nil && [[info.name uppercaseString] isEqualToString:@"H264"]) {
        NSString* plid = info.parameters[@"profile-level-id"];
        if (plid != nil && plid.length == 6) {
            unsigned int levelByte = 0;
            NSScanner* scanner = [NSScanner scannerWithString:[plid substringFromIndex:4]];
            if ([scanner scanHexInt:&levelByte] && levelByte < 0x34) {
                NSMutableDictionary<NSString*, NSString*>* upgradedParams =
                    [NSMutableDictionary dictionaryWithDictionary:(info.parameters != nil ? info.parameters : @{})];
                upgradedParams[@"profile-level-id"] =
                    [[plid substringToIndex:4] stringByAppendingString:@"34"];
                RTC_OBJC_TYPE(RTCVideoCodecInfo)* upgradedInfo =
                    [[RTC_OBJC_TYPE(RTCVideoCodecInfo) alloc] initWithName:info.name
                                                                parameters:upgradedParams];
                id<RTC_OBJC_TYPE(RTCVideoEncoder)> enc = [_inner createEncoder:upgradedInfo];
                if (enc != nil) {
                    return enc;
                }
            }
        }
    }
    return [_inner createEncoder:info];
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)supportedCodecs {
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *codecs = [_inner supportedCodecs];
    return _preferHwCodec ? SortCodecsForHw(codecs) : codecs;
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)implementations {
    if ([_inner respondsToSelector:@selector(implementations)]) {
        NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *impls = [_inner implementations];
        return _preferHwCodec ? SortCodecsForHw(impls) : impls;
    }
    return [self supportedCodecs];
}

- (nullable id<RTC_OBJC_TYPE(RTCVideoEncoderSelector)>)encoderSelector {
    if ([_inner respondsToSelector:@selector(encoderSelector)]) {
        return [_inner encoderSelector];
    }
    return nil;
}

- (RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) *)
    queryCodecSupport:(RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info
      scalabilityMode:(nullable NSString *)scalabilityMode {
    if ([_inner respondsToSelector:@selector(queryCodecSupport:scalabilityMode:)]) {
        return [_inner queryCodecSupport:info scalabilityMode:scalabilityMode];
    }
    return [[RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) alloc] initWithSupported:true
                                                                 isPowerEfficient:false];
}

@end

namespace rocc::webrtc::internal {

std::unique_ptr<::webrtc::VideoEncoderFactory> CreateMacVideoEncoderFactory(
    bool prefer_hw_codecs) {
    RTCDefaultVideoEncoderFactory* base = [[RTCDefaultVideoEncoderFactory alloc] init];
    RoccMacHwEncoderFactory* wrapped =
        [[RoccMacHwEncoderFactory alloc] initWithInner:base
                                         preferHwCodec:(prefer_hw_codecs ? YES : NO)];
    return ::webrtc::ObjCToNativeVideoEncoderFactory(wrapped);
}

std::unique_ptr<::webrtc::VideoDecoderFactory> CreateMacVideoDecoderFactory() {
    return ::webrtc::ObjCToNativeVideoDecoderFactory([[RTCDefaultVideoDecoderFactory alloc] init]);
}

}  // namespace rocc::webrtc::internal
