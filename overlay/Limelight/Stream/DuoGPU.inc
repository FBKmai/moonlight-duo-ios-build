// Import once at file scope in the ARC renderer translation unit.
#import "DuoGPU.h"
#import "DuoNeural.h"
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <dispatch/dispatch.h>
#include <math.h>

// Top-left texture origin. One oversized triangle; normalized coordinates sample
// pixel centers without a half-texel correction, including the 1:1 conversion pass.
static NSString *const DuoDisplaySource =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct V { float4 pos [[position]]; float2 uv; };\n"
    @"vertex V duoTriangle(uint i [[vertex_id]]) {\n"
    @"    float2 uv = float2((i << 1u) & 2u, i & 2u);\n"
    @"    return V{float4(uv * float2(2,-2) + float2(-1,1), 0, 1), uv};\n"
    @"}\n"
    @"constexpr sampler bilinear(coord::normalized, address::clamp_to_edge, filter::linear);\n"
    @"fragment float4 duoNV12(V v [[stage_in]], texture2d<float> y [[texture(0)]],\n"
    @"                        texture2d<float> cbcr [[texture(1)]],\n"
    @"                        constant float4 *p [[buffer(0)]]) {\n"
    @"    float l = (y.sample(bilinear, v.uv).r * 255.0f - 16.0f) / 219.0f;\n"
    @"    float2 c = (cbcr.sample(bilinear, v.uv + p[1].xy).rg * 255.0f - 128.0f) / 224.0f;\n"
    @"    float3 rgb = l + float3(p[0].x * c.y, dot(p[0].yz, c), p[0].w * c.x);\n"
    @"    return float4(saturate(rgb), 1.0f);\n"
    @"}\n"
    @"float4 duoWeights(float t) {\n"
    @"    float u = 1.0f - t;\n"
    @"    float a = -0.75f;\n"
    @"    return float4(a * t * u * u,\n"
    @"                  ((a+2.0f)*t - (a+3.0f))*t*t + 1.0f,\n"
    @"                  ((a+2.0f)*u - (a+3.0f))*u*u + 1.0f,\n"
    @"                  a * u * t * t);\n"
    @"}\n"
    @"fragment float4 duoCubic(V v [[stage_in]], texture2d<float, access::read> y [[texture(0)]],\n"
    @"                         texture2d<float> cbcr [[texture(1)]], constant float4 *p [[buffer(0)]]) {\n"
    @"    int2 size = int2(y.get_width(), y.get_height());\n"
    @"    float2 xy = v.uv * float2(size) - 0.5f;\n"
    @"    int2 origin = int2(floor(xy)) - int2(1);\n"
    @"    float4 wx = duoWeights(fract(xy.x)), wy = duoWeights(fract(xy.y));\n"
    @"    float l = 0.0f;\n"
    @"    for (int j = 0; j < 4; ++j) {\n"
    @"        for (int i = 0; i < 4; ++i) {\n"
    @"            int2 ij = clamp(origin + int2(i,j),int2(0),size - int2(1));\n"
    @"            l += wx[i] * wy[j] * y.read(uint2(ij)).r;\n"
    @"        }\n"
    @"    }\n"
    @"    l = saturate((l * 255.0f - 16.0f) / 219.0f);\n"
    @"    float2 c = (cbcr.sample(bilinear, v.uv + p[1].xy).rg * 255.0f - 128.0f) / 224.0f;\n"
    @"    float3 rgb = l + float3(p[0].x * c.y, dot(p[0].yz, c), p[0].w * c.x);\n"
    @"    return float4(saturate(rgb), 1.0f);\n"
    @"}\n"
    @"fragment float4 duoResize(V v [[stage_in]], texture2d<float> rgb [[texture(0)]]) {\n"
    @"    return float4(rgb.sample(bilinear, v.uv).rgb, 1.0f);\n"
    @"}\n";

// Two float4s in MSL. The chroma offset is relative to the original luma grid,
// not the destination or the neural network's 2x grid.
typedef struct {
    float rCr, gCb, gCr, bCb;
    float dx, dy, pad0, pad1;
} DuoYUVParams;

static BOOL DuoReadYUV(CVPixelBufferRef image, DuoYUVParams *p) API_AVAILABLE(ios(16.0)) {
    CFTypeRef transfer = CVBufferCopyAttachment(image, kCVImageBufferTransferFunctionKey, NULL);
    if (transfer) {
        BOOL hdr = CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) ||
                   CFEqual(transfer, kCVImageBufferTransferFunction_ITU_R_2100_HLG);
        CFRelease(transfer);
        if (hdr) return NO;
    }
    CFTypeRef matrix = CVBufferCopyAttachment(image, kCVImageBufferYCbCrMatrixKey, NULL);
    BOOL hd = matrix ? CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)
                     : CVPixelBufferGetHeight(image) > 576;
    BOOL supported = !matrix || hd || CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    if (matrix) CFRelease(matrix);
    if (!supported) return NO;
    *p = hd ? (DuoYUVParams){1.5748f, -0.187324f, -0.468124f, 1.8556f, 0, 0, 0, 0}
            : (DuoYUVParams){1.4020f, -0.344136f, -0.714136f, 1.7720f, 0, 0, 0, 0};
    CFTypeRef pos = CVBufferCopyAttachment(image, kCVImageBufferChromaLocationTopFieldKey, NULL);
    if (pos) {
        if (CFEqual(pos, kCVImageBufferChromaLocation_Left) ||
            CFEqual(pos, kCVImageBufferChromaLocation_TopLeft) ||
            CFEqual(pos, kCVImageBufferChromaLocation_BottomLeft))
            p->dx = 0.5f / (float)CVPixelBufferGetWidth(image);
        if (CFEqual(pos, kCVImageBufferChromaLocation_TopLeft) || CFEqual(pos, kCVImageBufferChromaLocation_Top))
            p->dy = 0.5f / (float)CVPixelBufferGetHeight(image);
        if (CFEqual(pos, kCVImageBufferChromaLocation_BottomLeft) || CFEqual(pos, kCVImageBufferChromaLocation_Bottom))
            p->dy = -0.5f / (float)CVPixelBufferGetHeight(image);
        CFRelease(pos);
    }
    return YES;
}

static id<MTLTexture> DuoPrivateTexture(id<MTLDevice> device, MTLPixelFormat format,
                                        NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return [device newTextureWithDescriptor:d];
}

static id<MTLRenderPipelineState> DuoPipeline(id<MTLDevice> device, id<MTLLibrary> lib, NSString *fragment) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"duoTriangle"];
    d.fragmentFunction = [lib newFunctionWithName:fragment];
    if (!d.vertexFunction || !d.fragmentFunction) return nil;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pipeline) NSLog(@"DuoGPU %@ pipeline: %@", fragment, error);
    return pipeline;
}

static BOOL DuoDraw(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> pipeline, id<MTLTexture> target,
                    id<MTLTexture> source, id<MTLTexture> uv, const DuoYUVParams *params) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc) return NO;
    [enc setRenderPipelineState:pipeline];
    [enc setFragmentTexture:source atIndex:0];
    if (uv) {
        [enc setFragmentTexture:uv atIndex:1];
        [enc setFragmentBytes:params length:sizeof(*params) atIndex:0];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return YES;
}

@implementation DuoGPU {
    CAMetalLayer *_layer;
    CGSize _size;
    NSUInteger _w, _h;
    NSInteger _mode;
    dispatch_queue_t _worker;
    CVMetalTextureCacheRef _cache;
    id<MTLCommandQueue> _commands;
    id<MTLRenderPipelineState> _nv12, _resize;
    id<MTLFXSpatialScaler> _spatial;
    id<MTLTexture> _fxInput, _fxOutput;
    id<MTLComputePipelineState> _neural;
    id<MTLTexture> _luma2x;
    MTLSize _group;
    BOOL _nonuniform;
}

- (instancetype)initWithLayer:(CAMetalLayer *)layer mode:(NSInteger)mode width:(int)w height:(int)h {
    self = [super init];
    if (!self) return nil;
    // Mode 1 can also receive an already upscaled 420v image from VideoToolbox.
    if (mode < 1 || mode == 4 || mode > 5 || w <= 0 || h <= 0 || (w & 1) || (h & 1) || w > 8192 || h > 8192) return nil;
    if (mode != 1 && (MAX(w, h) > 1920 || MIN(w, h) > 1080)) return nil;
    id<MTLDevice> device = layer.device;
    _size = layer.drawableSize;
    if (!device || layer.pixelFormat != MTLPixelFormatBGRA8Unorm || layer.presentsWithTransaction ||
        !layer.allowsNextDrawableTimeout || !(_size.width >= 1 && _size.width <= 8192 &&
        _size.height >= 1 && _size.height <= 8192) || floor(_size.width) != _size.width ||
        floor(_size.height) != _size.height) return nil;
    if (mode == 2 && ![MTLFXSpatialScalerDescriptor supportsDevice:device]) return nil;
    _layer = layer;
    _w = (NSUInteger)w;
    _h = (NSUInteger)h;
    _mode = mode;
    _worker = dispatch_queue_create("duo.gpu.render", dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    // The caller uses successful construction as the signal to request an IDR.
    if (!_worker || ![self prepare:device]) return nil;
    return self;
}

- (void)dealloc {
    if (_cache) CFRelease(_cache);
}

- (BOOL)prepare:(id<MTLDevice>)device {
    _commands = [device newCommandQueue];
    if (!_commands || CVMetalTextureCacheCreate(NULL, NULL, device, NULL, &_cache) != kCVReturnSuccess || !_cache)
        return NO;
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:DuoDisplaySource options:nil error:&error];
    if (!lib) {
        NSLog(@"DuoGPU display MSL: %@", error);
        return NO;
    }
    _nv12 = DuoPipeline(device, lib, _mode == 5 ? @"duoCubic" : @"duoNV12");
    if (!_nv12) return NO;
    if (_mode == 1 || _mode == 5) return YES;
    if (_mode == 2) {
        MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
        d.inputWidth = _w;
        d.inputHeight = _h;
        d.outputWidth = 2 * _w;
        d.outputHeight = 2 * _h;
        d.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
        d.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        _spatial = [d newSpatialScalerWithDevice:device];
        if (!_spatial) return NO;
        _fxInput = DuoPrivateTexture(device, d.colorTextureFormat, _w, _h,
                                     _spatial.colorTextureUsage | MTLTextureUsageRenderTarget);
        _fxOutput = DuoPrivateTexture(device, d.outputTextureFormat, d.outputWidth, d.outputHeight,
                                      _spatial.outputTextureUsage | MTLTextureUsageShaderRead);
        _resize = DuoPipeline(device, lib, @"duoResize");
        return _fxInput && _fxOutput && _resize;
    }
    // The generated header is a complete, independent Metal compilation unit.
    NSString *source = DuoNeuralSource();
    if (!source.length) return NO;
    id<MTLLibrary> net = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLFunction> kernel = [net newFunctionWithName:@"duoNeural"];
    if (kernel) _neural = [device newComputePipelineStateWithFunction:kernel error:&error];
    if (!_neural) {
        NSLog(@"DuoGPU duoNeural: %@", error);
        return NO;
    }
    NSUInteger x = MIN(_neural.threadExecutionWidth, _neural.maxTotalThreadsPerThreadgroup);
    if (!x) return NO;
    NSUInteger rows = MIN(8u, _neural.maxTotalThreadsPerThreadgroup / x);
    _nonuniform = [device supportsFamily:MTLGPUFamilyApple4];
    if (!_nonuniform) {
        // Uniform groups must divide the input exactly. Don't depend on bounds checks in MSL.
        while (_w % x) --x;
        while (_h % rows) --rows;
    }
    _group = MTLSizeMake(x, rows, 1);
    _luma2x = DuoPrivateTexture(device, MTLPixelFormatR8Unorm, 2 * _w, 2 * _h,
                                MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
    return _luma2x != nil;
}

- (BOOL)encodeNeural:(id<MTLCommandBuffer>)cb luma:(id<MTLTexture>)y {
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!enc) return NO;
    [enc setComputePipelineState:_neural];
    [enc setTexture:y atIndex:0];
    [enc setTexture:_luma2x atIndex:1];
    if (_nonuniform) {
        [enc dispatchThreads:MTLSizeMake(_w, _h, 1) threadsPerThreadgroup:_group];
    } else {
        [enc dispatchThreadgroups:MTLSizeMake(_w / _group.width, _h / _group.height, 1)
            threadsPerThreadgroup:_group];
    }
    [enc endEncoding];
    return YES;
}

- (id<MTLCommandBuffer>)encodeY:(id<MTLTexture>)y uv:(id<MTLTexture>)uv params:(const DuoYUVParams *)params
                         number:(uint32_t)number presented:(void (^)(uint32_t, double))presented {
    id<MTLCommandBuffer> cb = [_commands commandBuffer];
    if (!cb) return nil;
    if (_mode == 2) {
        if (!DuoDraw(cb, _nv12, _fxInput, y, uv, params)) return nil;
        _spatial.colorTexture = _fxInput;
        _spatial.inputContentWidth = _w;
        _spatial.inputContentHeight = _h;
        _spatial.outputTexture = _fxOutput;
        [_spatial encodeToCommandBuffer:cb];
    } else if (_mode == 3) {
        if (![self encodeNeural:cb luma:y]) return nil;
        y = _luma2x;
    }
    // Acquire late. Only the final render pass touches the drawable (framebufferOnly is fine).
    id<CAMetalDrawable> drawable = [_layer nextDrawable];
    id<MTLTexture> target = drawable.texture;
    if (!target || target.device != _commands.device || target.pixelFormat != MTLPixelFormatBGRA8Unorm ||
        target.width != (NSUInteger)_size.width || target.height != (NSUInteger)_size.height) return nil;
    BOOL drawn = _mode == 2 ? DuoDraw(cb, _resize, target, _fxOutput, nil, NULL)
                            : DuoDraw(cb, _nv12, target, y, uv, params);
    if (!drawn) return nil;
    if (presented) {
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            double time = shown.presentedTime;
            if (isfinite(time) && time > 0) presented(number, time);
        }];
    }
    [cb presentDrawable:drawable];
    return cb;
}

- (BOOL)submit:(CVPixelBufferRef)image number:(uint32_t)number
    completion:(void (^)(BOOL, double, double))completion {
    if (!image || !completion || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(image) != _w || CVPixelBufferGetHeight(image) != _h ||
        CVPixelBufferGetPlaneCount(image) != 2 || CVPixelBufferGetWidthOfPlane(image, 0) != _w ||
        CVPixelBufferGetHeightOfPlane(image, 0) != _h || CVPixelBufferGetWidthOfPlane(image, 1) != _w / 2 ||
        CVPixelBufferGetHeightOfPlane(image, 1) != _h / 2) return NO;

    void (^presented)(uint32_t, double) = self.onPresented;
    CVPixelBufferRetain(image);
    dispatch_async(_worker, ^{
        @autoreleasepool {
            DuoYUVParams params;
            CVMetalTextureRef y = NULL, uv = NULL;
            id<MTLCommandBuffer> cb = nil;
            if (DuoReadYUV(image, &params) &&
                CVMetalTextureCacheCreateTextureFromImage(NULL, self->_cache, image, NULL, MTLPixelFormatR8Unorm,
                    self->_w, self->_h, 0, &y) == kCVReturnSuccess && y &&
                CVMetalTextureCacheCreateTextureFromImage(NULL, self->_cache, image, NULL, MTLPixelFormatRG8Unorm,
                    self->_w / 2, self->_h / 2, 1, &uv) == kCVReturnSuccess && uv) {
                id<MTLTexture> luma = CVMetalTextureGetTexture(y), chroma = CVMetalTextureGetTexture(uv);
                if (luma && chroma)
                    cb = [self encodeY:luma uv:chroma params:&params number:number presented:presented];
            }
            // Exactly one owner of the CV references: either the pre-commit failure
            // branch or Metal's completion handler. Presentation owns none of them.
            void (^finish)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> done) {
                (void)self; // Keep the cache, scaler and intermediate textures alive.
                if (y) CFRelease(y);
                if (uv) CFRelease(uv);
                CVPixelBufferRelease(image);
                BOOL ok = done && done.status == MTLCommandBufferStatusCompleted;
                double start = ok ? done.GPUStartTime : 0, end = ok ? done.GPUEndTime : 0;
                double ms = start > 0 && end >= start && isfinite(end) ? (end - start) * 1000.0 : 0;
                completion(ok, ms, 0);
            };
            if (cb) {
                [cb addCompletedHandler:finish];
                [cb commit];
            } else {
                finish(nil);
            }
        }
    });
    return YES;
}
@end
