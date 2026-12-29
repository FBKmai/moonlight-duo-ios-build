#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdint.h>

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(ios(16.0))
@interface DuoGPU : NSObject

- (instancetype)init NS_UNAVAILABLE;
// Synchronous setup on a dedicated non-UI, non-decoder queue. nil means unavailable.
// 1: bilinear, 2: MetalFX Spatial, 3: duoNeural, 5: cubic luma. Set layer.device and drawableSize first.
- (nullable instancetype)initWithLayer:(CAMetalLayer *)layer mode:(NSInteger)mode
                                width:(int)w height:(int)h;

// Set on the submitter's serial queue. Snapshotted per frame; may arrive after teardown.
// Positive MTLDrawable.presentedTime only, on a Metal callback thread, not a fence.
@property (nonatomic, copy, nullable) void (^onPresented)(uint32_t number, double presentedSeconds);

// One frame in flight. NO: no callbacks. YES: completion exactly once, on preparation
// failure or GPU completion, never waiting for presentation. Its third argument is 0.
- (BOOL)submit:(CVPixelBufferRef)image number:(uint32_t)number
    completion:(void (^)(BOOL ok, double gpuMS, double presentedSeconds))completion;
@end

NS_ASSUME_NONNULL_END
