// Optional Duo meter, GPL-3.0. No Apple types: tested with a synthetic clock.
#ifndef DUO_METER_CORE_H
#define DUO_METER_CORE_H
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define DM_SECOND UINT64_C(1000000)
#define DM_CSV_CAP (128u * (3600u + 20u))

typedef enum { DM_NONE, DM_WIFI, DM_CELL } DMKind;
typedef struct {
    DMKind kind;
    uint32_t index;
    uint64_t changed, rx, tx;
} DMLink;

typedef struct {
    uint64_t us, rx, tx, frames, gaps;
    unsigned target;
} DMSnapshot;

typedef struct {
    uint64_t us, queue_us;
    uint16_t host_tenths;
    bool queue_known;
} DMStage;

typedef struct {
    unsigned seconds, count, stages;
    bool active, complete, bytes_ok, gaps_ok;
    uint64_t last_us, checked_us, last_du_us, frames, gaps;
    uint32_t last_id;
    DMLink base, last;
    DMSnapshot snap[19];  // 0, then 120/300/600 per 10 min
    DMStage sample[3600]; // at most one real DU per elapsed second
} DMRun;

// Type and index come from Network.framework. Never infer a route from
// traffic volume, enumeration order, interface name or a tunnel's counters.
static inline DMKind dm_path(bool satisfied, bool wifi, bool cell, bool other,
                             unsigned available, DMKind only, uint32_t index) {
    if (!satisfied || other || wifi == cell || available != 1 || !index) return DM_NONE;
    return only == (wifi ? DM_WIFI : DM_CELL) ? only : DM_NONE;
}

// Secondary rejection filter, not a permanent mapping of iOS interface names.
static inline bool dm_physical_name(DMKind kind, const char *name) {
    if (!name || (kind != DM_WIFI && kind != DM_CELL)) return false;
    const char *prefix = kind == DM_WIFI ? "en" : "pdp_ip";
    size_t n = strlen(prefix);
    if (strncmp(name, prefix, n) || !name[n]) return false;
    for (const char *p = name + n; *p; ++p) if (*p < '0' || *p > '9') return false;
    return true;
}

static inline unsigned dm_target(unsigned i) {
    const unsigned offsets[] = {0, 120, 300};
    return (i / 3) * 600 + offsets[i % 3];
}

static inline void dm_no_bytes(DMRun *r) {
    r->bytes_ok = false;
    r->base = r->last = (DMLink){0};
}

static inline bool dm_begin(DMRun *r, unsigned seconds, DMKind confirmed, DMLink first) {
    memset(r, 0, sizeof(*r));
    if (seconds != 600 && seconds != 3600) return false;
    r->seconds = seconds;
    r->count = 1; // all session counters, including bytes, start at zero
    r->active = r->gaps_ok = true;
    r->bytes_ok = (confirmed == DM_WIFI || confirmed == DM_CELL) &&
        first.kind == confirmed && first.index && first.changed;
    if (r->bytes_ok) r->base = r->last = first;
    return true;
}

static inline void dm_frame(DMRun *r, uint64_t us, uint32_t id, uint16_t host,
                            uint64_t common_now, uint64_t enqueue) {
    if (!r->active) return;
    if (us < r->last_us || r->frames == UINT64_MAX) { r->active = false; return; }
    r->last_us = us;
    if (r->frames && r->gaps_ok) {
        // No modulo repair of a reset/wrap. Reject an implausible forward
        // discontinuity too (120 fps stream, generous burst allowance).
        uint64_t step = (uint64_t)id - r->last_id;
        uint64_t limit = 240 + (us - r->last_du_us) / 4000;
        if (id <= r->last_id || step > limit || UINT64_MAX - r->gaps < step - 1)
            r->gaps_ok = false;
        else r->gaps += step - 1;
    }
    r->frames++;
    r->last_id = id;
    r->last_du_us = us;
    if (!us || us >= r->seconds * DM_SECOND ||
        (r->stages && r->sample[r->stages - 1].us / DM_SECOND == us / DM_SECOND)) return;
    bool known = enqueue && common_now >= enqueue && common_now - enqueue <= us;
    if (host || known) {
        r->sample[r->stages++] = (DMStage){us, known ? common_now - enqueue : 0, host, known};
    }
}

// Main-queue call after each kernel read. A lost counter taints BOTH byte
// columns for the ENTIRE session, including snapshots already buffered.
static inline void dm_tick(DMRun *r, uint64_t us, DMLink current) {
    if (!r->active) return;
    unsigned target = dm_target(r->count);
    uint64_t due = target * DM_SECOND;
    if (us < r->last_us || us > due + 250000) { r->active = false; return; }
    if (r->bytes_ok) {
        if (us - r->checked_us > 1250000 || current.kind != r->base.kind ||
            current.index != r->base.index || current.changed != r->base.changed ||
            current.rx < r->last.rx || current.tx < r->last.tx ||
            current.rx - r->last.rx > UINT32_MAX / 4 ||
            current.tx - r->last.tx > UINT32_MAX / 4) dm_no_bytes(r);
        else r->last = current;
    }
    r->last_us = r->checked_us = us;
    if (us < due) return;
    r->snap[r->count++] = (DMSnapshot){us, r->last.rx - r->base.rx, r->last.tx - r->base.tx,
                                       r->frames, r->gaps, target};
    if (target == r->seconds) {
        r->active = false;
        r->complete = r->frames > 0;
        if (r->frames < 2) r->gaps_ok = false;
        // No evidence of bidirectional movement: don't attest to this path.
        if (r->last.rx == r->base.rx || r->last.tx == r->base.tx) dm_no_bytes(r);
        r->base = r->last = (DMLink){0};
    }
}

// Fixed numeric fields only; integer formatting avoids locale-dependent commas.
static inline size_t dm_csv(const DMRun *r, char *out, size_t cap) {
    if (!r->complete || !out || !cap) return 0;
    size_t used = 0;
#define DM_PUT(...) do { int n = snprintf(out + used, cap - used, __VA_ARGS__); \
    if (n < 0 || (size_t)n >= cap - used) { return 0; } \
    used += (size_t)n; } while (0)
    DM_PUT("t_ms,target_ms,rx_bytes,tx_bytes,received_frames,dropped_frames,host_processing_ms,queue_ms\n");
    unsigned i = 0, j = 0;
    while (i < r->count || j < r->stages) {
        bool edge = j == r->stages || (i < r->count && r->snap[i].us <= r->sample[j].us);
        uint64_t us = edge ? r->snap[i].us : r->sample[j].us;
        DM_PUT("%" PRIu64 ".%03u,", us / 1000, (unsigned)(us % 1000));
        if (edge) {
            const DMSnapshot *s = &r->snap[i++];
            DM_PUT("%u,", s->target * 1000);
            if (r->bytes_ok) { DM_PUT("%" PRIu64 ",%" PRIu64, s->rx, s->tx); }
            else { DM_PUT(","); }
            DM_PUT(",%" PRIu64 ",", s->frames);
            if (r->gaps_ok) { DM_PUT("%" PRIu64, s->gaps); }
            DM_PUT(",,\n");
        } else {
            const DMStage *s = &r->sample[j++];
            DM_PUT(",,,,,");
            if (s->host_tenths) { DM_PUT("%u.%u", s->host_tenths / 10u, s->host_tenths % 10u); }
            DM_PUT(",");
            if (s->queue_known) { DM_PUT("%" PRIu64 ".%03u", s->queue_us / 1000, (unsigned)(s->queue_us % 1000)); }
            DM_PUT("\n");
        }
    }
#undef DM_PUT
    return used;
}
#endif
