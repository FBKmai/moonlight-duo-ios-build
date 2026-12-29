//
//  StreamView.h
//  Moonlight
//
//  Created by Cameron Gutman on 10/19/14.
//  Copyright (c) 2014 Moonlight Stream. All rights reserved.
//

#import "ControllerSupport.h"
#import "OnScreenControls.h"
#import "StreamConfiguration.h"

#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
#import "../Stream/DuoFlow.h"
#endif

@protocol UserInteractionDelegate <NSObject>

- (void) userInteractionBegan;
- (void) userInteractionEnded;

@end

#if TARGET_OS_TV
@interface StreamView : UIView <UITextFieldDelegate>
#else
@interface StreamView : UIView <UITextFieldDelegate, UIPointerInteractionDelegate>
#endif

#if !TARGET_OS_TV
@property (nonatomic, copy) NSString *duoFXText;
#endif
#if defined(DUO_METER) && DUO_METER && TARGET_OS_IOS && !TARGET_OS_MACCATALYST
#define DUO_METER_ACTIVE 1
@property (nonatomic, copy) void (^duoFXSample)(DXStamp stamp, unsigned skipped, int mode, int width, int height);
@property (nonatomic, copy) void (^duoMeterFrame)(uint32_t number, uint16_t host, uint64_t enqueue);
#else
#define DUO_METER_ACTIVE 0
#endif

- (void) setupStreamView:(ControllerSupport*)controllerSupport
     interactionDelegate:(id<UserInteractionDelegate>)interactionDelegate
                  config:(StreamConfiguration*)streamConfig;
- (void) showOnScreenControls;
- (OnScreenControlsLevel) getCurrentOscState;
- (CGSize) getVideoAreaSize;

#if !TARGET_OS_TV
- (void) updateCursorLocation:(CGPoint)location isMouse:(BOOL)isMouse;
#endif

@end
