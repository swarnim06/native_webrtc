#include "platform/macos/mac_codec_factory.h"
#include "adapters/libwebrtc/native_enums.h"
#include "adapters/libwebrtc/native_internal_handles.h"

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#import "sdk/objc/api/peerconnection/RTCMediaStreamTrack.h"
#import "sdk/objc/api/peerconnection/RTCPeerConnectionFactory+Native.h"
#import "sdk/objc/api/peerconnection/RTCPeerConnectionFactory+Private.h"
#import "sdk/objc/api/peerconnection/RTCRtpCapabilities.h"
#import "sdk/objc/api/peerconnection/RTCRtpCodecCapability.h"
#import "sdk/objc/api/peerconnection/RTCRtpEncodingParameters.h"
#import "sdk/objc/api/peerconnection/RTCRtpParameters.h"
#import "sdk/objc/api/peerconnection/RTCRtpSender+Private.h"
#import "sdk/objc/api/peerconnection/RTCRtpSender.h"
#import "sdk/objc/api/peerconnection/RTCRtpTransceiver+Private.h"
#import "sdk/objc/api/peerconnection/RTCRtpTransceiver.h"
#import "sdk/objc/components/video_codec/RTCDefaultVideoDecoderFactory.h"
#import "sdk/objc/components/video_codec/RTCDefaultVideoEncoderFactory.h"
#import "sdk/objc/components/video_frame_buffer/RTCCVPixelBuffer.h"
#include "sdk/objc/native/api/video_decoder_factory.h"
#include "sdk/objc/native/api/video_encoder_factory.h"
#include "sdk/objc/native/api/video_frame_buffer.h"
#include "third_party/libyuv/include/libyuv/planar_functions.h"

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

bool ParseH264LevelByte(NSString *plid, unsigned int *outLevel) {
    if (!plid || plid.length != 6 || !outLevel) return false;
    unsigned int level = 0;
    NSScanner *scanner = [NSScanner scannerWithString:[plid substringFromIndex:4]];
    if (![scanner scanHexInt:&level] || ![scanner isAtEnd]) return false;
    *outLevel = level;
    return true;
}

bool HasHardwareVideoEncoder(CMVideoCodecType codecType) {
    if (@available(macOS 10.14, *)) {
        CFArrayRef encoderList = nullptr;
        if (VTCopyVideoEncoderList(nullptr, &encoderList) != noErr || !encoderList) {
            return false;
        }
        bool found = false;
        const CFIndex count = CFArrayGetCount(encoderList);
        for (CFIndex i = 0; i < count; ++i) {
            CFDictionaryRef entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(encoderList, i));
            if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
            CFNumberRef typeNum = static_cast<CFNumberRef>(
                CFDictionaryGetValue(entry, kVTVideoEncoderList_CodecType));
            int32_t entryCodecType = 0;
            if (!typeNum || CFGetTypeID(typeNum) != CFNumberGetTypeID() ||
                !CFNumberGetValue(typeNum, kCFNumberSInt32Type, &entryCodecType) ||
                static_cast<CMVideoCodecType>(entryCodecType) != codecType) {
                continue;
            }
            CFBooleanRef isHw = static_cast<CFBooleanRef>(
                CFDictionaryGetValue(entry, kVTVideoEncoderList_IsHardwareAccelerated));
            if (isHw && CFGetTypeID(isHw) == CFBooleanGetTypeID() && CFBooleanGetValue(isHw)) {
                found = true;
                break;
            }
        }
        CFRelease(encoderList);
        return found;
    }
    return false;
}

NSString *H264VariantKey(NSString *plid, NSDictionary<NSString *, NSString *> *params) {
    NSString *packetizationMode = params[@"packetization-mode"];
    return [NSString stringWithFormat:@"%@|pm=%@",
                                      [plid lowercaseString],
                                      packetizationMode != nil ? packetizationMode : @""];
}

NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *AdvertiseSupportedH264Level52Variants(
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *codecs,
    BOOL hwSupported,
    NSMutableDictionary<NSString *, NSNumber *> *probeCache,
    BOOL (^probeBlock)(RTC_OBJC_TYPE(RTCVideoCodecInfo) *candidate)) {
    if (!probeBlock || !hwSupported) {
        return codecs;
    }

    NSMutableArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *result = [codecs mutableCopy];
    NSMutableSet<NSString *> *knownFormats = [NSMutableSet set];
    for (RTC_OBJC_TYPE(RTCVideoCodecInfo) *codec in codecs) {
        NSString *plid = [codec.parameters[@"profile-level-id"] lowercaseString];
        if ([codec.name caseInsensitiveCompare:@"H264"] == NSOrderedSame && plid.length == 6) {
            [knownFormats addObject:H264VariantKey(plid, codec.parameters)];
        }
    }

    // Advertise a higher level as a distinct local capability, rather than
    // rewriting the codec selected by SDP negotiation. Probe each exact variant
    // once through the wrapped factory; if it cannot create it, do not advertise it.
    for (RTC_OBJC_TYPE(RTCVideoCodecInfo) *codec in codecs) {
        if ([codec.name caseInsensitiveCompare:@"H264"] != NSOrderedSame) continue;
        NSString *plid = [codec.parameters[@"profile-level-id"] lowercaseString];
        unsigned int level = 0;
        if (!ParseH264LevelByte(plid, &level) || level >= 0x34) continue;

        NSString *higherPlid = [[plid substringToIndex:4] stringByAppendingString:@"34"];
        NSString *variantKey = H264VariantKey(higherPlid, codec.parameters);
        if ([knownFormats containsObject:variantKey]) continue;

        NSMutableDictionary<NSString *, NSString *> *params =
            [NSMutableDictionary dictionaryWithDictionary:(codec.parameters != nil ? codec.parameters : @{})];
        params[@"profile-level-id"] = higherPlid;
        RTC_OBJC_TYPE(RTCVideoCodecInfo) *candidate =
            [[RTC_OBJC_TYPE(RTCVideoCodecInfo) alloc] initWithName:codec.name parameters:params];
        NSNumber *cached = probeCache[variantKey];
        BOOL supported = NO;
        if (cached != nil) {
            supported = [cached boolValue];
        } else {
            supported = probeBlock(candidate);
            probeCache[variantKey] = @(supported);
        }
        if (supported) {
            [result addObject:candidate];
            [knownFormats addObject:variantKey];
        }
    }
    return result;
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
                              if ([a.name caseInsensitiveCompare:@"H264"] == NSOrderedSame &&
                                  [b.name caseInsensitiveCompare:@"H264"] == NSOrderedSame) {
                                  unsigned int la = 0;
                                  unsigned int lb = 0;
                                  const bool hasA = ParseH264LevelByte(a.parameters[@"profile-level-id"], &la);
                                  const bool hasB = ParseH264LevelByte(b.parameters[@"profile-level-id"], &lb);
                                  if (hasA && hasB && la != lb) {
                                      return (la > lb) ? NSOrderedAscending : NSOrderedDescending;
                                  }
                              }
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
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *_supportedCodecs;
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *_implementations;
}

- (instancetype)initWithInner:(id<RTC_OBJC_TYPE(RTCVideoEncoderFactory)>)inner
                preferHwCodec:(BOOL)preferHwCodec {
    if (self = [super init]) {
        _inner = inner;
        _preferHwCodec = preferHwCodec;
        NSMutableDictionary<NSString *, NSNumber *> *probeCache = [NSMutableDictionary dictionary];
        const BOOL hwH264Enc = HasHardwareVideoEncoder(kCMVideoCodecType_H264);
        BOOL (^probeEnc)(RTC_OBJC_TYPE(RTCVideoCodecInfo) *) = ^BOOL(RTC_OBJC_TYPE(RTCVideoCodecInfo) *candidate) {
            return [_inner createEncoder:candidate] != nil;
        };
        _supportedCodecs = AdvertiseSupportedH264Level52Variants(
            [_inner supportedCodecs], hwH264Enc, probeCache, probeEnc);
        if ([_inner respondsToSelector:@selector(implementations)]) {
            _implementations = AdvertiseSupportedH264Level52Variants(
                [_inner implementations], hwH264Enc, probeCache, probeEnc);
        } else {
            _implementations = _supportedCodecs;
        }
    }
    return self;
}

- (nullable id<RTC_OBJC_TYPE(RTCVideoEncoder)>)createEncoder:
    (RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info {
    // Use the exact codec format selected by WebRTC's SDP negotiation. Higher
    // H.264 levels are advertised as separate capabilities below, so no selected
    // profile-level-id is silently rewritten at encoder creation time.
    return [_inner createEncoder:info];
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)supportedCodecs {
    return _preferHwCodec ? SortCodecsForHw(_supportedCodecs) : _supportedCodecs;
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)implementations {
    return _preferHwCodec ? SortCodecsForHw(_implementations) : _implementations;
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
    NSString* upper = info ? [info.name uppercaseString] : @"";
    const BOOL isVtCodec = ([upper isEqualToString:@"H264"] ||
                            [upper isEqualToString:@"H265"] ||
                            [upper isEqualToString:@"HEVC"]);
    return [[RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport) alloc] initWithSupported:true
                                                                 isPowerEfficient:(_preferHwCodec && isVtCodec)];
}

@end

@interface RoccMacHwDecoderFactory : NSObject <RTC_OBJC_TYPE(RTCVideoDecoderFactory)>
- (instancetype)initWithInner:(id<RTC_OBJC_TYPE(RTCVideoDecoderFactory)>)inner;
@end

@implementation RoccMacHwDecoderFactory {
    id<RTC_OBJC_TYPE(RTCVideoDecoderFactory)> _inner;
    NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *_supportedCodecs;
}

- (instancetype)initWithInner:(id<RTC_OBJC_TYPE(RTCVideoDecoderFactory)>)inner {
    if (self = [super init]) {
        _inner = inner;
        NSMutableDictionary<NSString *, NSNumber *> *probeCache = [NSMutableDictionary dictionary];
        const BOOL hwH264Dec = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
        NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *expanded =
            AdvertiseSupportedH264Level52Variants(
                [_inner supportedCodecs],
                hwH264Dec,
                probeCache,
                ^BOOL(RTC_OBJC_TYPE(RTCVideoCodecInfo) *candidate) {
                    return [_inner createDecoder:candidate] != nil;
                });
        _supportedCodecs = SortCodecsForHw(expanded);
    }
    return self;
}

- (nullable id<RTC_OBJC_TYPE(RTCVideoDecoder)>)createDecoder:
    (RTC_OBJC_TYPE(RTCVideoCodecInfo) *)info {
    return [_inner createDecoder:info];
}

- (NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo) *> *)supportedCodecs {
    return _supportedCodecs;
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
    RTCDefaultVideoDecoderFactory* base = [[RTCDefaultVideoDecoderFactory alloc] init];
    RoccMacHwDecoderFactory* wrapped = [[RoccMacHwDecoderFactory alloc] initWithInner:base];
    return ::webrtc::ObjCToNativeVideoDecoderFactory(wrapped);
}

bool CreateMacPeerConnectionFactory(RoccNativeFactory* out_factory,
                                    bool enable_video,
                                    bool prefer_hw_codecs) {
    if (!out_factory) return false;
    @autoreleasepool {
        std::unique_ptr<::webrtc::VideoEncoderFactory> video_enc;
        std::unique_ptr<::webrtc::VideoDecoderFactory> video_dec;
        if (enable_video) {
            if (prefer_hw_codecs) {
                video_enc = CreateMacVideoEncoderFactory(true);
                video_dec = CreateMacVideoDecoderFactory();
            } else {
                video_enc = ::webrtc::CreateBuiltinVideoEncoderFactory();
                video_dec = ::webrtc::CreateBuiltinVideoDecoderFactory();
            }
        }
        ::webrtc::scoped_refptr<::webrtc::AudioProcessing> apm =
            out_factory->adm ? CreateSdkAudioProcessing() : nullptr;
        RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory = [[RTC_OBJC_TYPE(RTCPeerConnectionFactory) alloc]
            initWithNativeAudioEncoderFactory: ::webrtc::CreateBuiltinAudioEncoderFactory()
                    nativeAudioDecoderFactory: ::webrtc::CreateBuiltinAudioDecoderFactory()
                    nativeVideoEncoderFactory:std::move(video_enc)
                    nativeVideoDecoderFactory:std::move(video_dec)
                            audioDeviceModule:out_factory->adm.get()
                        audioProcessingModule:std::move(apm)];
        if (!objcFactory || !objcFactory.nativeFactory) {
            return false;
        }
        out_factory->factory = objcFactory.nativeFactory;
        out_factory->objc_factory = (__bridge_retained void*)objcFactory;
        out_factory->worker_thread_raw = objcFactory.networkThread;
        if (auto* net = objcFactory.networkThread) net->BlockingCall([] {});
        // M160+ no longer exposes a dedicated worker thread; ADM operations use networkThread.
        if (auto* sig = objcFactory.signalingThread) sig->BlockingCall([] {});
        return true;
    }
}

void DestroyMacPeerConnectionFactory(RoccNativeFactory* factory) {
    if (!factory) return;
    @autoreleasepool {
        RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory =
            (__bridge_transfer RTC_OBJC_TYPE(RTCPeerConnectionFactory)*)factory->objc_factory;
        factory->objc_factory = nullptr;
        if (factory->adm) {
            if (objcFactory && objcFactory.networkThread) {
                objcFactory.networkThread->BlockingCall([&] { (void)factory->adm->Terminate(); });
            } else {
                (void)factory->adm->Terminate();
            }
            factory->adm = nullptr;
        }
        if (objcFactory && objcFactory.signalingThread) {
            objcFactory.signalingThread->BlockingCall([] {});
        }
        if (objcFactory && objcFactory.networkThread) {
            objcFactory.networkThread->BlockingCall([] {});
        }
        objcFactory = nil;
    }
}

bool MacIsOnLibWebRtcThread(void* objc_factory) {
    if (!objc_factory) return false;
    RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory =
        (__bridge RTC_OBJC_TYPE(RTCPeerConnectionFactory)*)objc_factory;
    if (auto* sig = objcFactory.signalingThread; sig && sig->IsCurrent()) return true;
    if (auto* net = objcFactory.networkThread; net && net->IsCurrent()) return true;
    return false;
}

int MacSetTransceiverCodecPreferences(void* objc_factory,
                                      ::webrtc::RtpTransceiverInterface* transceiver,
                                      const char* const* codec_names,
                                      size_t count,
                                      char* err_buf,
                                      size_t err_cap) {
    if (!objc_factory || !transceiver) {
        WriteNativeErr(err_buf, err_cap, "Transceiver or factory is null");
        return static_cast<int>(NativeErrorCode::InvalidState);
    }
    if (!codec_names || count == 0) {
        WriteNativeErr(err_buf, err_cap, "Codec preference list must not be empty");
        return static_cast<int>(NativeErrorCode::InvalidArgument);
    }
    @autoreleasepool {
        auto canonicalCodec = ^NSString*(NSString* name) {
            NSString* upper = [name uppercaseString];
            return [upper isEqualToString:@"HEVC"] ? @"H265" : upper;
        };
        NSMutableArray<NSString*>* wanted = [NSMutableArray arrayWithCapacity:count];
        for (size_t i = 0; i < count; ++i) {
            if (codec_names[i] && codec_names[i][0] != '\0') {
                NSString* s = [NSString stringWithUTF8String:codec_names[i]];
                if (s.length > 0) {
                    [wanted addObject:canonicalCodec(s)];
                }
            }
        }
        if (wanted.count == 0) {
            WriteNativeErr(err_buf, err_cap, "Codec preference names must not be empty");
            return static_cast<int>(NativeErrorCode::InvalidArgument);
        }

        RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory =
            (__bridge RTC_OBJC_TYPE(RTCPeerConnectionFactory)*)objc_factory;
        NSString* kind = (transceiver->media_type() == ::webrtc::MediaType::AUDIO)
            ? kRTCMediaStreamTrackKindAudio
            : kRTCMediaStreamTrackKindVideo;
        RTC_OBJC_TYPE(RTCRtpCapabilities)* caps = [objcFactory rtpSenderCapabilitiesForKind:kind];
        NSArray<RTC_OBJC_TYPE(RTCRtpCodecCapability)*>* codecs = caps.codecs;

        auto rankCodec = ^NSUInteger(NSString* name) {
            NSString* upper = canonicalCodec(name);
            NSUInteger idx = [wanted indexOfObject:upper];
            return (idx == NSNotFound) ? wanted.count : idx;
        };

        BOOL foundAny = NO;
        for (RTC_OBJC_TYPE(RTCRtpCodecCapability)* cap in codecs) {
            if (rankCodec(cap.name) < wanted.count) {
                foundAny = YES;
                break;
            }
        }
        if (!foundAny) {
            WriteNativeErr(err_buf, err_cap, "No matching codec found in sender capabilities");
            return static_cast<int>(NativeErrorCode::InvalidArgument);
        }

        NSArray<RTC_OBJC_TYPE(RTCRtpCodecCapability)*>* sorted = [codecs
            sortedArrayWithOptions:NSSortStable
                   usingComparator:^NSComparisonResult(
                       RTC_OBJC_TYPE(RTCRtpCodecCapability)* a,
                       RTC_OBJC_TYPE(RTCRtpCodecCapability)* b) {
                       const NSUInteger ra = rankCodec(a.name);
                       const NSUInteger rb = rankCodec(b.name);
                       if (ra < rb) return NSOrderedAscending;
                       if (ra > rb) return NSOrderedDescending;
                       return NSOrderedSame;
                   }];

        RTC_OBJC_TYPE(RTCRtpTransceiver)* objcTx = [[RTC_OBJC_TYPE(RTCRtpTransceiver) alloc]
                 initWithFactory:objcFactory
            nativeRtpTransceiver: ::webrtc::scoped_refptr<::webrtc::RtpTransceiverInterface>(transceiver)];
        NSError* nsErr = nil;
        if (![objcTx setCodecPreferences:sorted error:&nsErr]) {
            WriteNativeErr(err_buf,
                           err_cap,
                           nsErr ? [[nsErr localizedDescription] UTF8String]
                                 : "RTCRtpTransceiver setCodecPreferences failed");
            return static_cast<int>(NativeErrorCode::OperationFailed);
        }
        return 0;
    }
}

int MacSetSenderEncodingConfig(void* objc_factory,
                               ::webrtc::RtpSenderInterface* sender,
                               int max_bitrate_bps,
                               int min_bitrate_bps,
                               double max_framerate,
                               double scale_resolution_down_by,
                               bool active,
                               int degradation_pref,
                               char* err_buf,
                               size_t err_cap) {
    if (!objc_factory || !sender) {
        WriteNativeErr(err_buf, err_cap, "Sender or factory is null");
        return static_cast<int>(NativeErrorCode::InvalidArgument);
    }
    if (max_bitrate_bps < 0 || min_bitrate_bps < 0 ||
        (min_bitrate_bps > 0 && max_bitrate_bps > 0 && min_bitrate_bps > max_bitrate_bps)) {
        WriteNativeErr(err_buf, err_cap, "Invalid bitrate range: min_bitrate_bps exceeds max_bitrate_bps");
        return static_cast<int>(NativeErrorCode::InvalidArgument);
    }
    if (max_framerate < 0.0) {
        WriteNativeErr(err_buf, err_cap, "Invalid max_framerate: must be non-negative");
        return static_cast<int>(NativeErrorCode::InvalidArgument);
    }
    if (scale_resolution_down_by > 0.0 && scale_resolution_down_by < 1.0) {
        WriteNativeErr(err_buf, err_cap, "Invalid scale_resolution_down_by: must be >= 1.0");
        return static_cast<int>(NativeErrorCode::InvalidArgument);
    }
    RTCDegradationPreference mappedDeg = RTCDegradationPreferenceMaintainResolution;
    switch (static_cast<NativeDegradationPreference>(degradation_pref)) {
        case NativeDegradationPreference::Disabled:
            mappedDeg = RTCDegradationPreferenceDisabled;
            break;
        case NativeDegradationPreference::MaintainFramerate:
            mappedDeg = RTCDegradationPreferenceMaintainFramerate;
            break;
        case NativeDegradationPreference::MaintainResolution:
            mappedDeg = RTCDegradationPreferenceMaintainResolution;
            break;
        case NativeDegradationPreference::Balanced:
            mappedDeg = RTCDegradationPreferenceBalanced;
            break;
        default:
            WriteNativeErr(err_buf, err_cap, "Unsupported DegradationPreference");
            return static_cast<int>(NativeErrorCode::InvalidArgument);
    }

    @autoreleasepool {
        RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory =
            (__bridge RTC_OBJC_TYPE(RTCPeerConnectionFactory)*)objc_factory;
        RTC_OBJC_TYPE(RTCRtpSender)* objcSender = [[RTC_OBJC_TYPE(RTCRtpSender) alloc]
            initWithFactory:objcFactory
            nativeRtpSender: ::webrtc::scoped_refptr<::webrtc::RtpSenderInterface>(sender)];
        RTC_OBJC_TYPE(RTCRtpParameters)* params = objcSender.parameters;
        if (!params) {
            WriteNativeErr(err_buf, err_cap, "RtpSender::parameters returned null");
            return static_cast<int>(NativeErrorCode::OperationFailed);
        }

        NSMutableArray<RTC_OBJC_TYPE(RTCRtpEncodingParameters)*>* encodings =
            params.encodings ? [params.encodings mutableCopy] : [NSMutableArray array];
        if (encodings.count == 0) {
            [encodings addObject:[[RTC_OBJC_TYPE(RTCRtpEncodingParameters) alloc] init]];
        }
        RTC_OBJC_TYPE(RTCRtpEncodingParameters)* enc = encodings[0];
        enc.isActive = active ? YES : NO;
        enc.maxBitrateBps = (max_bitrate_bps > 0) ? @(max_bitrate_bps) : nil;
        enc.minBitrateBps = (min_bitrate_bps > 0) ? @(min_bitrate_bps) : nil;
        enc.maxFramerate = (max_framerate > 0.0) ? @(max_framerate) : nil;
        enc.scaleResolutionDownBy =
            (scale_resolution_down_by >= 1.0) ? @(scale_resolution_down_by) : nil;
        params.encodings = encodings;
        params.degradationPreference = @(mappedDeg);

        objcSender.parameters = params;

        // Read back parameters because ObjC RTCRtpSender::setParameters returns void.
        RTC_OBJC_TYPE(RTCRtpParameters)* readback = objcSender.parameters;
        if (!readback || readback.encodings.count == 0) {
            WriteNativeErr(err_buf, err_cap, "RTCRtpSender setParameters rejected encoding update");
            return static_cast<int>(NativeErrorCode::OperationFailed);
        }
        RTC_OBJC_TYPE(RTCRtpEncodingParameters)* verified = readback.encodings[0];
        if (verified.isActive != (active ? YES : NO) ||
            (max_bitrate_bps > 0 && verified.maxBitrateBps.intValue != max_bitrate_bps) ||
            (min_bitrate_bps > 0 && verified.minBitrateBps.intValue != min_bitrate_bps) ||
            (scale_resolution_down_by >= 1.0 && verified.scaleResolutionDownBy == nil)) {
            WriteNativeErr(err_buf, err_cap, "RTCRtpSender rejected requested encoding parameters");
            return static_cast<int>(NativeErrorCode::OperationFailed);
        }
        return 0;
    }
}

int MacForEachRtpCapability(void* objc_factory,
                            bool sender,
                            int kind,
                            void (*cb)(void* ctx,
                                       const char* name,
                                       const char* mime_type,
                                       int clock_rate,
                                       int channels,
                                       const char* sdp_fmtp_line),
                            void* ctx,
                            char* err_buf,
                            size_t err_cap) {
    if (!objc_factory) {
        WriteNativeErr(err_buf, err_cap, "Factory is not initialized");
        return static_cast<int>(NativeErrorCode::NotInitialized);
    }
    if (!cb) return 0;
    @autoreleasepool {
        RTC_OBJC_TYPE(RTCPeerConnectionFactory)* objcFactory =
            (__bridge RTC_OBJC_TYPE(RTCPeerConnectionFactory)*)objc_factory;
        NSString* nsKind = (static_cast<NativeMediaKind>(kind) == NativeMediaKind::Audio)
            ? kRTCMediaStreamTrackKindAudio
            : kRTCMediaStreamTrackKindVideo;
        RTC_OBJC_TYPE(RTCRtpCapabilities)* caps = sender
            ? [objcFactory rtpSenderCapabilitiesForKind:nsKind]
            : [objcFactory rtpReceiverCapabilitiesForKind:nsKind];
        if (!caps) {
            WriteNativeErr(err_buf, err_cap, "RTP capabilities unavailable");
            return static_cast<int>(NativeErrorCode::OperationFailed);
        }
        for (RTC_OBJC_TYPE(RTCRtpCodecCapability)* codec in caps.codecs) {
            NSString* name = codec.name ? codec.name : @"";
            NSString* mime = codec.mimeType ? codec.mimeType : @"";
            NSMutableArray<NSString*>* fmtpParts = [NSMutableArray array];
            if (codec.parameters) {
                for (NSString* key in codec.parameters) {
                    NSString* val = codec.parameters[key];
                    if (val.length > 0) {
                        [fmtpParts addObject:[NSString stringWithFormat:@"%@=%@", key, val]];
                    } else {
                        [fmtpParts addObject:key];
                    }
                }
            }
            NSString* fmtp = [fmtpParts componentsJoinedByString:@";"];
            cb(ctx,
               [name UTF8String],
               [mime UTF8String],
               codec.clockRate ? codec.clockRate.intValue : 0,
               codec.numChannels ? codec.numChannels.intValue : 0,
               fmtp ? [fmtp UTF8String] : "");
        }
        return 0;
    }
}

bool MacInspectAndRetainCvPixelBuffer(void* cv_pixel_buffer,
                                      int* out_width,
                                      int* out_height,
                                      int* out_pixel_format,
                                      void** out_retained_handle) {
    if (!cv_pixel_buffer || !out_width || !out_height || !out_pixel_format || !out_retained_handle) {
        return false;
    }
    CVPixelBufferRef px = static_cast<CVPixelBufferRef>(cv_pixel_buffer);
    const size_t w = CVPixelBufferGetWidth(px);
    const size_t h = CVPixelBufferGetHeight(px);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) {
        return false;
    }
    const OSType fmt = CVPixelBufferGetPixelFormatType(px);
    int mapped_fmt = -1;
    if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        mapped_fmt = static_cast<int>(NativePixelFormat::NV12);
    } else if (fmt == kCVPixelFormatType_32BGRA) {
        mapped_fmt = static_cast<int>(NativePixelFormat::BGRA);
    } else {
        return false;
    }
    CVPixelBufferRetain(px);
    *out_width = static_cast<int>(w);
    *out_height = static_cast<int>(h);
    *out_pixel_format = mapped_fmt;
    *out_retained_handle = px;
    return true;
}

void MacReleaseCvPixelBuffer(void* handle, void*) {
    if (handle) {
        CVPixelBufferRelease(static_cast<CVPixelBufferRef>(handle));
    }
}

::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer> MacWrapCvPixelBuffer(
    void* cv_pixel_buffer,
    int adapted_width,
    int adapted_height,
    int crop_width,
    int crop_height,
    int crop_x,
    int crop_y) {
    if (!cv_pixel_buffer) return nullptr;
    @autoreleasepool {
        CVPixelBufferRef px = static_cast<CVPixelBufferRef>(cv_pixel_buffer);
        const OSType fmt = CVPixelBufferGetPixelFormatType(px);
        NSSet<NSNumber*>* supported = [RTC_OBJC_TYPE(RTCCVPixelBuffer) supportedPixelFormats];
        if (![supported containsObject:@(fmt)]) {
            return nullptr;
        }
        RTC_OBJC_TYPE(RTCCVPixelBuffer)* objcBuf = [[RTC_OBJC_TYPE(RTCCVPixelBuffer) alloc]
            initWithPixelBuffer:px
                   adaptedWidth:adapted_width
                  adaptedHeight:adapted_height
                      cropWidth:crop_width
                     cropHeight:crop_height
                          cropX:crop_x
                          cropY:crop_y];
        if (!objcBuf) return nullptr;
        return ::webrtc::ObjCToNativeVideoFrameBuffer(objcBuf);
    }
}

bool MacReadCvPixelBufferPlanes(void* cv_pixel_buffer,
                                void* dst_nv12_y,
                                int dst_nv12_sy,
                                void* dst_nv12_uv,
                                int dst_nv12_suv,
                                void* dst_bgra,
                                int dst_bgra_stride,
                                int* out_is_nv12,
                                int* out_width,
                                int* out_height) {
    if (!cv_pixel_buffer) return false;
    CVPixelBufferRef px = static_cast<CVPixelBufferRef>(cv_pixel_buffer);
    if (CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return false;
    }
    const int w = static_cast<int>(CVPixelBufferGetWidth(px));
    const int h = static_cast<int>(CVPixelBufferGetHeight(px));
    const OSType fmt = CVPixelBufferGetPixelFormatType(px);
    bool ok = false;
    if ((fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
        dst_nv12_y && dst_nv12_uv) {
        const uint8_t* src_y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 0));
        const int src_sy = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(px, 0));
        const uint8_t* src_uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 1));
        const int src_suv = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(px, 1));
        if (src_y && src_uv) {
            libyuv::CopyPlane(src_y, src_sy,
                              static_cast<uint8_t*>(dst_nv12_y), dst_nv12_sy,
                              w, h);
            const int uv_h = (h + 1) / 2;
            const int uv_row = ((w + 1) / 2) * 2;
            libyuv::CopyPlane(src_uv, src_suv,
                              static_cast<uint8_t*>(dst_nv12_uv), dst_nv12_suv,
                              uv_row, uv_h);
            if (out_is_nv12) *out_is_nv12 = 1;
            ok = true;
        }
    } else if (fmt == kCVPixelFormatType_32BGRA && dst_bgra) {
        const uint8_t* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(px));
        const int src_stride = static_cast<int>(CVPixelBufferGetBytesPerRow(px));
        if (src) {
            libyuv::CopyPlane(src, src_stride,
                              static_cast<uint8_t*>(dst_bgra), dst_bgra_stride,
                              w * 4, h);
            if (out_is_nv12) *out_is_nv12 = 0;
            ok = true;
        }
    }
    CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
    if (out_width) *out_width = w;
    if (out_height) *out_height = h;
    return ok;
}

bool MacTryMapCvPixelBufferNV12(const ::webrtc::scoped_refptr<::webrtc::VideoFrameBuffer>& buf,
                                MacMappedNV12Fn cb,
                                void* ctx) {
    if (!buf || !cb || buf->type() != ::webrtc::VideoFrameBuffer::Type::kNative) {
        return false;
    }
    @autoreleasepool {
        id<RTC_OBJC_TYPE(RTCVideoFrameBuffer)> objcBuf =
            ::webrtc::NativeToObjCVideoFrameBuffer(buf);
        if (![objcBuf isKindOfClass:[RTC_OBJC_TYPE(RTCCVPixelBuffer) class]]) {
            return false;
        }
        auto* cvBuf = static_cast<RTC_OBJC_TYPE(RTCCVPixelBuffer)*>(objcBuf);
        CVPixelBufferRef px = cvBuf.pixelBuffer;
        if (!px || CVPixelBufferGetPlaneCount(px) < 2) {
            return false;
        }
        const OSType fmt = CVPixelBufferGetPixelFormatType(px);
        if (fmt != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
            fmt != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
            return false;
        }
        const int buf_w = static_cast<int>(CVPixelBufferGetWidth(px));
        const int buf_h = static_cast<int>(CVPixelBufferGetHeight(px));
        const int crop_x = cvBuf.cropX;
        const int crop_y = cvBuf.cropY;
        const int crop_w = cvBuf.cropWidth;
        const int crop_h = cvBuf.cropHeight;
        const int out_w = cvBuf.width;
        const int out_h = cvBuf.height;
        // Skip scaling or odd crop offsets so plane pointers remain chroma-aligned.
        if (out_w <= 0 || out_h <= 0 || crop_w != out_w || crop_h != out_h ||
            crop_x < 0 || crop_y < 0 || (crop_x & 1) != 0 || (crop_y & 1) != 0 ||
            crop_x + crop_w > buf_w || crop_y + crop_h > buf_h) {
            return false;
        }
        if (CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            return false;
        }
        struct CvReadLockGuard {
            CVPixelBufferRef px;
            ~CvReadLockGuard() { CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly); }
        } lock_guard{px};

        const uint8_t* base_y =
            static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 0));
        const int sy = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(px, 0));
        const uint8_t* base_uv =
            static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(px, 1));
        const int suv = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(px, 1));
        if (!base_y || !base_uv || sy <= 0 || suv <= 0) {
            return false;
        }
        const uint8_t* src_y = base_y + static_cast<size_t>(crop_y) * static_cast<size_t>(sy) + crop_x;
        const uint8_t* src_uv =
            base_uv + static_cast<size_t>(crop_y / 2) * static_cast<size_t>(suv) + crop_x;
        cb(ctx, out_w, out_h, src_y, sy, src_uv, suv);
        return true;
    }
}

void MacProbeHardwareCodecSupport(void* objc_factory,
                                  bool* h264_enc,
                                  bool* h264_dec,
                                  bool* h265_enc,
                                  bool* h265_dec,
                                  bool* av1_enc,
                                  bool* av1_dec,
                                  std::string& adapter_out) {
    if (h264_enc) *h264_enc = false;
    if (h264_dec) *h264_dec = false;
    if (h265_enc) *h265_enc = false;
    if (h265_dec) *h265_dec = false;
    if (av1_enc) *av1_enc = false;
    if (av1_dec) *av1_dec = false;
    adapter_out = "Apple VideoToolbox";
    (void)objc_factory;

    @autoreleasepool {
        RTCDefaultVideoEncoderFactory* encFactory = [[RTCDefaultVideoEncoderFactory alloc] init];
        RTCDefaultVideoDecoderFactory* decFactory = [[RTCDefaultVideoDecoderFactory alloc] init];
        NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo)*>* encCodecs = [encFactory supportedCodecs];
        NSArray<RTC_OBJC_TYPE(RTCVideoCodecInfo)*>* decCodecs = [decFactory supportedCodecs];

        for (RTC_OBJC_TYPE(RTCVideoCodecInfo)* info in encCodecs) {
            NSString* upper = [info.name uppercaseString];
            bool hw = false;
            if ([encFactory respondsToSelector:@selector(queryCodecSupport:scalabilityMode:)]) {
                RTC_OBJC_TYPE(RTCVideoEncoderCodecSupport)* sup =
                    [encFactory queryCodecSupport:info scalabilityMode:nil];
                hw = sup && sup.isSupported && sup.isPowerEfficient;
            }
            if (!hw && ([upper isEqualToString:@"H264"] ||
                        [upper isEqualToString:@"H265"] ||
                        [upper isEqualToString:@"HEVC"])) {
                id<RTC_OBJC_TYPE(RTCVideoEncoder)> enc = [encFactory createEncoder:info];
                if (enc && [[enc implementationName] rangeOfString:@"VideoToolbox"].location != NSNotFound) {
                    hw = true;
                }
            }
            if ([upper isEqualToString:@"H264"] && h264_enc) {
                *h264_enc = *h264_enc || hw;
            } else if (([upper isEqualToString:@"H265"] || [upper isEqualToString:@"HEVC"]) && h265_enc) {
                *h265_enc = *h265_enc || hw;
            } else if ([upper isEqualToString:@"AV1"] && av1_enc) {
                *av1_enc = *av1_enc || hw;
            }
        }

        const bool vt_h264_dec = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
        const bool vt_h265_dec = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
        const bool vt_av1_dec = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1);
        for (RTC_OBJC_TYPE(RTCVideoCodecInfo)* info in decCodecs) {
            NSString* upper = [info.name uppercaseString];
            if ([upper isEqualToString:@"H264"] && h264_dec) {
                *h264_dec = *h264_dec || vt_h264_dec;
            } else if (([upper isEqualToString:@"H265"] || [upper isEqualToString:@"HEVC"]) && h265_dec) {
                *h265_dec = *h265_dec || vt_h265_dec;
            } else if ([upper isEqualToString:@"AV1"] && av1_dec) {
                *av1_dec = *av1_dec || vt_av1_dec;
            }
        }
    }
}

}  // namespace rocc::webrtc::internal
