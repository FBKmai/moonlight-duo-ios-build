//
//  SettingsViewController.m
//  Moonlight
//
//  Created by Diego Waxemberg on 10/27/14.
//  Copyright (c) 2014 Moonlight Stream. All rights reserved.
//

#import "SettingsViewController.h"
#import "TemporarySettings.h"
#import "DataManager.h"
#import "Utils.h"

#import <VideoToolbox/VideoToolbox.h>
#import <AVFoundation/AVFoundation.h>

enum {
    RESOLUTION_TABLE_SIZE = 7,
    RESOLUTION_TABLE_SAFE_AREA_INDEX = 4,
    RESOLUTION_TABLE_FULL_INDEX = 5,
    RESOLUTION_TABLE_CUSTOM_INDEX = RESOLUTION_TABLE_SIZE - 1,
};

@implementation SettingsViewController {
    NSArray<NSNumber *> *_fpsValues;
    NSInteger _bitrate;
    NSInteger _lastSelectedResolutionIndex;
    CGSize _duoPresetSize;
    BOOL _safeAreaPadded;
    CGSize _resolutionTable[RESOLUTION_TABLE_SIZE];
    CGSize _lastWindowSize;
    UIEdgeInsets _lastWindowSafeAreaInsets;
    CGFloat _lastWindowNativeScale;
    NSMutableArray<NSNumber*>* _codecSegmentValues;
}

@dynamic overrideUserInterfaceStyle;

static const int bitrateTable[] = {
    500,
    1000,
    1500,
    1750,
    2000,
    2500,
    3000,
    4000,
    5000,
    6000,
    7000,
    8000,
    9000,
    10000,
    12000,
    15000,
    18000,
    20000,
    30000,
    35000,
    40000,
    50000,
    60000,
    70000,
    80000,
    100000,
    120000,
    150000,
};

-(int)getSliderValueForBitrate:(NSInteger)bitrate {
    int i;
    
    for (i = 0; i < (sizeof(bitrateTable) / sizeof(*bitrateTable)); i++) {
        if (bitrate <= bitrateTable[i]) {
            return i;
        }
    }
    
    // Return the last entry in the table
    return i - 1;
}

- (UIWindow *)activeWindow {
    UIWindow *window = self.view.window ?: ((AppDelegate *)[UIApplication sharedApplication].delegate).window;
    if (window == nil) {
        for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
            if ([scene isKindOfClass:[UIWindowScene class]]) {
                UIWindowScene *windowScene = (UIWindowScene*)scene;
                window = windowScene.keyWindow ?: windowScene.windows.firstObject;
                if (window != nil) {
                    break;
                }
            }
        }
    }
    return window;
}

// The safe area and full screen resolutions depend on the display we're
// shown on, which can change while we're alive (like when an iPhone Duo is
// folded or unfolded), so we recompute them whenever our window metrics change.
- (BOOL)updateDisplayResolutions {
    UIWindow *window = [self activeWindow];
    if (window == nil) {
        return NO;
    }

    CGSize windowSize = window.bounds.size;
    UIEdgeInsets safeInsets = window.safeAreaInsets;
    CGFloat nativeScale = (window.windowScene.screen ?: window.screen).nativeScale;
    if (CGSizeEqualToSize(windowSize, _lastWindowSize) &&
        UIEdgeInsetsEqualToEdgeInsets(safeInsets, _lastWindowSafeAreaInsets) &&
        nativeScale == _lastWindowNativeScale) {
        return NO;
    }

    _lastWindowSize = windowSize;
    _lastWindowSafeAreaInsets = safeInsets;
    _lastWindowNativeScale = nativeScale;

    _resolutionTable[RESOLUTION_TABLE_SAFE_AREA_INDEX] = [Utils getDisplayResolutionForWindow:window safeArea:YES];
    _resolutionTable[RESOLUTION_TABLE_FULL_INDEX] = [Utils getDisplayResolutionForWindow:window safeArea:NO];
    return YES;
}

- (void)refreshDisplayResolutions {
    NSInteger selectedResolution = [self.resolutionSelector selectedSegmentIndex];
    BOOL lastSegmentSelected = selectedResolution + 1 == [self.resolutionSelector numberOfSegments];
    if ([self updateDisplayResolutions] && !lastSegmentSelected &&
        (selectedResolution == RESOLUTION_TABLE_SAFE_AREA_INDEX || selectedResolution == RESOLUTION_TABLE_FULL_INDEX)) {
        [self updateResolutionDisplayViewText];
    }
}

// This view is rooted at a ScrollView. To make it scrollable,
// we'll update content size here.
-(void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    [self refreshDisplayResolutions];

    CGFloat highestViewY = 0;
    
    // Enumerate the scroll view's subviews looking for the
    // highest view Y value to set our scroll view's content
    // size.
    for (UIView* view in self.scrollView.subviews) {
        // UIScrollViews have 2 default child views
        // which represent the horizontal and vertical scrolling
        // indicators. Ignore any views we don't recognize.
        if (![view isKindOfClass:[UILabel class]] &&
            ![view isKindOfClass:[UISegmentedControl class]] &&
            ![view isKindOfClass:[UISlider class]]) {
            continue;
        }
        
        CGFloat currentViewY = view.frame.origin.y + view.frame.size.height;
        if (currentViewY > highestViewY) {
            highestViewY = currentViewY;
        }
    }
    
    // Add a bit of padding so the view doesn't end right at the button of the display
    self.scrollView.contentSize = CGSizeMake(self.scrollView.contentSize.width,
                                             highestViewY + 20);
}

// Adjust the subviews for the safe area on the iPhone X.
- (void)viewSafeAreaInsetsDidChange {
    [super viewSafeAreaInsetsDidChange];
    
    // HACK: The official safe area is much too large for our purposes
    // so we'll just use the presence of any safe area to indicate we should
    // pad by 20. The safe area can change many times (like when an iPhone Duo
    // is folded or unfolded), so only pad once and remove it when not needed.
    BOOL needsPadding = self.view.safeAreaInsets.left >= 20 || self.view.safeAreaInsets.right >= 20;
    if (needsPadding != _safeAreaPadded) {
        for (UIView* view in self.view.subviews) {
            view.frame = CGRectOffset(view.frame, needsPadding ? 20 : -20, 0);
        }
        _safeAreaPadded = needsPadding;
    }

    [self refreshDisplayResolutions];
}

- (BOOL)isCustomResolution:(CGSize)res {
    if (res.width <= 0 || res.height <= 0) {
        return NO;
    }

    // Only compare against the fixed resolutions, since a custom resolution
    // can match the display-dependent ones on some displays but not others
    for (int i = 0; i < RESOLUTION_TABLE_SAFE_AREA_INDEX; i++) {
        if (res.width == _resolutionTable[i].width && res.height == _resolutionTable[i].height) {
            return NO;
        }
    }
    
    return YES;
}

// Older versions saved the safe area and full screen resolutions as the size of
// the display they were chosen on, computed from the window size and UI scale.
- (BOOL)isLegacyDisplayResolution:(CGSize)res safeArea:(BOOL)safeArea {
    UIWindow *window = [self activeWindow];
    CGFloat width = window.frame.size.width;
    if (safeArea) {
        width -= window.safeAreaInsets.left + window.safeAreaInsets.right;
    }
    return window != nil &&
        (NSInteger)res.width == (NSInteger)(width * window.screen.scale) &&
        (NSInteger)res.height == (NSInteger)(window.frame.size.height * window.screen.scale);
}

- (void)viewDidLoad {
    [super viewDidLoad];

    // Always run settings in dark mode because we want the light fonts
    self.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    
    DataManager* dataMan = [[DataManager alloc] init];
    TemporarySettings* currentSettings = [dataMan getSettings];
    
    // Ensure we pick a bitrate that falls exactly onto a slider notch
    _bitrate = bitrateTable[[self getSliderValueForBitrate:[currentSettings.bitrate intValue]]];

    self.resolutionDisplayView.layer.cornerRadius = 10;
    self.resolutionDisplayView.clipsToBounds = YES;
    UITapGestureRecognizer *resolutionDisplayViewTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(resolutionDisplayViewTapped:)];
    [self.resolutionDisplayView addGestureRecognizer:resolutionDisplayViewTap];
    
    _resolutionTable[0] = CGSizeMake(640, 360);
    _resolutionTable[1] = CGSizeMake(1280, 720);
    _resolutionTable[2] = CGSizeMake(1920, 1080);
    _resolutionTable[3] = CGSizeMake(3840, 2160);
    [self updateDisplayResolutions]; // safe area and full screen

    CGSize savedRes = CGSizeMake([currentSettings.width integerValue], [currentSettings.height integerValue]);

    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    CGSize manual = CGSizeFromString([defaults stringForKey:@"DuoScaleManualSize"] ?: @"");
    CGSize preset = CGSizeFromString([defaults stringForKey:@"DuoScalePresetSize"] ?: @"");
    BOOL fixedCustom = currentSettings.resolutionMode == RESOLUTION_MODE_FIXED && [self isCustomResolution:savedRes];
    BOOL fromPreset = fixedCustom && CGSizeEqualToSize(savedRes, preset);
    // Only apply the old display-size migration to untagged dimensions.
    BOOL migrate = fixedCustom && !fromPreset && !CGSizeEqualToSize(savedRes, manual);
    BOOL legacyFull = migrate && [self isLegacyDisplayResolution:savedRes safeArea:NO];
    BOOL legacySafeArea = migrate && !legacyFull && [self isLegacyDisplayResolution:savedRes safeArea:YES];
    _duoPresetSize = fromPreset ? savedRes : CGSizeZero;
    if (fixedCustom && !fromPreset && ((!legacyFull && !legacySafeArea) || manual.width == 0)) {
        // An untagged legacy display match is ambiguous. Keep a recoverable
        // copy if there is no prior manual entry, but keep the dynamic mode.
        manual = savedRes;
    }
    _resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX] = manual;

    NSInteger resolution = 1;
    if (currentSettings.resolutionMode == RESOLUTION_MODE_SAFE_AREA || legacySafeArea) {
        resolution = RESOLUTION_TABLE_SAFE_AREA_INDEX;
    }
    else if (currentSettings.resolutionMode == RESOLUTION_MODE_FULL || legacyFull) {
        resolution = RESOLUTION_TABLE_FULL_INDEX;
    }
    else if (fixedCustom) {
        resolution = RESOLUTION_TABLE_CUSTOM_INDEX;
    }
    else {
        for (int i = 0; i < RESOLUTION_TABLE_SAFE_AREA_INDEX; i++) {
            if ((int) _resolutionTable[i].height == [currentSettings.height intValue]
                && (int) _resolutionTable[i].width == [currentSettings.width intValue]) {
                resolution = i;
                break;
            }
        }
    }

    // Both storyboards start with 30/60/120. Build the labels and the
    // persisted numeric mapping together, never reinterpret an old 120 as 90.
    UIWindow *window = [self activeWindow];
    UIScreen *screen = window.windowScene.screen ?: window.screen ?: [UIScreen mainScreen];
    NSInteger maxFPS = screen.maximumFramesPerSecond;
    _fpsValues = maxFPS >= 120 ? @[@30, @60, @90, @120] :
                 maxFPS >= 90 ? @[@30, @60, @90] : @[@30, @60];
    [self.framerateSelector removeAllSegments];
    for (NSNumber *fps in _fpsValues) {
        [self.framerateSelector insertSegmentWithTitle:[NSString stringWithFormat:@"%@ FPS", fps]
                                              atIndex:self.framerateSelector.numberOfSegments animated:NO];
    }
    NSUInteger framerate = [_fpsValues indexOfObject:(currentSettings.framerate ?: @60)];
    if (framerate == NSNotFound) {
        framerate = 1; // Safe default for an unsupported saved rate
    }

    // Disable codec selector segments for unsupported codecs
    _codecSegmentValues = [@[@(CODEC_PREF_H264), @(CODEC_PREF_HEVC), @(CODEC_PREF_AV1), @(CODEC_PREF_AUTO)] mutableCopy];
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)) {
        [self.codecSelector removeSegmentAtIndex:2 animated:NO];
        [_codecSegmentValues removeObjectAtIndex:2];
    }
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) {
        [self.codecSelector removeSegmentAtIndex:1 animated:NO];
        [_codecSegmentValues removeObjectAtIndex:1];

        // Only enable the 4K option for "recent" devices. We'll judge that by whether
        // they support HEVC decoding (A9 or later).
        [self.resolutionSelector setEnabled:NO forSegmentAtIndex:3];
    }
    NSUInteger codecSegmentIndex = [_codecSegmentValues indexOfObject:@(currentSettings.preferredCodec)];
    if (codecSegmentIndex == NSNotFound) {
        codecSegmentIndex = self.codecSelector.numberOfSegments - 1;
    }
    [self.codecSelector setSelectedSegmentIndex:codecSegmentIndex];
    
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) || !(AVPlayer.availableHDRModes & AVPlayerHDRModeHDR10)) {
        [self.hdrSelector removeAllSegments];
        [self.hdrSelector insertSegmentWithTitle:@"Unsupported on this device" atIndex:0 animated:NO];
        [self.hdrSelector setEnabled:NO];
    }
    else {
        [self.hdrSelector setSelectedSegmentIndex:currentSettings.enableHdr ? 1 : 0];
    }
    
    [self.videoScalingSelector setSelectedSegmentIndex:currentSettings.videoScalingMode];
    [self.touchModeSelector setSelectedSegmentIndex:currentSettings.absoluteTouchMode ? 1 : 0];
    [self.touchModeSelector addTarget:self action:@selector(touchModeChanged) forControlEvents:UIControlEventValueChanged];
    [self.statsOverlaySelector setSelectedSegmentIndex:currentSettings.statsOverlay ? 1 : 0];
    [self.optimizeSettingsSelector setSelectedSegmentIndex:currentSettings.optimizeGames ? 1 : 0];
    [self.framePacingSelector setSelectedSegmentIndex:currentSettings.useFramePacing ? 1 : 0];
    [self.multiControllerSelector setSelectedSegmentIndex:currentSettings.multiController ? 1 : 0];
    [self.swapABXYButtonsSelector setSelectedSegmentIndex:currentSettings.swapABXYButtons ? 1 : 0];
    [self.audioOnPCSelector setSelectedSegmentIndex:currentSettings.playAudioOnPC ? 1 : 0];
    NSInteger onscreenControls = [currentSettings.onscreenControls integerValue];
    _lastSelectedResolutionIndex = resolution;
    [self.resolutionSelector setSelectedSegmentIndex:resolution];
    [self.resolutionSelector addTarget:self action:@selector(newResolutionChosen) forControlEvents:UIControlEventValueChanged];
    [self.framerateSelector setSelectedSegmentIndex:framerate];
    [self.framerateSelector addTarget:self action:@selector(updateBitrate) forControlEvents:UIControlEventValueChanged];
    [self.onscreenControlSelector setSelectedSegmentIndex:onscreenControls];
    [self.onscreenControlSelector setEnabled:!currentSettings.absoluteTouchMode];
    self.bitrateLabel.userInteractionEnabled = YES;
    self.bitrateLabel.accessibilityHint = @"轻点打开 Duo 快速档位";
    self.bitrateLabel.accessibilityTraits |= UIAccessibilityTraitButton;
    [self.bitrateLabel addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(duoMenu:)]];
    [self.bitrateSlider setMinimumValue:0];
    [self.bitrateSlider setMaximumValue:(sizeof(bitrateTable) / sizeof(*bitrateTable)) - 1];
    [self.bitrateSlider setValue:[self getSliderValueForBitrate:_bitrate] animated:YES];
    [self.bitrateSlider addTarget:self action:@selector(bitrateSliderMoved) forControlEvents:UIControlEventValueChanged];
    [self updateBitrateText];
    [self updateResolutionDisplayViewText];
}

- (void)duoChooseFX {
    NSArray *names = @[@"关闭 · 原版 AV", @"对照 · Metal 双线性", @"MetalFX · 空间缩放", @"Duo AI · 本机超分", @"Apple AI · 视频超分", @"对照 · 双三次亮度", @"按分辨率 · 720/900 AI，1080 双三次"];
    UIAlertController *sheet = [UIAlertController alertControllerWithTitle:@"显示方式 · 独立开关"
        message:@"下次连接生效。仅 8 位 SDR，按分辨率仅适用 HEVC 60/90；Apple AI 需系统 26+ 且支持该倍率。失败回到原版，详见统计。"
        preferredStyle:UIAlertControllerStyleAlert];
    NSInteger active = [NSUserDefaults.standardUserDefaults integerForKey:@"DuoFXMode"];
    for (NSInteger i = 0; i < (NSInteger)names.count; i++) {
        NSString *name = i == active ? [@"✓ " stringByAppendingString:names[i]] : names[i];
        [sheet addAction:[UIAlertAction actionWithTitle:name style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [NSUserDefaults.standardUserDefaults setInteger:i forKey:@"DuoFXMode"];
        }]];
    }
    [sheet addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:sheet animated:YES completion:nil];
}

- (CGSize)duoChosenCustomSize {
    return _duoPresetSize.width > 0 ? _duoPresetSize : _resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX];
}

- (NSInteger)duoScreenFPS {
    UIWindow *window = [self activeWindow];
    UIScreen *screen = window.windowScene.screen ?: window.screen ?: [UIScreen mainScreen];
    return screen.maximumFramesPerSecond;
}

- (void)duoAddPresets:(NSArray<NSArray *> *)options toMenu:(UIAlertController *)menu {
    NSUInteger codec = [_codecSegmentValues indexOfObject:@(CODEC_PREF_HEVC)];
    for (NSArray *option in options) {
        NSUInteger fps = [_fpsValues indexOfObject:option[1]];
        if (fps == NSNotFound || codec == NSNotFound || [option[1] integerValue] > [self duoScreenFPS]) continue;
        [menu addAction:[UIAlertAction actionWithTitle:option[0] style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            if ([option[1] integerValue] > [self duoScreenFPS]) return;
            self->_duoPresetSize = CGSizeZero;
            int h = option.count > 4 ? [option[4] intValue] : 1080;
            NSInteger index = h == 720 ? 1 : 2;
            // A sixth field supplies the host's inner-display width, independent
            // of the current window (which might be the folded outer screen).
            if (option.count > 5 || h == 900 || h == 1440) {
                int w = option.count > 5 ? [option[5] intValue] : h * 16 / 9;
                self->_duoPresetSize = CGSizeMake(w, h);
                index = self.resolutionSelector.numberOfSegments - 1;
            }
            self.resolutionSelector.selectedSegmentIndex = index;
            self->_lastSelectedResolutionIndex = index;
            self.framerateSelector.selectedSegmentIndex = fps;
            self.videoScalingSelector.selectedSegmentIndex = VIDEO_SCALING_FIT;
            self.codecSelector.selectedSegmentIndex = codec;
            self.hdrSelector.selectedSegmentIndex = 0;
            self->_bitrate = [option[2] integerValue];
            [self.bitrateSlider setValue:[self getSliderValueForBitrate:self->_bitrate] animated:NO];
            [[NSUserDefaults standardUserDefaults] setBool:[option[3] boolValue] forKey:@"DuoSmallPackets"];
            [self updateResolutionDisplayViewText];
            [self updateBitrateText];
            [self saveSettings];
        }]];
    }
}

- (void)duoPresentScaleMenu {
    BOOL hevc = [_codecSegmentValues indexOfObject:@(CODEC_PREF_HEVC)] != NSNotFound;
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:@"5G 分辨率 · 小包对照"
        message:hevc ? @"Fit · HEVC · SDR，重连生效。同一目标码率不代表实际流量相同，请看手机计数。"
                     : @"此设备不支持 HEVC 硬解，试验档不可用。"
        preferredStyle:UIAlertControllerStyleAlert];
    NSArray<NSArray *> *options = @[
        @[@"720p60 · 1.75 Mbps", @60, @1750, @YES, @720],
        @[@"900p60 · 1.75 Mbps", @60, @1750, @YES, @900],
        @[@"1080p60 · 1.75 Mbps", @60, @1750, @YES, @1080],
        @[@"720p90 · 1.75 Mbps", @90, @1750, @YES, @720],
        @[@"900p90 · 1.75 Mbps", @90, @1750, @YES, @900],
        @[@"1080p90 · 1.75 Mbps", @90, @1750, @YES, @1080],
        @[@"720p60 · 2 Mbps", @60, @2000, @YES, @720],
        @[@"900p60 · 2 Mbps", @60, @2000, @YES, @900],
        @[@"1080p60 · 2 Mbps", @60, @2000, @YES, @1080]
    ];
    [self duoAddPresets:options toMenu:menu];

    // A selected Custom segment cannot be tapped again to open its editor.
    CGSize manual = _resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX];
    NSInteger custom = self.resolutionSelector.numberOfSegments - 1;
    if (manual.width > 0 && manual.height > 0 &&
            (_duoPresetSize.width > 0 || self.resolutionSelector.selectedSegmentIndex != custom)) {
        NSString *title = [NSString stringWithFormat:@"恢复自定义 · %ld×%ld", (long)manual.width, (long)manual.height];
        [menu addAction:[UIAlertAction actionWithTitle:title style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            self->_duoPresetSize = CGSizeZero;
            self.resolutionSelector.selectedSegmentIndex = custom;
            self->_lastSelectedResolutionIndex = custom;
            [self updateResolutionDisplayViewText];
            [self saveSettings];
        }]];
    }
    [menu addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:menu animated:YES completion:nil];
}

// Local settings only; changing a preset never renegotiates a running session.
- (void)duoPresentMenu:(BOOL)more {
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:more ? @"Duo · 单项对照" : @"Duo · 下次连接生效"
        message:more ? @"未标分辨率为 1080p。小包增加包率，掉帧请关。60→120 取帧需关帧平滑。"
                     : @"内屏档需电脑和游戏也用 1536×1080。16:9 电脑选日常均衡。等比显示，切档重连。"
        preferredStyle:UIAlertControllerStyleAlert];
    NSArray<NSArray *> *options = more ? @[
        @[@"AI 对照 · 720p60 / 2 Mbps", @60, @2000, @NO, @720],
        @[@"AI 小包 · 720p60 / 2 Mbps", @60, @2000, @YES, @720],
        @[@"5G 小包 · 60 / 1.75 Mbps", @60, @1750, @YES],
        @[@"5G 小包 · 60 / 1.5 Mbps", @60, @1500, @YES],
        @[@"高帧下探 · 90 / 5 Mbps", @90, @5000, @NO],
        @[@"交集测试 · 90 / 1.75 Mbps", @90, @1750, @YES],
        @[@"阶梯 · 720p60 / 2.5 Mbps", @60, @2500, @NO, @720],
        @[@"阶梯 · 900p60 / 4 Mbps", @60, @4000, @NO, @900],
        @[@"阶梯 · 900p120 / 7 Mbps", @120, @7000, @NO, @900],
        @[@"阶梯 · 1080p120 / 12 Mbps", @120, @12000, @NO, @1080],
        @[@"局域网 · 1440p120 / 35 Mbps", @120, @35000, @NO, @1440]
    ] : @[
        @[@"Duo 内屏 · 1536×1080 60 / 8 Mbps", @60, @8000, @NO, @1080, @1536],
        @[@"Duo 内屏 · 1536×1080 90 / 12 Mbps", @90, @12000, @NO, @1080, @1536],
        @[@"日常均衡 · 60 / 5 Mbps", @60, @5000, @NO],
        @[@"外网高帧 · 90 / 6 Mbps", @90, @6000, @NO],
        @[@"高帧清晰 · 90 / 7 Mbps", @90, @7000, @NO],
        @[@"5G 对照 · 60 / 2 Mbps", @60, @2000, @NO],
        @[@"5G 小包 · 60 / 2 Mbps", @60, @2000, @YES],
        @[@"5G 清晰 · 60 / 3 Mbps", @60, @3000, @NO]
    ];
    [self duoAddPresets:options toMenu:menu];
    if (!more) {
        [menu addAction:[UIAlertAction actionWithTitle:@"5G 分辨率 · 小包对照" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [self duoPresentScaleMenu];
        }]];
        [menu addAction:[UIAlertAction actionWithTitle:@"显示方式 · AI / MetalFX / 关闭" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [self duoChooseFX];
        }]];
        [menu addAction:[UIAlertAction actionWithTitle:@"更多对照 · 取帧 / 小包 / 画幅" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [self duoPresentMenu:YES];
        }]];
    } else {
        BOOL detailed = [NSUserDefaults.standardUserDefaults boolForKey:@"DuoDetailedStats"];
        [menu addAction:[UIAlertAction actionWithTitle:(detailed ? @"统计栏 · 改为精简" : @"统计栏 · 显示完整数据")
                                              style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [NSUserDefaults.standardUserDefaults setBool:!detailed forKey:@"DuoDetailedStats"];
        }]];
        BOOL fast = [NSUserDefaults.standardUserDefaults boolForKey:@"DuoFastPoll"];
        [menu addAction:[UIAlertAction actionWithTitle:(fast ? @"关闭 60→120 取帧" : @"60→120 取帧（需关帧平滑）")
            style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
                [NSUserDefaults.standardUserDefaults setBool:!fast forKey:@"DuoFastPoll"];
            }]];
        BOOL small = [[NSUserDefaults standardUserDefaults] boolForKey:@"DuoSmallPackets"];
        [menu addAction:[UIAlertAction actionWithTitle:(small ? @"只关小包（原版封包）" : @"只开小包（1–2.5 Mbps）")
            style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
                [[NSUserDefaults standardUserDefaults] setBool:!small forKey:@"DuoSmallPackets"];
                [self updateBitrateText];
            }]];
    }
    [menu addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:menu animated:YES completion:nil];
}

- (void)duoMenu:(UITapGestureRecognizer *)sender {
    if (self.presentedViewController || sender.state != UIGestureRecognizerStateEnded) return;
    [self duoPresentMenu:NO];
}

- (void) touchModeChanged {
    // Disable on-screen controls in absolute touch mode
    [self.onscreenControlSelector setEnabled:[self.touchModeSelector selectedSegmentIndex] == 0];
}

- (void) updateBitrate {
    NSInteger fps = [self getChosenFrameRate];
    NSInteger width = [self getChosenStreamWidth];
    NSInteger height = [self getChosenStreamHeight];
    NSInteger defaultBitrate;
    
    // This logic is shamelessly stolen from Moonlight Qt:
    // https://github.com/moonlight-stream/moonlight-qt/blob/master/app/settings/streamingpreferences.cpp
    
    // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
    // bitrate increase for frame rate once we get to values that high.
    float frameRateFactor = (fps <= 60 ? fps : (sqrtf(fps / 60.f) * 60.f)) / 30.f;

    // TODO: Collect some empirical data to see if these defaults make sense.
    // We're just using the values that the Shield used, as we have for years.
    struct {
        NSInteger pixels;
        int factor;
    } resTable[] = {
        { 640 * 360, 1 },
        { 854 * 480, 2 },
        { 1280 * 720, 5 },
        { 1920 * 1080, 10 },
        { 2560 * 1440, 20 },
        { 3840 * 2160, 40 },
        { -1, -1 }
    };

    // Calculate the resolution factor by linear interpolation of the resolution table
    float resolutionFactor;
    NSInteger pixels = width * height;
    for (int i = 0;; i++) {
        if (pixels == resTable[i].pixels) {
            // We can bail immediately for exact matches
            resolutionFactor = resTable[i].factor;
            break;
        }
        else if (pixels < resTable[i].pixels) {
            if (i == 0) {
                // Never go below the lowest resolution entry
                resolutionFactor = resTable[i].factor;
            }
            else {
                // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                resolutionFactor = ((float)(pixels - resTable[i-1].pixels) / (resTable[i].pixels - resTable[i-1].pixels)) * (resTable[i].factor - resTable[i-1].factor) + resTable[i-1].factor;
            }
            break;
        }
        else if (resTable[i].pixels == -1) {
            // Never go above the highest resolution entry
            resolutionFactor = resTable[i-1].factor;
            break;
        }
    }

    defaultBitrate = round(resolutionFactor * frameRateFactor) * 1000;
    _bitrate = MIN(defaultBitrate, 100000);
    [self.bitrateSlider setValue:[self getSliderValueForBitrate:_bitrate] animated:YES];
    
    [self updateBitrateText];
}

- (void) newResolutionChosen {
    BOOL lastSegmentSelected = [self.resolutionSelector selectedSegmentIndex] + 1 == [self.resolutionSelector numberOfSegments];
    if (lastSegmentSelected) {
        [self promptCustomResolutionDialog];
    }
    else {
        _duoPresetSize = CGSizeZero;
        [self updateBitrate];
        [self updateResolutionDisplayViewText];
        _lastSelectedResolutionIndex = [self.resolutionSelector selectedSegmentIndex];
    }
}

- (void) promptCustomResolutionDialog {
    UIAlertController *alertController = [UIAlertController alertControllerWithTitle:@"Enter Custom Resolution" message:nil preferredStyle:UIAlertControllerStyleAlert];

    [alertController addTextFieldWithConfigurationHandler:^(UITextField *textField) {
        textField.placeholder = @"Video Width";
        textField.clearButtonMode = UITextFieldViewModeWhileEditing;
        textField.keyboardType = UIKeyboardTypeNumberPad;
        
        if (self->_resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX].width == 0) {
            textField.text = @"";
        }
        else {
            textField.text = [NSString stringWithFormat:@"%d", (int) self->_resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX].width];
        }
    }];

    [alertController addTextFieldWithConfigurationHandler:^(UITextField *textField) {
        textField.placeholder = @"Video Height";
        textField.clearButtonMode = UITextFieldViewModeWhileEditing;
        textField.keyboardType = UIKeyboardTypeNumberPad;
        
        if (self->_resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX].height == 0) {
            textField.text = @"";
        }
        else {
            textField.text = [NSString stringWithFormat:@"%d", (int) self->_resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX].height];
        }
    }];

    [alertController addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        NSArray * textfields = alertController.textFields;
        UITextField *widthField = textfields[0];
        UITextField *heightField = textfields[1];
        
        long width = [widthField.text integerValue];
        long height = [heightField.text integerValue];
        if (width <= 0 || height <= 0) {
            // Restore the previous selection
            [self.resolutionSelector setSelectedSegmentIndex:self->_lastSelectedResolutionIndex];
            return;
        }
        
        // H.264 maximum
        int maxResolutionDimension = 4096;
        if (VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) {
            // HEVC maximum
            maxResolutionDimension = 8192;
        }
        
        // Cap to maximum valid dimensions
        width = MIN(width, maxResolutionDimension);
        height = MIN(height, maxResolutionDimension);
        
        // Cap to minimum valid dimensions
        width = MAX(width, 256);
        height = MAX(height, 256);

        // Video encoders require even dimensions
        width &= ~1;
        height &= ~1;

        self->_duoPresetSize = CGSizeZero;
        self->_resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX] = CGSizeMake(width, height);
        [self updateBitrate];
        [self updateResolutionDisplayViewText];
        self->_lastSelectedResolutionIndex = [self.resolutionSelector selectedSegmentIndex];
        [self saveSettings];
        
        UIAlertController *alertController = [UIAlertController alertControllerWithTitle:@"Custom Resolution Selected" message: @"Custom resolutions are not officially supported by GeForce Experience, so it will not set your host display resolution. You will need to set it manually while in game.\n\nResolutions that are not supported by your client or host PC may cause streaming errors." preferredStyle:UIAlertControllerStyleAlert];
        [alertController addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
        [self presentViewController:alertController animated:YES completion:nil];
    }]];

    [alertController addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *action) {
        // Restore the previous selection
        [self.resolutionSelector setSelectedSegmentIndex:self->_lastSelectedResolutionIndex];
    }]];

    [self presentViewController:alertController animated:YES completion:nil];
}

- (void)resolutionDisplayViewTapped:(UITapGestureRecognizer *)sender {
    NSURL *url = [NSURL URLWithString:@"https://moonlight-stream.org/custom-resolution"];
    if ([[UIApplication sharedApplication] canOpenURL:url]) {
        [[UIApplication sharedApplication] openURL:url options:@{} completionHandler:nil];
    }
}

- (void) updateResolutionDisplayViewText {
    NSInteger width = [self getChosenStreamWidth];
    NSInteger height = [self getChosenStreamHeight];
    CGFloat viewFrameWidth = self.resolutionDisplayView.frame.size.width;
    CGFloat viewFrameHeight = self.resolutionDisplayView.frame.size.height;
    CGFloat padding = 10;
    CGFloat fontSize = [UIFont smallSystemFontSize];
    
    for (UIView *subview in self.resolutionDisplayView.subviews) {
        [subview removeFromSuperview];
    }
    UILabel *label1 = [[UILabel alloc] init];
    label1.text = @"Set PC/Game resolution: ";
    label1.font = [UIFont systemFontOfSize:fontSize];
    [label1 sizeToFit];
    label1.frame = CGRectMake(padding, (viewFrameHeight - label1.frame.size.height) / 2, label1.frame.size.width, label1.frame.size.height);

    UILabel *label2 = [[UILabel alloc] init];
    label2.text = [NSString stringWithFormat:@"%ld x %ld", (long)width, (long)height];
    [label2 sizeToFit];
    label2.frame = CGRectMake(viewFrameWidth - label2.frame.size.width - padding, (viewFrameHeight - label2.frame.size.height) / 2, label2.frame.size.width, label2.frame.size.height);

    [self.resolutionDisplayView addSubview:label1];
    [self.resolutionDisplayView addSubview:label2];
}

- (void) bitrateSliderMoved {
    assert(self.bitrateSlider.value < (sizeof(bitrateTable) / sizeof(*bitrateTable)));
    _bitrate = bitrateTable[(int)self.bitrateSlider.value];
    [self updateBitrateText];
}

- (void) updateBitrateText {
    // Display bitrate in Mbps
    self.bitrateLabel.adjustsFontSizeToFitWidth = YES;
    self.bitrateLabel.text = [NSString stringWithFormat:@"%@ %.2f Mbps ▾",
        [[NSUserDefaults standardUserDefaults] boolForKey:@"DuoSmallPackets"] ? @"Duo*" : @"Duo", _bitrate / 1000.];
}

- (NSInteger) getChosenFrameRate {
    NSInteger index = self.framerateSelector.selectedSegmentIndex;
    return index >= 0 && (NSUInteger)index < _fpsValues.count ? _fpsValues[index].integerValue : 60;
}

- (uint32_t) getChosenCodecPreference {
    NSInteger selectedIndex = self.codecSelector.selectedSegmentIndex;
    if (selectedIndex >= 0 && (NSUInteger)selectedIndex < _codecSegmentValues.count) {
        return [_codecSegmentValues[selectedIndex] unsignedIntValue];
    }
    return CODEC_PREF_AUTO;
}

- (NSInteger) getChosenStreamHeight {
    // because the 4k resolution can be removed
    BOOL lastSegmentSelected = [self.resolutionSelector selectedSegmentIndex] + 1 == [self.resolutionSelector numberOfSegments];
    if (lastSegmentSelected) {
        return [self duoChosenCustomSize].height;
    }

    return _resolutionTable[[self.resolutionSelector selectedSegmentIndex]].height;
}

- (NSInteger) getChosenStreamWidth {
    // because the 4k resolution can be removed
    BOOL lastSegmentSelected = [self.resolutionSelector selectedSegmentIndex] + 1 == [self.resolutionSelector numberOfSegments];
    if (lastSegmentSelected) {
        return [self duoChosenCustomSize].width;
    }

    return _resolutionTable[[self.resolutionSelector selectedSegmentIndex]].width;
}

- (void) saveSettings {
    // Don't save the provisional segment while editing Custom.
    if (self.resolutionSelector.selectedSegmentIndex != _lastSelectedResolutionIndex) return;
    DataManager* dataMan = [[DataManager alloc] init];
    NSInteger framerate = [self getChosenFrameRate];
    NSInteger height = [self getChosenStreamHeight];
    NSInteger width = [self getChosenStreamWidth];

    // Track whether the user chose a dynamic display-matching mode so it follows
    // whichever display the stream starts on without overwriting width/height
    ResolutionMode resolutionMode = RESOLUTION_MODE_FIXED;
    NSInteger selectedResolution = [self.resolutionSelector selectedSegmentIndex];
    BOOL lastSegmentSelected = selectedResolution + 1 == [self.resolutionSelector numberOfSegments];
    if (!lastSegmentSelected && selectedResolution == RESOLUTION_TABLE_SAFE_AREA_INDEX) {
        resolutionMode = RESOLUTION_MODE_SAFE_AREA;
    }
    else if (!lastSegmentSelected && selectedResolution == RESOLUTION_TABLE_FULL_INDEX) {
        resolutionMode = RESOLUTION_MODE_FULL;
    }

    NSInteger onscreenControls = [self.onscreenControlSelector selectedSegmentIndex];
    BOOL optimizeGames = [self.optimizeSettingsSelector selectedSegmentIndex] == 1;
    BOOL multiController = [self.multiControllerSelector selectedSegmentIndex] == 1;
    BOOL swapABXYButtons = [self.swapABXYButtonsSelector selectedSegmentIndex] == 1;
    BOOL audioOnPC = [self.audioOnPCSelector selectedSegmentIndex] == 1;
    uint32_t preferredCodec = [self getChosenCodecPreference];
    BOOL useFramePacing = [self.framePacingSelector selectedSegmentIndex] == 1;
    BOOL absoluteTouchMode = [self.touchModeSelector selectedSegmentIndex] == 1;
    BOOL statsOverlay = [self.statsOverlaySelector selectedSegmentIndex] == 1;
    BOOL enableHdr = [self.hdrSelector selectedSegmentIndex] == 1;
    uint32_t videoScalingMode = (uint32_t)[self.videoScalingSelector selectedSegmentIndex];
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    CGSize manual = _resolutionTable[RESOLUTION_TABLE_CUSTOM_INDEX];
    if (manual.width > 0 && manual.height > 0) {
        [defaults setObject:NSStringFromCGSize(manual) forKey:@"DuoScaleManualSize"];
    }
    if (_duoPresetSize.width > 0) {
        [defaults setObject:NSStringFromCGSize(_duoPresetSize) forKey:@"DuoScalePresetSize"];
    } else {
        [defaults removeObjectForKey:@"DuoScalePresetSize"];
    }
    [dataMan saveSettingsWithBitrate:_bitrate
                           framerate:framerate
                              height:height
                               width:width
                      resolutionMode:resolutionMode
                         audioConfig:2 // Stereo
                    onscreenControls:onscreenControls
                       optimizeGames:optimizeGames
                     multiController:multiController
                     swapABXYButtons:swapABXYButtons
                           audioOnPC:audioOnPC
                      preferredCodec:preferredCodec
                      useFramePacing:useFramePacing
                           enableHdr:enableHdr
                   absoluteTouchMode:absoluteTouchMode
                        statsOverlay:statsOverlay
                    videoScalingMode:videoScalingMode];
}

- (void)didReceiveMemoryWarning {
    [super didReceiveMemoryWarning];
    // Dispose of any resources that can be recreated.
}


#pragma mark - Navigation

- (void)prepareForSegue:(UIStoryboardSegue *)segue sender:(id)sender {
}


@end
