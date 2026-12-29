// GPU submission and reporting policy. All mutation is on the UI thread.
// No wall clock, device identity, pixels, input content, or socket metadata.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <inttypes.h>

#define DX_CAP 32u
#define DX_QUEUE 4u
#define DX_CSV "mode,width,height,frame,submit_us,decode_start_us,decoded_us,work_us,complete_us,gpu_us,present_us,skipped,thermal\n"

typedef struct {
    uint32_t number;
    double start, decode, ready, work, complete, gpu, present;
} DXStamp;

typedef struct {
    uint32_t number, skipped;
    uint64_t start, decode, ready, work, complete, gpu, present;
    uint8_t thermal, mode;
    uint16_t width, height;
} DXRow;

typedef struct {
    int mode, fps;
    unsigned decoded, skipped, submitted, occupied, pending, presented;
    unsigned slow, lastCount, atLastPresent;
    double begin, lastProgress, lastPresent, lastReport, lastInterval;
    DXStamp events[DX_CAP];
} DXState;

// Request a faster *poll*, never renegotiate stream FPS or override smoothing.
static inline int dx_poll_hz(int fps, int screen, bool fast, bool smooth) {
    if (fps == 90 && screen > fps) return screen; // previous 90 Hz patch
    if (fast && !smooth && fps == 60 && screen >= 120) return 120;
    return fps;
}

static inline bool dx_fit(int w, int h, int tw, int th) {
    return w >= 640 && h >= 360 && !(w % 2 || h % 2) && w <= 1920 && h <= 1080 &&
           tw > w && th > h && tw <= 4096 && th <= 4096 && (int64_t)tw*th <= 8500000 &&
           llabs((int64_t)w*th - (int64_t)h*tw) <= w+h;
}

// Never discard compressed reference frames to catch up. Exhaustion requests
// a fresh IDR and switches decoder instead. Only decoded images coalesce.
static inline bool dx_admit(DXState *s) {
    if (s->pending >= DX_QUEUE) return false;
    s->pending++;
    return true;
}
static inline void dx_decoded(DXState *s, bool replace) {
    s->pending--;
    s->decoded++;
    s->skipped += replace;
}
static inline bool dx_timed_out(const DXState *s, double now) {
    if (s->occupied && now - s->lastProgress > 2.5) return true;
    // No frames from a paused host isn't a GPU stall. Check only if new
    // submissions keep coming without drawable timestamps.
    return s->submitted - s->atLastPresent > 8 && now - (s->lastPresent > 0 ? s->lastPresent : s->begin) > 2.5;
}
static inline bool dx_budget(DXState *s, double workSeconds) {
    // Consecutive misses, not a one-off compiler/scheduler stall.
    if (!isfinite(workSeconds) || workSeconds < 0 || !s->fps) return false;
    if (workSeconds * s->fps > 1.0) s->slow++; else s->slow = 0;
    return s->slow < 12;
}
static inline DXStamp *dx_slot(DXState *s, uint32_t n) {
    DXStamp *p = &s->events[n % DX_CAP];
    return p->start > 0 && p->number == n ? p : NULL;
}
static inline bool dx_join(DXState *s, DXStamp *p) {
    if (!p || !(p->complete > 0 && p->present > 0)) return false;
    if (p->present <= s->lastPresent || p->present < p->work) return false;
    s->lastInterval = s->lastPresent > 0 ? p->present - s->lastPresent : 0;
    s->lastPresent = p->present;
    s->presented++;
    s->atLastPresent = s->submitted;
    return true;
}
static inline uint64_t dx_us(double t) { return (uint64_t)llround(t*1e6); }
static inline bool dx_sample(DXRow *out, DXStamp p, double epoch, unsigned skipped, int mode,
                             int w, int h, int thermal) {
    if (!(p.start >= epoch && p.decode >= p.start && p.ready >= p.decode &&
          p.work >= p.ready && p.complete >= p.work && p.present >= p.work &&
          p.present-epoch < 3602 && p.complete-epoch < 3602)) return false;
    *out = (DXRow){p.number, skipped, dx_us(p.start-epoch), dx_us(p.decode-epoch),
        dx_us(p.ready-epoch), dx_us(p.work-epoch), dx_us(p.complete-epoch),
        isfinite(p.gpu) && p.gpu > 0 && p.gpu < 5 ? dx_us(p.gpu) : 0,
        dx_us(p.present-epoch), (uint8_t)thermal, (uint8_t)mode, (uint16_t)w, (uint16_t)h};
    return true;
}
static inline int dx_line(char *buf, size_t cap, DXRow p) {
    return snprintf(buf, cap, "%u,%u,%u,%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
        ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu32 ",%u\n",
        p.mode,p.width,p.height,p.number,p.start,p.decode,p.ready,p.work,p.complete,p.gpu,p.present,p.skipped,p.thermal);
}
