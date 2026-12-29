"""Populate the pinned source tree, never copy user settings or signing material."""
import hashlib
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys

PIN = 'adb8372cd374f923b32e4070fb4476aedcc2618a'
COMMON = 'moonlight-common/moonlight-common-c'
SOURCE = 'https://github.com/moonlight-stream/moonlight-ios.git'
DEPS = '18f9f51d2a6c7eb7f68c202a98aad5d7efb09fed4aef7e43debbb3c5dd0adcec'


def edit(root):
    for prefix in ('', 'moonlight-common/'):
        name = 'Moonlight' if not prefix else 'moonlight-common'
        proj = root / prefix / (name + '.xcodeproj') / 'project.pbxproj'
        text, n = re.subn(r'(?m)^\t+DEVELOPMENT_TEAM = [A-Z0-9]+;\n', '', proj.read_text())
        if n != 2:
            raise ValueError('unexpected signing config')
        if not prefix:
            text = text.replace('com.moonlight-stream.Moonlight', 'org.duostream.lab.moonlight')
            # Only the iOS target. Do not override the project and the common-c feature macros.
            anchor = 'CODE_SIGN_IDENTITY = "iPhone Developer";'
            if text.count(anchor) != 2:
                raise ValueError('target drift')
            flags = ('OTHER_LDFLAGS = ("$(inherited)", "-framework", Metal, "-weak_framework", MetalFX, '
                     '"-framework", VideoToolbox, "-framework", QuartzCore, "-framework", CoreVideo, "-framework", Network);')
            text = text.replace(anchor, anchor + '\n\t\t\t\t' + flags +
                                '\n\t\t\t\tGCC_PREPROCESSOR_DEFINITIONS = ("$(inherited)", "DUO_METER=1");')
        proj.write_text(text)
    plist = root / 'Limelight/Limelight-Info.plist'
    old = '<key>CFBundleDisplayName</key>\n\t<string>${PRODUCT_NAME}</string>'
    text = plist.read_text()
    if text.count(old) != 1:
        raise ValueError('display name')
    # Only retain the legacy full-screen requirement for iPad. Keep the
    # scene lifecycle, launch storyboard and the phone's landscape orientations.
    if text.count('<key>UIRequiresFullScreen</key>') != 1:
        raise ValueError('fullscreen key drift')
    text = text.replace('<key>UIRequiresFullScreen</key>', '<key>UIRequiresFullScreen~ipad</key>')
    plist.write_text(text.replace(old,old.replace('${PRODUCT_NAME}', 'Duo Stream')))
    overlay = Path(__file__).resolve().parent / 'overlay'
    for item in overlay.rglob('*'):
        if item.is_file():
            if item.suffix not in ('.h','.m','.c','.inc') or item.is_symlink():
                raise ValueError('unexpected overlay')
            shutil.copyfile(item, root / item.relative_to(overlay))


# Older build machines have no declarations for the new UIKit classes. Only
# invoke public APIs that are present at runtime; never change the linked SDK.
# The full 27.1 build uses the original strongly typed implementations instead.
FALLBACK = {
    'Input/StreamView.m': """
    if (@available(iOS 27.1, *)) {
        Class cls = NSClassFromString(@"UIHingeInteraction");
        if ([cls instancesRespondToSelector:@selector(initWithUpdateHandler:)]) {
            __weak typeof(self) weakSelf = self;
            id<DuoHingeInit> receiver = (id)[cls alloc];
            id<UIInteraction> interaction = [receiver initWithUpdateHandler:^(id sender, id update) {
                // Coalesce updates; updateLayout itself compares division frames.
                [weakSelf setNeedsLayout];
            }];
            if (interaction) [self addInteraction:interaction];
        }
    }""",
    'Input/OnScreenControls.m': """
    if (@available(iOS 27.1, *)) {
        Class<DuoDivisionKind> cls = (Class)NSClassFromString(@"UIViewReservedRegionKind");
        UIView<DuoRegionQuery> *view = (id)_view;
        if ([cls respondsToSelector:@selector(divisionRegionKind)] &&
            [view respondsToSelector:@selector(reservedRegionsOfKind:)]) {
            id kind = [cls divisionRegionKind];
            if (kind) {
                for (id<DuoDivisionFrame> region in [view reservedRegionsOfKind:kind]) {
                    CGRect frame = [region frame];
                    if (!CGRectIsEmpty(frame)) [frames addObject:[NSValue valueWithCGRect:frame]];
                }
            }
        }
    }""",
    'Stream/VideoDecoderRenderer.m': """
    if (@available(iOS 27.0, tvOS 27.0, *)) {
        UIWindowScene<DuoSceneDisplayLink> *scene = (id)_view.window.windowScene;
        if ([scene respondsToSelector:@selector(displayLinkWithTarget:selector:)]) {
            CADisplayLink *link = [scene displayLinkWithTarget:self selector:@selector(displayLinkCallback:)];
            if (link) return link;
        }
    }""",
}
PROTOCOLS = {
    'Input/StreamView.m': """@protocol DuoHingeInit
- (id<UIInteraction>)initWithUpdateHandler:(void (^)(id, id))handler;
@end""",
    'Input/OnScreenControls.m': """@protocol DuoDivisionKind <NSObject>
+ (id)divisionRegionKind;
@end
@protocol DuoRegionQuery
- (NSArray *)reservedRegionsOfKind:(id)kind;
@end
@protocol DuoDivisionFrame
- (CGRect)frame;
@end""",
    'Stream/VideoDecoderRenderer.m': """@protocol DuoSceneDisplayLink
- (CADisplayLink *)displayLinkWithTarget:(id)target selector:(SEL)selector;
@end""",
}


def guard_older_sdk(root):
    for filename, start, end, sdk in [
        ('Input/StreamView.m', '    if (@available(iOS 27.1, *)) {', '\n    }', 270100),
        ('Input/OnScreenControls.m', '    if (@available(iOS 27.1, *)) {', '\n    }', 270100),
        ('ViewControllers/SWRevealViewController.m', '    if (@available(iOS 27.1, *)) {', '\n    }', 270100),
        ('ViewControllers/StreamFrameViewController.m', '- (UIVerticalBarBehavior)preferredVerticalBarBehavior', '\n}', 270100),
        ('Stream/VideoDecoderRenderer.m', '    if (@available(iOS 27.0, tvOS 27.0, *)) {', '\n    }', 270000),
    ]:
        source = root / 'Limelight' / filename
        text = source.read_text()
        if text.count(start) != 1:
            raise ValueError('SDK guard seam: '+filename)
        a = text.index(start)
        b = text.index(end, a) + len(end)
        other = '\n#else' + FALLBACK[filename] if filename in FALLBACK else ''
        text = (text[:a] + f'#if __IPHONE_OS_VERSION_MAX_ALLOWED >= {sdk}\n' +
                text[a:b] + other + '\n#endif' + text[b:])
        if filename in PROTOCOLS:
            offset = text.index('@implementation ')
            text = (text[:offset] + f'#if __IPHONE_OS_VERSION_MAX_ALLOWED < {sdk}\n' +
                    PROTOCOLS[filename] + '\n#endif\n\n' + text[offset:])
        source.write_text(text)


def setup(root):
    root.mkdir()
    def git(*args):
        sp.run(['git','-C',root,*args],check=True)
    git('init','-q')
    git('fetch','--depth=1',SOURCE,PIN)
    git('checkout','-q','--detach',PIN)
    git('submodule','update','--init','--recursive','--depth','1')
    for rel, expected in {COMMON: 'b9260364ceec3cdf41cd617aab11a7a0bdbdbc6c',
                          COMMON+'/enet': 'dc2b340ad5014bdda041b331a118410569475e04',
                          COMMON+'/nanors': '5c1685d972b1b8c9d1d11891d13b446b38d37415'}.items():
        if sp.check_output(['git','-C',root/rel,'rev-parse','HEAD'],text=True).strip() != expected:
            raise ValueError('submodule mismatch')
    if hashlib.sha256((root/'setup-deps.py').read_bytes()).hexdigest() != DEPS:
        raise ValueError('dependency downloader mismatch')
    sp.run([sys.executable,'-IB','setup-deps.py'],cwd=root,check=True)
    edit(root)
    guard_older_sdk(root)


if __name__ == '__main__':
    setup(Path(sys.argv[1]))
