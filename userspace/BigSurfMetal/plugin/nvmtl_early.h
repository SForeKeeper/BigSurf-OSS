#ifndef NVMTL_EARLY_H
#define NVMTL_EARLY_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Early submit (#123): the GPU work of a large command buffer's ended
// render passes starts before the buffer is committed. The rules here are pure; NVMTLEventSync.m applies them.
//
// bigsurf-metal-early=N (a whole kern.bootargs token), NVMTL_EARLY=N overrides it:
//   0 off (default), 1 count (rule, conditions, probes and record; no seal, no submit),
//   2 split (seal at each early point, everything submitted at commit), 3 early (seal and submit at each point).
// bigsurf-metal-early-passes=F,S (NVMTL_EARLY_PASSES=F,S): render passes ended since the last seal that make an
// early point due, F for the first part and S for each later one. Default 16,24.
// Every mode applies only in WindowServer, or in any process when NVMTL_EARLY is set.
enum { NVMTL_EARLY_OFF = 0, NVMTL_EARLY_COUNT = 1, NVMTL_EARLY_SPLIT = 2, NVMTL_EARLY_SUBMIT = 3 };
enum { NVMTL_EARLY_FIRST = 16, NVMTL_EARLY_THEN = 24, NVMTL_EARLY_PASSES_MAX = 4096 };

typedef struct { unsigned mode, first, then; } nvmtl_early_cfg;

// The value after `key` when `key` starts a whole space-separated token of args, else NULL.
static inline const char *nvmtl_early_boot_value(const char *args, const char *key)
{
    const size_t n = key ? strlen(key) : 0;
    if (!args || !n) return NULL;
    for (const char *p = args; (p = strstr(p, key)) != NULL; p++)
        if (p == args || p[-1] == ' ' || p[-1] == '\t') return p + n;
    return NULL;
}
// A token value that is exactly one digit 0-3 (then the end of the token), else -1.
static inline int nvmtl_early_mode_of(const char *v)
{
    if (!v || v[0] < '0' || v[0] > '3') return -1;
    return v[1] == 0 || v[1] == ' ' || v[1] == '\t' || v[1] == '\n' ? v[0] - '0' : -1;
}
// "F,S" with 1 <= F, S <= NVMTL_EARLY_PASSES_MAX, ending the token; 0 when malformed.
static inline int nvmtl_early_passes_of(const char *v, unsigned *first, unsigned *then)
{
    if (!v) return 0;
    char *end = NULL;
    const unsigned long f = strtoul(v, &end, 10);
    if (end == v || *end != ',') return 0;
    const char *s = end + 1;
    const unsigned long t = strtoul(s, &end, 10);
    if (end == s || !(*end == 0 || *end == ' ' || *end == '\t' || *end == '\n')) return 0;
    if (!f || !t || f > NVMTL_EARLY_PASSES_MAX || t > NVMTL_EARLY_PASSES_MAX) return 0;
    *first = (unsigned)f; *then = (unsigned)t;
    return 1;
}
// boot_args: kern.bootargs (NULL when unreadable); env_*: NVMTL_EARLY and NVMTL_EARLY_PASSES (NULL when unset);
// gated: the process is WindowServer. Outside it every mode is off unless NVMTL_EARLY is set.
static inline nvmtl_early_cfg nvmtl_early_decide(const char *boot_args, const char *env_mode, const char *env_passes, int gated)
{
    nvmtl_early_cfg c = { NVMTL_EARLY_OFF, NVMTL_EARLY_FIRST, NVMTL_EARLY_THEN };
    int m = env_mode ? nvmtl_early_mode_of(env_mode) : nvmtl_early_mode_of(nvmtl_early_boot_value(boot_args, "bigsurf-metal-early="));
    if (m < 0 || (!env_mode && !gated)) m = NVMTL_EARLY_OFF;
    c.mode = (unsigned)m;
    if (!nvmtl_early_passes_of(env_passes, &c.first, &c.then))
        (void)nvmtl_early_passes_of(nvmtl_early_boot_value(boot_args, "bigsurf-metal-early-passes="), &c.first, &c.then);
    return c;
}

// E4: an early point is due when the render passes ended since the last seal reach F (no seal yet) or S.
static inline int nvmtl_early_due(const nvmtl_early_cfg *c, unsigned passes_since_seal, unsigned seals)
{
    return c->mode && passes_since_seal >= (seals ? c->then : c->first);
}

// Refusal reasons, one bit per condition (the record's early_why).
enum {
    NVMTL_EARLY_E5_EVENT    = 1u << 0,   // the buffer recorded an event wait or signal (permanent)
    NVMTL_EARLY_E6_QUEUE    = 1u << 1,   // another reservation of its queue is not fully submitted
    NVMTL_EARLY_E7_WINDOW   = 1u << 2,   // another buffer of the process holds the early window
    NVMTL_EARLY_E8_ENCODER  = 1u << 3,   // a compute, parallel render or acceleration-structure encoder (permanent)
    NVMTL_EARLY_E9_RESOURCE = 1u << 4,   // a copy-synced resource: _hostPtr, a shadow, a copy-in/out surface (permanent)
    NVMTL_EARLY_E10_CAP     = 1u << 5,   // fewer than 4 free slots under the in-flight cap
    NVMTL_EARLY_FAILED      = 1u << 6,   // an early part's submit failed: no further early part (permanent)
    NVMTL_EARLY_PERMANENT   = NVMTL_EARLY_E5_EVENT | NVMTL_EARLY_E8_ENCODER | NVMTL_EARLY_E9_RESOURCE | NVMTL_EARLY_FAILED,
};
typedef struct { int event, queue_pending, window_other, other_encoder, copied_resource; unsigned inflight, cap; } nvmtl_early_facts;
static inline unsigned nvmtl_early_why(const nvmtl_early_facts *f)
{
    unsigned why = 0;
    if (f->event) why |= NVMTL_EARLY_E5_EVENT;
    if (f->queue_pending) why |= NVMTL_EARLY_E6_QUEUE;
    if (f->window_other) why |= NVMTL_EARLY_E7_WINDOW;
    if (f->other_encoder) why |= NVMTL_EARLY_E8_ENCODER;
    if (f->copied_resource) why |= NVMTL_EARLY_E9_RESOURCE;
    if (f->cap < 4 || f->inflight > f->cap - 4) why |= NVMTL_EARLY_E10_CAP;
    return why;
}

// Publication from the last writer: of a buffer's parts, part `index` publishes a surface only when no later part
// writes it, so its seed moves once per buffer. writes(ctx, j): part j writes the surface.
static inline int nvmtl_early_publishes(unsigned index, unsigned parts, int (*writes)(void *ctx, unsigned j), void *ctx)
{
    for (unsigned j = index + 1; j < parts; j++) if (writes(ctx, j)) return 0;
    return 1;
}

// Probes: the first 16 bytes at each bound host-visible address, copied when the render pass ends and compared at
// commit. A difference is a CPU write the GPU of an early part would not have seen (early_stale).
enum { NVMTL_EARLY_PROBE_BYTES = 16, NVMTL_EARLY_PROBE_MAX = 2048, NVMTL_EARLY_PROBE_DEDUP = 32 };
typedef struct { const uint8_t *at; uint32_t len, taken; uint8_t b[NVMTL_EARLY_PROBE_BYTES]; } nvmtl_early_probe;
// Whether `at` is among the last NVMTL_EARLY_PROBE_DEDUP entries not yet taken (one entry per address per pass).
static inline int nvmtl_early_probe_known(const nvmtl_early_probe *p, unsigned n, unsigned from, const uint8_t *at)
{
    const unsigned lo = n - from > NVMTL_EARLY_PROBE_DEDUP ? n - NVMTL_EARLY_PROBE_DEDUP : from;
    for (unsigned i = n; i-- > lo; ) if (p[i].at == at) return 1;
    return 0;
}
static inline void nvmtl_early_probe_take(nvmtl_early_probe *p, unsigned from, unsigned n)
{
    for (unsigned i = from; i < n; i++) { memcpy(p[i].b, p[i].at, p[i].len); p[i].taken = 1; }
}
// Taken probes among the first n whose bytes changed since they were taken.
static inline unsigned nvmtl_early_probe_stale(const nvmtl_early_probe *p, unsigned n)
{
    unsigned stale = 0;
    for (unsigned i = 0; i < n; i++) if (p[i].taken && memcmp(p[i].b, p[i].at, p[i].len)) stale++;
    return stale;
}

// The early fields of a BigSurfEncode record, packed (every trace record carries the union). Per buffer: mode,
// encoder counts, queue index; points: due early points taken (sealed, or counted in mode 1); parts: parts that
// went early (in mode 1 would have; in mode 3 submitted); passes: render passes in them; refused and why: due points
// refused and the OR of their reasons; stale: changed probes; first_ticks: creation to the first point; tail_ticks:
// the last point to commit; cpu_ns: the encoding thread's CPU time in due points. Per process since the previous
// record: late, conflicts, overlap, abandoned, sched_pre.
typedef struct {
    uint8_t mode, queue; uint16_t why;
    uint16_t blits, computes, points, parts, passes, refused, stale, pad;
    uint32_t first_ticks, tail_ticks, cpu_ns;
    uint32_t late, conflicts, overlap, abandoned, sched_pre;
} nvmtl_early_rec;
// GPUStartTime of a buffer with parts submitted before its commit: not before the commit (seconds, same clock).
static inline double nvmtl_early_clamp_start(double start, double end, double commit)
{
    if (start >= commit) return start;
    return commit < end ? commit : end;
}
static inline uint32_t nvmtl_early_sat32(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v; }

#endif
