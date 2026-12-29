// GPL-3.0. Included only in the iOS renderer translation unit. No capture, no
// downloads. AVSampleBufferDisplayLayer remains available behind this layer.
#include <stdatomic.h>
#import <VideoToolbox/VideoToolbox.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import "DuoGPU.h"
#import "DuoGPU.inc"
#import "DuoApple.inc"
#import "DuoFlow.h"

API_AVAILABLE(ios(17.0))
@interface DuoFX : NSObject
- (instancetype)initWithView:(StreamView *)view above:(CALayer *)layer mode:(int)mode
                      format:(CMVideoFormatDescriptionRef)format fps:(int)fps;
- (BOOL)consume:(CMSampleBufferRef)sample idr:(BOOL)idr number:(uint32_t)number;
- (void)cancel;
@property(nonatomic, readonly) NSString *fault;
@property(nonatomic, readonly) BOOL streaming;
@property(nonatomic, copy) void (^shown)(void);
@end

@implementation DuoFX {
    __weak StreamView *_view;
    CAMetalLayer *_layer;
    int _width, _height, _tw, _th;
    dispatch_queue_t _decodeQ, _drawQ;
    // Decoder touched on _decodeQ only. GPU and Apple SR live on _drawQ.
    VTDecompressionSessionRef _session;
    DuoGPU *_gpu;
    DuoApple *_apple;
    atomic_bool _retired; // cancellation also visible to both serial workers
    // Everything below is accessed only on the main thread.
    BOOL _closed, _ready;
    DXState _flow;
    id _latest;
    DXStamp _stamp;
    CMTime _time;
    double _armed;
}

// Stop work on the first fault, even if no more samples arrive. Keep the last
// drawable until the renderer calls cancel and handles the AV/IDR handoff.
- (void)stopWork {
    if (_closed) return;
    _closed = YES;
    atomic_store(&_retired, true);
    dispatch_async(_drawQ, ^{
        self->_gpu.onPresented = nil;
        self->_gpu = nil;
        self->_apple = nil; // end the ML session off the main thread
    });
    _shown = nil;
    _latest = nil;
    dispatch_async(_decodeQ, ^{
        if (self->_session) {
            VTDecompressionSessionInvalidate(self->_session);
            CFRelease(self->_session);
            self->_session = NULL;
        }
    });
}

- (void)cancel {
    [self stopWork];
    [_layer removeFromSuperlayer];
}

- (void)failed:(NSString *)why {
    if (_closed) return;
    _fault = why;
    [self stopWork];
}

- (void)workerFailed:(NSString *)why {
    // Do not let already queued P frames run against a failed decoder while
    // the main queue is busy. Only the main queue publishes the AV handoff.
    if (atomic_exchange(&_retired, true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{ [self failed:why]; });
}

- (BOOL)allowWorkAt:(double)now heat:(NSProcessInfoThermalState)heat {
    if (_closed) return NO;
    // A display-link burst may deliver the next IDR before workerFailed's
    // main-queue block. Hand it back to AV instead of feeding a retired queue.
    if (atomic_load(&_retired))
        [self failed:@"FX worker stopped"];
    else if (heat >= NSProcessInfoThermalStateSerious || NSProcessInfo.processInfo.lowPowerModeEnabled)
        [self failed:@"power / thermal"];
    else if (!_streaming && now - _armed > 10)
        [self failed:@"warmup / IDR timeout"];
    return !_closed;
}

- (void)join:(DXStamp *)p {
    if (atomic_load(&_retired) || !dx_join(&_flow, p)) return;
    if (_shown) {
        _layer.opaque = YES;
        _shown(); _shown = nil;
    }
#if DUO_METER_ACTIVE
    void (^record)(DXStamp,unsigned,int,int,int) = _view.duoFXSample;
    if (record) record(*p, _flow.skipped, _flow.mode, _tw, _th);
#endif
    p->start = 0;
}

- (instancetype)initWithView:(StreamView *)view above:(CALayer *)layer mode:(int)mode
                      format:(CMVideoFormatDescriptionRef)format fps:(int)fps {
    if (!(self = [super init])) return nil;
    UIScreen *screen = view.window.windowScene.screen;
    if (!screen || !format || mode < 1 || mode > 5 || fps < 1 || fps > 120) return nil;
    CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
    CGSize area = [view getVideoAreaSize];
    if (area.width > view.bounds.size.width + 0.5 || area.height > view.bounds.size.height + 0.5) return nil;
    _width = d.width; _height = d.height;
    _tw = (int)lround(area.width * screen.nativeScale) & ~1;
    _th = (int)lround(area.height * screen.nativeScale) & ~1;
    if (!dx_fit(_width, _height, _tw, _th)) return nil;
    _view = view;
    _layer = [CAMetalLayer layer];
    _layer.name = @"DuoFX";
    _layer.device = MTLCreateSystemDefaultDevice();
    if (!_layer.device) return nil;
    _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _layer.framebufferOnly = YES;
    _layer.maximumDrawableCount = 3;
    _layer.allowsNextDrawableTimeout = YES;
    _layer.opaque = NO; // keep AV visible under an empty drawable until the first present
    _layer.bounds = layer.bounds;
    _layer.position = layer.position;
    _layer.contentsScale = screen.nativeScale;
    _layer.drawableSize = CGSizeMake(_tw, _th);
    _layer.hidden = YES;
    [view.layer insertSublayer:_layer above:layer];
    _flow.mode = mode; _flow.fps = fps;
    atomic_init(&_retired, false);
    _armed = CACurrentMediaTime();
    _decodeQ = dispatch_queue_create("duo.vt", DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL);
    _drawQ = dispatch_queue_create("duo.draw", DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL);
    if (![self allowWorkAt:_armed heat:NSProcessInfo.processInfo.thermalState]) return self;
    // Compile before switching. AV shows a normal stream throughout warm-up.
    __weak typeof(self) weak = self;
    dispatch_async(_drawQ, ^{
        if (atomic_load(&self->_retired)) return;
        int w = d.width, h = d.height;
        if (mode == 4) {
            self->_apple = [[DuoApple alloc] initWithWidth:w height:h targetWidth:self->_tw targetHeight:self->_th];
            if (atomic_load(&self->_retired)) return; // cancellation during model setup
            w = self->_apple.outputWidth; h = self->_apple.outputHeight;
        }
        if (w > 0 && h > 0) self->_gpu = [[DuoGPU alloc] initWithLayer:self->_layer
                                            mode:(mode == 4 ? 1 : mode) width:w height:h];
        self->_gpu.onPresented = ^(uint32_t n, double seconds) {
            dispatch_async(dispatch_get_main_queue(), ^{
                DuoFX *owner = weak;
                if (!owner || owner->_closed || !isfinite(seconds) || seconds <= 0) return;
                DXStamp *p = dx_slot(&owner->_flow, n);
                if (p) { p->present = seconds; [owner join:p]; }
            });
        };
        BOOL ok = self->_gpu != nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (![self allowWorkAt:CACurrentMediaTime() heat:NSProcessInfo.processInfo.thermalState]) return;
            if (!ok) { [self failed:@"SR unavailable"]; return; }
            self->_ready = YES;
            LiRequestIdrFrame(); // AV owns the old reference chain
        });
    });
    return self;
}

- (void)render:(id)buffer number:(uint32_t)n {
    if (atomic_load(&_retired)) return;
    BOOL submitted = buffer && [_gpu submit:(__bridge CVPixelBufferRef)buffer number:n
                                completion:^(BOOL ok, double gpuMS, double unused) {
        double done = CACurrentMediaTime();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_closed) return;
            DXStamp *p = dx_slot(&self->_flow, n);
            if (!ok || !p) { [self failed:@"GPU"]; return; }
            p->complete = done;
            p->gpu = gpuMS * 0.001;
            if (!dx_budget(&self->_flow, done-p->work)) { [self failed:@"over budget"]; return; }
            [self join:p];
            self->_flow.occupied = 0;
            [self drain];
        });
    }];
    if (!submitted) [self workerFailed:@"render"];
}

- (void)drain {
    if (_closed || !_latest || _flow.occupied || atomic_load(&_retired)) return;
    id image = _latest;
    _latest = nil;
    uint32_t n = _stamp.number;
    CMTime time = _time;
    _stamp.work = CACurrentMediaTime();
    _flow.events[n % DX_CAP] = _stamp;
    _flow.lastProgress = _stamp.work;
    _flow.occupied = 1;
    _flow.submitted++;
    dispatch_async(_drawQ, ^{
        if (atomic_load(&self->_retired)) return;
        if (!self->_apple) { [self render:image number:n]; return; }
        BOOL accepted = [self->_apple submit:(__bridge CVPixelBufferRef)image time:time
            completion:^(CVPixelBufferRef result) {
                if (!result) {
                    [self workerFailed:@"Apple SR processing"];
                    return;
                }
                // Synchronous on _drawQ. DuoGPU retains an accepted buffer before returning.
                [self render:(__bridge id)result number:n];
            }];
        if (!accepted) [self workerFailed:@"Apple SR"];
    });
}

- (BOOL)configure:(CMVideoFormatDescriptionRef)format {
    if (_session) return VTDecompressionSessionCanAcceptFormatDescription(_session, format);
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder:@YES};
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES,
                            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    OSStatus code = VTDecompressionSessionCreate(kCFAllocatorDefault, format, (__bridge CFDictionaryRef)spec,
                                                  (__bridge CFDictionaryRef)attrs, NULL, &_session);
    // VT documents RealTime as true by default. Do not make a redundant
    // property write a prerequisite for using a hardware session.
    return code == noErr && _session != NULL;
}

- (void)decode:(CMSampleBufferRef)sample number:(uint32_t)n start:(double)start idr:(BOOL)idr {
    if (atomic_load(&_retired)) return;
    if ((!_session || idr) && ![self configure:CMSampleBufferGetFormatDescription(sample)]) {
        [self workerFailed:@"VT format / hardware"];
        return;
    }
    if (atomic_load(&_retired)) return;
    double decode = CACurrentMediaTime();
    // One sample, flags=0: VT completes the handler before returning. Join the
    // callback with the submission status and synchronous drop flags BEFORE
    // publishing a frame. A missing image must not leak a pending slot.
    __block id image = nil;
    __block CMTime time = {0};
    __block double ready = 0;
    VTDecodeInfoFlags info = 0;
    OSStatus code = VTDecompressionSessionDecodeFrameWithOutputHandler(_session, sample, 0, &info,
            ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef pixel, CMTime pts, CMTime duration) {
        if (status != noErr || (flags & kVTDecodeInfo_FrameDropped)) return;
        ready = CACurrentMediaTime();
        image = (__bridge id)pixel; // strong until the main queue takes over
        time = pts;
    });
    if (code != noErr) { [self workerFailed:@"VT submission"]; return; }
    CVPixelBufferRef yuv = (__bridge CVPixelBufferRef)image;
    if ((info & kVTDecodeInfo_FrameDropped) || !yuv ||
        CVPixelBufferGetPixelFormatType(yuv) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(yuv) != (size_t)_width || CVPixelBufferGetHeight(yuv) != (size_t)_height) {
        [self workerFailed:@"VT decode / dimensions"]; return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_closed) return;
        dx_decoded(&self->_flow, self->_latest != nil);
        self->_stamp = (DXStamp){.number=n, .start=start, .decode=decode, .ready=ready};
        self->_time = time;
        self->_latest = image;
        [self drain];
    });
}

- (BOOL)consume:(CMSampleBufferRef)sample idr:(BOOL)idr number:(uint32_t)number {
    double now = CACurrentMediaTime();
    NSProcessInfoThermalState heat = NSProcessInfo.processInfo.thermalState;
    if (![self allowWorkAt:now heat:heat]) return NO;
    CGSize size = [_view getVideoAreaSize];
    CGFloat scale = _view.window.windowScene.screen.nativeScale;
    if (fabs(size.width * scale - _tw) > 2 || fabs(size.height * scale - _th) > 2) [self failed:@"display changed"];
    if (_streaming && dx_timed_out(&_flow, now)) [self failed:@"present timeout"];
    if (!_ready || _closed || (!_streaming && !idr)) return NO;
    if (!_streaming) {
        _flow.begin = _flow.lastReport = now;
        _streaming = YES;
        _layer.hidden = NO;
    }
    if (!dx_admit(&_flow)) { [self failed:@"VT backlog"]; return NO; }
    if (now-_flow.lastReport >= 1) {
        _view.duoFXText = [NSString stringWithFormat:@"%@ %dx%d→%dx%d | presented %.1f/s last %.2fms | skip %u heat %ld",
            (@[@"Off",@"Linear",@"MetalFX",@"Duo AI",@"Apple AI",@"Cubic"])[_flow.mode], _width,_height,_tw,_th,
            (_flow.presented-_flow.lastCount)/(now-_flow.lastReport), _flow.lastInterval*1000, _flow.skipped, (long)heat];
        _flow.lastReport = now;
        _flow.lastCount = _flow.presented;
    }
    id owned = (__bridge id)sample;
    dispatch_async(_decodeQ, ^{ [self decode:(__bridge CMSampleBufferRef)owned number:number start:now idr:idr]; });
    return YES;
}
@end
