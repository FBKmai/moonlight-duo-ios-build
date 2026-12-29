#pragma once
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#import <TargetConditionals.h>
#include <limits.h>
#include <math.h>

#if !__has_feature(objc_arc)
#error DuoApple requires ARC
#endif

NS_ASSUME_NONNULL_BEGIN

// Include in ONE translation unit. Serial worker only; completion is synchronous.
// Older callers may probe this wrapper; the actual processor requires iOS 26.
API_AVAILABLE(ios(16.0))
@interface DuoApple : NSObject
- (instancetype)init NS_UNAVAILABLE;
- (nullable instancetype)initWithWidth:(int)w height:(int)h targetWidth:(int)tw targetHeight:(int)th;
@property(nonatomic, readonly) int outputWidth;
@property(nonatomic, readonly) int outputHeight;
// YES: called once before return, with borrowed result (NULL on failure). NO: not called.
- (BOOL)submit:(CVPixelBufferRef _Nullable)image time:(CMTime)time
    completion:(void (^ _Nullable)(CVPixelBufferRef _Nullable result))completion;
@end

static BOOL DuoAppleNV12(CVPixelBufferRef _Nullable image, int w, int h) {
    return image && CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
           CVPixelBufferGetWidth(image) == (size_t)w && CVPixelBufferGetHeight(image) == (size_t)h &&
           CVPixelBufferGetPlaneCount(image) == 2 && CVPixelBufferGetIOSurface(image) != NULL;
}

static NSDictionary * _Nullable DuoAppleAttributes(NSDictionary * _Nullable required, int w, int h) {
    if (!required) return nil;
    NSDictionary *wanted = @{
        (__bridge NSString *)kCVPixelBufferWidthKey: @(w),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(h),
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    CFDictionaryRef resolved = NULL;
    CVReturn status = CVPixelBufferCreateResolvedAttributesDictionary(NULL,
        (__bridge CFArrayRef)@[required, wanted], &resolved);
    if (status != kCVReturnSuccess || !resolved) return nil;
    return CFBridgingRelease(resolved);
}

static CVPixelBufferPoolRef _Nullable DuoAppleCreatePool(NSDictionary * _Nullable attributes) CF_RETURNS_RETAINED {
    CVPixelBufferPoolRef pool = NULL;
    if (!attributes || CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)attributes, &pool)
        != kCVReturnSuccess) return NULL;
    return pool;
}

static BOOL DuoAppleLayoutMatches(CVPixelBufferRef image, NSDictionary *attributes) {
    size_t left, right, top, bottom;
    CVPixelBufferGetExtendedPixels(image, &left, &right, &top, &bottom);
    const size_t padding[] = {left, right, top, bottom};
    const CFStringRef keys[] = {kCVPixelBufferExtendedPixelsLeftKey, kCVPixelBufferExtendedPixelsRightKey,
                                kCVPixelBufferExtendedPixelsTopKey, kCVPixelBufferExtendedPixelsBottomKey};
    for (int i = 0; i < 4; ++i) {
        NSNumber *n = attributes[(__bridge NSString *)keys[i]];
        if (n && n.unsignedIntegerValue != padding[i]) return NO;
    }
    NSUInteger align = [attributes[(__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey] unsignedIntegerValue];
    return !align || (CVPixelBufferGetBytesPerRowOfPlane(image, 0) % align == 0 &&
                      CVPixelBufferGetBytesPerRowOfPlane(image, 1) % align == 0);
}

// Only carry color information, not the decoder's unscaled clean aperture or frame metadata.
static NSDictionary * _Nullable DuoAppleColor(CVPixelBufferRef image) API_AVAILABLE(ios(15.0)) {
    if (CVBufferHasAttachment(image, kCVImageBufferMasteringDisplayColorVolumeKey) ||
        CVBufferHasAttachment(image, kCVImageBufferContentLightLevelInfoKey)) return nil;
    id matrix = CFBridgingRelease(CVBufferCopyAttachment(image, kCVImageBufferYCbCrMatrixKey, NULL));
    id primaries = CFBridgingRelease(CVBufferCopyAttachment(image, kCVImageBufferColorPrimariesKey, NULL));
    id transfer = CFBridgingRelease(CVBufferCopyAttachment(image, kCVImageBufferTransferFunctionKey, NULL));
    // Match DuoGPU's fallback at SOURCE resolution, even if SR crosses 576 lines.
    if (!matrix) matrix = (__bridge id)(CVPixelBufferGetHeight(image) > 576 ?
        kCVImageBufferYCbCrMatrix_ITU_R_709_2 : kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    if (![matrix isEqual:(__bridge id)kCVImageBufferYCbCrMatrix_ITU_R_709_2] &&
        ![matrix isEqual:(__bridge id)kCVImageBufferYCbCrMatrix_ITU_R_601_4]) return nil;
    if (primaries && ![primaries isEqual:(__bridge id)kCVImageBufferColorPrimaries_ITU_R_709_2] &&
        ![primaries isEqual:(__bridge id)kCVImageBufferColorPrimaries_SMPTE_C] &&
        ![primaries isEqual:(__bridge id)kCVImageBufferColorPrimaries_EBU_3213]) return nil;
    if (transfer && ![transfer isEqual:(__bridge id)kCVImageBufferTransferFunction_ITU_R_709_2] &&
        ![transfer isEqual:(__bridge id)kCVImageBufferTransferFunction_sRGB]) return nil;
    NSMutableDictionary *color = [NSMutableDictionary dictionary];
    color[(__bridge NSString *)kCVImageBufferYCbCrMatrixKey] = matrix;
    if (primaries) color[(__bridge NSString *)kCVImageBufferColorPrimariesKey] = primaries;
    if (transfer) color[(__bridge NSString *)kCVImageBufferTransferFunctionKey] = transfer;
    id chroma = CFBridgingRelease(CVBufferCopyAttachment(image, kCVImageBufferChromaLocationTopFieldKey, NULL));
    if (chroma) color[(__bridge NSString *)kCVImageBufferChromaLocationTopFieldKey] = chroma;
    return color;
}

@implementation DuoApple {
    int _width, _height;
    VTFrameProcessor *_processor API_AVAILABLE(ios(26.0));
    NSDictionary *_sourceAttributes;
    CVPixelBufferPoolRef _sourcePool, _outputPool;
    VTPixelTransferSessionRef _copySession;
}

- (nullable instancetype)initWithWidth:(int)w height:(int)h targetWidth:(int)tw targetHeight:(int)th {
    self = [super init];
    if (!self || TARGET_OS_SIMULATOR || [NSThread isMainThread] || w <= 0 || h <= 0 ||
        ((w | h) & 1) || tw <= w || th <= h) return nil;
    if (@available(iOS 26.0, *)) {
        if ([self startWithWidth:w height:h targetWidth:tw targetHeight:th]) return self;
    }
    return nil;
}

- (BOOL)startWithWidth:(int)w height:(int)h targetWidth:(int)tw targetHeight:(int)th API_AVAILABLE(ios(26.0)) {
    if (![VTLowLatencySuperResolutionScalerConfiguration isSupported]) return NO;
    CMVideoDimensions lo = VTLowLatencySuperResolutionScalerConfiguration.minimumDimensions;
    CMVideoDimensions hi = VTLowLatencySuperResolutionScalerConfiguration.maximumDimensions;
    if (w < lo.width || h < lo.height || w > hi.width || h > hi.height) return NO;

    NSArray<NSNumber *> *factors = [VTLowLatencySuperResolutionScalerConfiguration
        supportedScaleFactorsForFrameWidth:w frameHeight:h];
    const double target = fmin((double)tw / w, (double)th / h);
    // Nearest aspect-fit scale first. Prefer less work on a tie.
    factors = [factors sortedArrayUsingComparator:^NSComparisonResult(NSNumber *a, NSNumber *b) {
        double da = fabs(a.doubleValue - target), db = fabs(b.doubleValue - target);
        return da < db ? NSOrderedAscending : da > db ? NSOrderedDescending : [a compare:b];
    }];
    for (NSNumber *number in factors) {
        float factor = number.floatValue;
        if (!isfinite(factor) || factor <= 1 || factor * (double)MAX(w, h) > INT_MAX) continue;
        VTLowLatencySuperResolutionScalerConfiguration *config =
            [[VTLowLatencySuperResolutionScalerConfiguration alloc] initWithFrameWidth:w frameHeight:h
                                                                          scaleFactor:factor];
        if (!config || ![config.frameSupportedPixelFormats containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]) continue;
        NSDictionary *src = DuoAppleAttributes(config.sourcePixelBufferAttributes, w, h);
        NSDictionary *dst = config.destinationPixelBufferAttributes;
        if (!src || !dst) continue;
        // VT's destination geometry takes precedence over floating-point reconstruction.
        NSNumber *dw = dst[(__bridge NSString *)kCVPixelBufferWidthKey];
        NSNumber *dh = dst[(__bridge NSString *)kCVPixelBufferHeightKey];
        NSInteger ow = dw ? dw.integerValue : lround(w * (double)factor);
        NSInteger oh = dh ? dh.integerValue : lround(h * (double)factor);
        if (ow <= w || oh <= h || ow > INT_MAX || oh > INT_MAX || ((ow | oh) & 1)) continue;
        CVPixelBufferPoolRef pool = DuoAppleCreatePool(DuoAppleAttributes(dst, (int)ow, (int)oh));
        if (!pool) continue;
        CVPixelBufferRef probe = NULL;
        BOOL valid = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &probe) == kCVReturnSuccess &&
                     DuoAppleNV12(probe, (int)ow, (int)oh);
        if (probe) CFRelease(probe);
        VTFrameProcessor *processor = [[VTFrameProcessor alloc] init];
        if (!valid || ![processor startSessionWithConfiguration:config error:NULL]) {
            CFRelease(pool);
            continue;
        }
        _processor = processor;
        _sourceAttributes = src;
        _outputPool = pool;
        _width = w;
        _height = h;
        _outputWidth = (int)ow;
        _outputHeight = (int)oh;
        return YES;
    }
    return NO;
}

- (void)dealloc {
    if (@available(iOS 26.0, *)) [_processor endSession];
    if (_copySession) {
        VTPixelTransferSessionInvalidate(_copySession);
        CFRelease(_copySession);
    }
    if (_sourcePool) CFRelease(_sourcePool);
    if (_outputPool) CFRelease(_outputPool);
}

// As in Apple's VerifyBufferAttributes sample: adapt padding, never scale here.
- (nullable VTFrameProcessorFrame *)sourceFrame:(CVPixelBufferRef)image time:(CMTime)time
                               color:(NSDictionary *)color API_AVAILABLE(ios(26.0)) {
    if (DuoAppleLayoutMatches(image, _sourceAttributes)) {
        return [[VTFrameProcessorFrame alloc] initWithBuffer:image presentationTimeStamp:time];
    }
    if (!_sourcePool) _sourcePool = DuoAppleCreatePool(_sourceAttributes);
    if (!_sourcePool) return nil;
    if (!_copySession && (VTPixelTransferSessionCreate(NULL, &_copySession) != noErr || !_copySession)) return nil;
    CVPixelBufferRef copy = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(NULL, _sourcePool, &copy) != kCVReturnSuccess || !copy) return nil;
    VTFrameProcessorFrame *frame = nil;
    if (DuoAppleNV12(copy, _width, _height)) {
        CVBufferRemoveAllAttachments(copy);
        CVBufferSetAttachments(copy, (__bridge CFDictionaryRef)color, kCVAttachmentMode_ShouldPropagate);
        if (VTPixelTransferSessionTransferImage(_copySession, image, copy) == noErr) {
            frame = [[VTFrameProcessorFrame alloc] initWithBuffer:copy presentationTimeStamp:time];
        }
    }
    CFRelease(copy); // VTFrameProcessorFrame retains its buffer.
    return frame;
}

- (BOOL)submit:(CVPixelBufferRef _Nullable)image time:(CMTime)time
    completion:(void (^ _Nullable)(CVPixelBufferRef _Nullable result))completion {
    if (!completion || [NSThread isMainThread] || !CMTIME_IS_NUMERIC(time) ||
        time.timescale <= 0 || !DuoAppleNV12(image, _width, _height)) return NO;
    if (@available(iOS 26.0, *)) {
        @autoreleasepool {
            if (!_processor) return NO;
            NSDictionary *color = DuoAppleColor(image);
            if (!color) return NO;
            VTFrameProcessorFrame *src = [self sourceFrame:image time:time color:color];
            if (!src) return NO;
            CVPixelBufferRef result = NULL;
            if (CVPixelBufferPoolCreatePixelBuffer(NULL, _outputPool, &result) != kCVReturnSuccess || !result) return NO;
            CVBufferRemoveAllAttachments(result);
            CVBufferSetAttachments(result, (__bridge CFDictionaryRef)color, kCVAttachmentMode_ShouldPropagate);
            VTFrameProcessorFrame *dst = [[VTFrameProcessorFrame alloc] initWithBuffer:result presentationTimeStamp:time];
            VTLowLatencySuperResolutionScalerParameters *params = dst ?
                [[VTLowLatencySuperResolutionScalerParameters alloc] initWithSourceFrame:src destinationFrame:dst] : nil;
            BOOL ok = params && [_processor processWithParameters:params error:NULL];
            if (ok) CVBufferSetAttachments(result, (__bridge CFDictionaryRef)color, kCVAttachmentMode_ShouldPropagate);
            completion(ok ? result : NULL);
            CFRelease(result);
        }
        return YES;
    }
    return NO;
}
@end

NS_ASSUME_NONNULL_END
