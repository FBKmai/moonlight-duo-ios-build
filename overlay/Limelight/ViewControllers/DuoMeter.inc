// Optional iOS instrumentation, GPL-3.0. Included in one Objective-C translation
// unit. All state (including the existing render poll) stays on the main queue.
@import Network;
#include <stdlib.h>
#include <time.h>
#include "../Stream/DuoMeterCore.h"

#if !TARGET_OS_SIMULATOR && __has_include(<net/if_types.h>)
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/if_types.h>
#endif

static uint64_t DMClock(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000;
}

static nw_interface_t DMChoose(nw_path_t path, DMKind confirmed) {
    __block unsigned count = 0;
    __block nw_interface_t candidate = nil;
    nw_path_enumerate_interfaces(path, ^bool(nw_interface_t iface) {
        candidate = iface;
        return ++count < 2;
    });
    if (!candidate) return nil;
    nw_interface_type_t type = nw_interface_get_type(candidate);
    DMKind only = type == nw_interface_type_wifi ? DM_WIFI :
                  type == nw_interface_type_cellular ? DM_CELL : DM_NONE;
    DMKind selected = dm_path(nw_path_get_status(path) == nw_path_status_satisfied,
        nw_path_uses_interface_type(path, nw_interface_type_wifi),
        nw_path_uses_interface_type(path, nw_interface_type_cellular),
        nw_path_uses_interface_type(path, nw_interface_type_other) ||
        nw_path_uses_interface_type(path, nw_interface_type_wired) ||
        nw_path_uses_interface_type(path, nw_interface_type_loopback),
        count, only, nw_interface_get_index(candidate));
    return selected != DM_NONE && selected == confirmed ? candidate : nil;
}

static DMLink DMRead(nw_interface_t iface, DMKind kind) {
    // Request only this index and AF_LINK, not IP records or a route dump.
    // Parse the fixed IFINFO2 header only, never the trailing link addresses.
#if !TARGET_OS_SIMULATOR && defined(NET_RT_IFLIST2) && defined(IFT_CELLULAR) && defined(IFT_ETHER) && defined(AF_LINK)
    if (!iface) return (DMLink){0};
    uint32_t index = nw_interface_get_index(iface);
    const char *name = nw_interface_get_name(iface);
    if (!index || index > UINT16_MAX || !dm_physical_name(kind, name) ||
        if_nametoindex(name) != index) return (DMLink){0};
    int mib[] = {CTL_NET, PF_ROUTE, 0, AF_LINK, NET_RT_IFLIST2, (int)index};
    unsigned char raw[8192];
    size_t len = sizeof(raw);
    struct if_msghdr2 info;
    if (sysctl(mib, 6, raw, &len, NULL, 0) != 0 || len > sizeof(raw) || len < sizeof(info))
        return (DMLink){0};
    memcpy(&info, raw, sizeof(info));
    // Reject unknown Darwin wire formats (RTM_VERSION 5 / RTM_IFINFO2 0x12).
    if (info.ifm_msglen < sizeof(info) || info.ifm_msglen > len ||
        info.ifm_version != 5 || info.ifm_type != 0x12 || info.ifm_index != index ||
        (info.ifm_flags & (IFF_UP | IFF_RUNNING | IFF_LOOPBACK)) != (IFF_UP | IFF_RUNNING) ||
        info.ifm_data.ifi_type != (kind == DM_WIFI ? IFT_ETHER : IFT_CELLULAR)) return (DMLink){0};
    uint64_t stamp = ((uint64_t)(uint32_t)info.ifm_data.ifi_lastchange.tv_sec << 32) |
                     (uint32_t)info.ifm_data.ifi_lastchange.tv_usec;
    // Even these 64-bit slots can contain rounded, truncated kernel readings.
    return (DMLink){kind, index, stamp, info.ifm_data.ifi_ibytes, info.ifm_data.ifi_obytes};
#else
    (void)iface; (void)kind;
    return (DMLink){0};
#endif
}

@interface DuoMeter : NSObject <UIDocumentPickerDelegate>
- (instancetype)initWithOwner:(UIViewController *)owner stream:(StreamView *)stream;
- (void)interrupt;
- (void)invalidate;
@end

@implementation DuoMeter {
    __weak UIViewController *_owner;
    __weak StreamView *_stream;
    UIButton *_button;
    nw_path_monitor_t _monitor;
    nw_interface_t _interface;
    DMKind _confirmed;
    unsigned _seconds;
    NSUInteger _generation;
    uint64_t _start;
    DMRun *_run;
    NSURL *_temporary, *_fxFile;
    NSMutableData *_fx;
    double _fxStart;
}

- (instancetype)initWithOwner:(UIViewController *)owner stream:(StreamView *)stream {
    if ((self = [super init])) {
        _owner = owner;
        _stream = stream;
        _button = [UIButton buttonWithType:UIButtonTypeSystem];
        _button.translatesAutoresizingMaskIntoConstraints = NO;
        _button.backgroundColor = [UIColor colorWithWhite:0 alpha:0.65];
        _button.titleLabel.font = [UIFont monospacedDigitSystemFontOfSize:12 weight:UIFontWeightMedium];
        [_button setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
        [_button setTitle:@" Meter · 关闭 " forState:UIControlStateNormal];
        [_button addTarget:self action:@selector(tap) forControlEvents:UIControlEventTouchUpInside];
        [owner.view addSubview:_button];
        UILayoutGuide *safe = owner.view.safeAreaLayoutGuide;
        [NSLayoutConstraint activateConstraints:@[
            [_button.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
            [_button.topAnchor constraintEqualToAnchor:safe.topAnchor],
            [_button.heightAnchor constraintGreaterThanOrEqualToConstant:40]
        ]];
    }
    return self;
}

- (void)stopPath {
    if (_monitor) nw_path_monitor_cancel(_monitor);
    _monitor = nil;
    _interface = nil;
}

- (void)cleanExport {
    if (_temporary) [[NSFileManager defaultManager] removeItemAtURL:_temporary error:NULL];
    _temporary = nil;
    if (_fxFile) [[NSFileManager defaultManager] removeItemAtURL:_fxFile error:NULL];
    _fxFile = nil;
}

- (void)clear:(NSString *)label {
    ++_generation;
    _stream.duoFXSample = nil;
    _fx = nil;
    _stream.duoMeterFrame = nil;
    [self stopPath];
    [self cleanExport];
    free(_run);
    _run = NULL;
    [_button setTitle:label forState:UIControlStateNormal];
}

- (void)interrupt {
    if (_monitor || (_run && !_run->complete)) [self clear:@" 中断 · 重测 "];
}

- (void)invalidate {
    [self clear:nil];
    [_button removeFromSuperview];
    _owner = nil;
}

- (void)dealloc {
    if (_monitor) nw_path_monitor_cancel(_monitor);
    if (_temporary) [[NSFileManager defaultManager] removeItemAtURL:_temporary error:NULL];
    if (_fxFile) [[NSFileManager defaultManager] removeItemAtURL:_fxFile error:NULL];
    free(_run);
}

- (void)tick {
    if (!_owner.view.window || _owner.view.window.windowScene.activationState != UISceneActivationStateForegroundActive) {
        [self clear:@" 中断 · 重测 "]; return;
    }
    if (!_run || !_run->active) { [self clear:@" 时钟异常 · 重测 "]; return; }
    DMLink value = _run->bytes_ok ? DMRead(_interface, _confirmed) : (DMLink){0};
    uint64_t now = DMClock();
    if (now < _start) { [self clear:@" 时钟异常 · 重测 "]; return; }
    uint64_t elapsed = now - _start;
    dm_tick(_run, elapsed, value);
    if (!_run->bytes_ok) [self stopPath];
    if (!_run->active) {
        if (!_run->complete) { [self clear:@" 超时或无 DU · 重测 "]; return; }
        ++_generation;
        [self stopPath];
        _stream.duoFXSample = nil;
        _stream.duoMeterFrame = nil;
        [_button setTitle:@" 完成 · CSV " forState:UIControlStateNormal];
        return;
    }
    NSString *scope = !_run->bytes_ok ? @"仅DU" : _confirmed == DM_CELL ? @"蜂窝" : @"Wi-Fi";
    [_button setTitle:[NSString stringWithFormat:@" %@ %u/%us · 停 ", scope,
                       (unsigned)(elapsed / DM_SECOND), _seconds] forState:UIControlStateNormal];
    // Schedule against the origin, not the previous callback. Retry early wakes.
    const uint64_t period = _run->bytes_ok ? DM_SECOND / 2 : DM_SECOND;
    uint64_t next = _start + (elapsed / period + 1) * period;
    uint64_t after = DMClock();
    uint64_t delay = next > after ? next - after : 0;
    NSUInteger generation = _generation;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * 1000), dispatch_get_main_queue(), ^{
        DuoMeter *meter = weakSelf;
        if (meter && generation == meter->_generation) [meter tick];
    });
}

- (void)begin {
    _run = calloc(1, sizeof(*_run));
    DMLink first = DMRead(_interface, _confirmed);
    _fxStart = CACurrentMediaTime();
    _start = DMClock();
    if (!_run || !dm_begin(_run, _seconds, _confirmed, first)) {
        [self clear:@" 无法采样 "]; return;
    }
    if (!_run->bytes_ok) [self stopPath];
    __weak typeof(self) weakSelf = self;
    if ([NSUserDefaults.standardUserDefaults integerForKey:@"DuoFXMode"]) {
        _fx = [NSMutableData dataWithCapacity:(_seconds * 120u + 1) * sizeof(DXRow)];
        _stream.duoFXSample = ^(DXStamp stamp, unsigned skipped, int mode, int w, int h) {
            DuoMeter *meter = weakSelf;
            if (!meter || !meter->_fx || stamp.start < meter->_fxStart) return;
            DXRow row;
            if (meter->_fx.length >= (meter->_seconds * 120u + 120) * sizeof(row) ||
                !dx_sample(&row, stamp, meter->_fxStart, skipped, mode, w, h, (int)NSProcessInfo.processInfo.thermalState)) {
                meter->_fx = nil;
                return;
            }
            [meter->_fx appendBytes:&row length:sizeof(row)];
        };
    }
    _stream.duoMeterFrame = ^(uint32_t number, uint16_t host, uint64_t enqueue) {
        DuoMeter *meter = weakSelf;
        if (!meter || !meter->_run) return;
        uint64_t commonNow = LiGetMicroseconds();
        uint64_t now = DMClock();
        if (now < meter->_start) { meter->_run->active = false; return; }
        dm_frame(meter->_run, now - meter->_start, number, host, commonNow, enqueue);
    };
    [self tick];
}

- (void)arm:(DMKind)kind {
    if (!_owner.view.window || _run || _monitor ||
        UIApplication.sharedApplication.applicationState != UIApplicationStateActive) return;
    _confirmed = kind;
    if (kind == DM_NONE) { [self begin]; return; }
    _monitor = nw_path_monitor_create();
    if (!_monitor) { [self begin]; return; }
    [_button setTitle:@" 等待接口 · 停 " forState:UIControlStateNormal];
    NSUInteger generation = ++_generation;
    __weak typeof(self) weakSelf = self;
    nw_path_monitor_set_queue(_monitor, dispatch_get_main_queue());
    nw_path_monitor_set_update_handler(_monitor, ^(nw_path_t path) {
        DuoMeter *meter = weakSelf;
        if (!meter || generation != meter->_generation || !meter->_monitor) return;
        if (meter->_run) {
            // Any subsequent path update invalidates even previously sampled bytes.
            dm_no_bytes(meter->_run);
            [meter stopPath];
        } else {
            meter->_interface = DMChoose(path, kind);
            [meter begin];
        }
    });
    nw_path_monitor_start(_monitor);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        DuoMeter *meter = weakSelf;
        if (meter && generation == meter->_generation && meter->_monitor && !meter->_run) {
            [meter stopPath];
            [meter begin]; // No usable path: DU only
        }
    });
}

- (void)exportCSV {
    if (!_run || !_run->complete || _temporary || !_owner.view.window) return;
    NSMutableData *data = [NSMutableData dataWithLength:DM_CSV_CAP];
    size_t length = dm_csv(_run, data.mutableBytes, data.length);
    if (length) {
        data.length = length;
        NSURL *dir = [NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES];
        _temporary = [dir URLByAppendingPathComponent:[NSString stringWithFormat:@"meter-%@.csv", NSUUID.UUID.UUIDString]];
        if ([data writeToURL:_temporary options:NSDataWritingWithoutOverwriting | NSDataWritingFileProtectionComplete error:NULL]) {
            NSMutableArray *urls = [NSMutableArray arrayWithObject:_temporary];
            if (_fx.length) {
                const DXRow *rows = _fx.bytes;
                NSMutableData *csv = [NSMutableData dataWithBytes:DX_CSV length:sizeof(DX_CSV)-1];
                for (NSUInteger i = 0; i < _fx.length / sizeof(DXRow); i++) {
                    char line[192];
                    int n = dx_line(line, sizeof(line), rows[i]);
                    if (n <= 0 || n >= (int)sizeof(line)) { csv = nil; break; }
                    [csv appendBytes:line length:(NSUInteger)n];
                }
                NSURL *file = [dir URLByAppendingPathComponent:[@"fx-" stringByAppendingString:_temporary.lastPathComponent]];
                if ([csv writeToURL:file options:NSDataWritingWithoutOverwriting | NSDataWritingFileProtectionComplete error:NULL]) {
                    _fxFile = file;
                    [urls addObject:file];
                }
            }
            UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
                    initForExportingURLs:urls asCopy:YES];
            picker.delegate = self;
            picker.modalInPresentation = YES;
            [_owner presentViewController:picker animated:YES completion:nil];
            return;
        }
        _temporary = nil; // never remove an existing file on exclusive-create failure
    }
    [_button setTitle:@" 保存失败 · 重试 " forState:UIControlStateNormal];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    [self cleanExport];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    [self cleanExport]; // don't inspect or retain destination URLs
}

- (void)tap {
    if (_monitor || (_run && !_run->complete)) { [self clear:@" 已取消 · 重测 "]; return; }
    if (_owner.presentedViewController) return;
    __weak typeof(self) weakSelf = self;
    if (_run && _run->complete) {
        NSString *scope = !_run->bytes_ok ? @"字节缺测" : _confirmed == DM_CELL ? @"蜂窝接口" : @"Wi-Fi 接口";
        NSString *summary = [NSString stringWithFormat:@"%.3f s · %@ · %@\n仅存到可信本地目录，勿选云端。",
            _run->last_us / 1000000.0, scope, _run->gaps_ok ? @"DU 缺口有效" : @"DU 缺口缺测"];
        UIAlertController *done = [UIAlertController alertControllerWithTitle:@"匿名数值 CSV" message:summary preferredStyle:UIAlertControllerStyleAlert];
        [done addAction:[UIAlertAction actionWithTitle:@"导出副本" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [weakSelf exportCSV]; }]];
        [done addAction:[UIAlertAction actionWithTitle:@"丢弃" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *a) { [weakSelf clear:@" Meter · 关闭 "]; }]];
        [done addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
        [_owner presentViewController:done animated:YES completion:nil];
        return;
    }
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:@"手动采样 · 未开始" message:@"计时从按钮出现 0 秒开始。再点停止并作废。" preferredStyle:UIAlertControllerStyleAlert];
    for (NSNumber *duration in @[@600, @3600]) {
        [menu addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"%@ 秒", duration] style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
            DuoMeter *meter = weakSelf;
            if (!meter) return;
            meter->_seconds = duration.unsignedIntValue;
            [meter confirmScope];
        }]];
    }
    [menu addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [_owner presentViewController:menu animated:YES completion:nil];
}

- (void)confirmScope {
    UIAlertController *choice = [UIAlertController alertControllerWithTitle:@"确认唯一物理出口并开始" message:@"包括其他应用流量，不是账单。有 VPN、多路径或不确定，请只测 DU。无法核实时自动留空。" preferredStyle:UIAlertControllerStyleAlert];
    __weak typeof(self) weakSelf = self;
    [choice addAction:[UIAlertAction actionWithTitle:@"只测 DU" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [weakSelf arm:DM_NONE]; }]];
    [choice addAction:[UIAlertAction actionWithTitle:@"确认仅 Wi-Fi" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [weakSelf arm:DM_WIFI]; }]];
    [choice addAction:[UIAlertAction actionWithTitle:@"确认仅蜂窝" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) { [weakSelf arm:DM_CELL]; }]];
    [choice addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [_owner presentViewController:choice animated:YES completion:nil];
}
@end
