#ifndef NVMTL_ROUTE_STATS_H
#define NVMTL_ROUTE_STATS_H
// Route counters (#105 N6.5): under a nir route every process writes what the route did to one small text file,
// because the plugin log keeps only 8 lines per format site per process and WindowServer compiles hundreds.
// Written only under nir / nir-fallback (nvmtl_route_stats_enabled), at most once per NVMTL_ROUTE_STATS_PERIOD_NS while
// the counters change and once after the last change (nvmtl_route_stats_mark / _fired), by temp file + rename into
// NVMTL_ROUTE_STATS_DIR (the second spool, root:wheel 1733: WindowServer's sandbox may write /private/var/tmp).
// bigsurf-shaderfill's intake skips names that start with '.' (nvmtl_spool_intake), so these files stay out of the
// recipes. One file per program and uid: .nvmtl-route.<program>.<uid>; the pid inside names the writer. Plain C.
// #105 N4: the file also names what the process ran, so a GPU job timeout (BigSurfXe's what=job-timeout line names
// pid and comm) leads to the shaders: the most recent NVMTL_ROUTE_STATS_RECENT distinct functions made under the
// route ("fn=" lines) and pipelines built ("pl=" lines), and the lost devices the plugin saw ("device.lost=" lines,
// written at once, not on the clock).
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NVMTL_ROUTE_STATS_DIR "/private/var/tmp/BigSurfShaderSpool"
#define NVMTL_ROUTE_STATS_PREFIX ".nvmtl-route."
#define NVMTL_ROUTE_STATS_PERIOD_NS 1000000000ull
#define NVMTL_ROUTE_STATS_REASONS 16
#define NVMTL_ROUTE_STATS_RECENT 64
#define NVMTL_ROUTE_STATS_LOST 8
#define NVMTL_ROUTE_STATS_LINE 240
#define NVMTL_ROUTE_STATS_TEXT 49152

typedef struct { char what[128], why[200]; unsigned long count; } nvmtl_route_reason;
// The most recent distinct lines, oldest first: a line seen again moves to the end, a new one past n drops the oldest.
typedef struct { unsigned n; unsigned long dropped; char line[NVMTL_ROUTE_STATS_RECENT][NVMTL_ROUTE_STATS_LINE]; } nvmtl_route_recent;
typedef struct {
    unsigned long fn_nir, fn_spirv;                    // library entries made a container / made SPIR-V under the route
    unsigned long nc_hit, nc_miss, nc_refused;         // nircache: memo or disk hit, compiled and stored, bsn_compile refused
    // #711: nc_hit split by the layer that answered it - this process's own memo, its own cache file, or the shared
    // store's file. The three sum to nc_hit.
    unsigned long nc_hit_memo, nc_hit_own, nc_hit_shared;
    unsigned long nc_deferred;                         // bsn_compile refused a visible-function caller: made at pipeline creation
    unsigned long render_nir, render_spirv, compute_nir, compute_spirv;   // pipelines built, by the module kind they run
    unsigned long render_source1;                     // successful render pipelines whose enabled blend reads SRC1_*
    unsigned long fallbacks, refusals, link_refused;   // pipelines rebuilt from SPIR-V; refused (nir); bsn_link refused
    unsigned long recipes_unspooled;                   // #168/#721: recipes no spool took (every one refused or failed)
    unsigned long recipes_too_large;                   // #725: recipes dropped for an input over a recipe's limits
    uint64_t compile_ns_total, compile_ns_max; char compile_max_fn[128];
    unsigned n_reasons; unsigned long reasons_other;   // fallbacks whose reason is not among the first N distinct ones
    nvmtl_route_reason reasons[NVMTL_ROUTE_STATS_REASONS];
    nvmtl_route_recent fns, pls;                       // #105 N4: "fn=" and "pl=" lines
    unsigned n_lost; unsigned long lost_other;         // device.lost lines kept (the first N) and later ones
    char lost[NVMTL_ROUTE_STATS_LOST][NVMTL_ROUTE_STATS_LINE];
    unsigned long recovered;                           // #624: lost exec queues replaced ("device.recovered=", when any)
    // #619: functions made SPIR-V because they are on the override list (each use), the pipelines built from SPIR-V
    // because of one (not fallbacks), and the first N distinct functions with their use count.
    unsigned long overrides, pipelines_override;
    unsigned n_overrides; unsigned long overrides_other;
    nvmtl_route_reason ov[NVMTL_ROUTE_STATS_REASONS];  // what: "<stage>\t<entry>\t<AIR sha prefix>", why: "line <n>"
    unsigned long seq;                                 // changes so far
} nvmtl_route_stats;

static inline int nvmtl_route_stats_enabled(int route) { return route != 0; /* NVMTL_ROUTE_SPIRV */ }

// The layer an nircache hit came from (#711): this process's own memo, its own cache file, or the shared store's file
// of the same name (nvmtl_store_lookup's source in nvmtl_shader_store.h, NVMTLShaderRoute.m nvmtl_bsn_module).
typedef enum {
    NVMTL_NIR_CACHE_HIT_MEMO,    // nvmtl_nir_memo(), the in-process NSCache
    NVMTL_NIR_CACHE_HIT_OWN,     // <cache>/nircache/<name>, this process's writable cache
    NVMTL_NIR_CACHE_HIT_SHARED,  // <store>/nircache/<name>, what shaderfill filled
} nvmtl_nir_cache_hit;

// One nircache hit: the total (unchanged) and the layer that answered it. Every hit is exactly one layer.
static inline void nvmtl_route_stats_hit(nvmtl_route_stats *s, nvmtl_nir_cache_hit layer)
{
    s->nc_hit++;
    switch (layer) {
    case NVMTL_NIR_CACHE_HIT_MEMO: s->nc_hit_memo++; break;
    case NVMTL_NIR_CACHE_HIT_SHARED: s->nc_hit_shared++; break;
    default: s->nc_hit_own++; break;
    }
}

// Call only after graphics pipeline creation succeeds, under the route-stat lock.
// The enabled-blend attachment mask distinguishes consuming source1 from merely
// declaring an Index 1 output. Return true exactly for the first counted success.
static inline int nvmtl_route_stats_source1_built(nvmtl_route_stats *s, unsigned src1_attachments)
{
    if (!src1_attachments) return 0;
    return ++s->render_source1 == 1;
}

// One fallback (what: the pipeline or function, why: the NIR route's refusal). The first NVMTL_ROUTE_STATS_REASONS
// distinct reasons keep the first name they came with and a count; later new reasons only count in reasons_other.
static inline void nvmtl_route_stats_reason(nvmtl_route_stats *s, const char *what, const char *why)
{
    char w[sizeof s->reasons[0].why];
    snprintf(w, sizeof w, "%s", why ? why : "no reason given");
    for (char *p = w; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    for (unsigned i = 0; i < s->n_reasons; i++)
        if (!strcmp(s->reasons[i].why, w)) { s->reasons[i].count++; return; }
    if (s->n_reasons == NVMTL_ROUTE_STATS_REASONS) { s->reasons_other++; return; }
    nvmtl_route_reason *r = &s->reasons[s->n_reasons++];
    snprintf(r->what, sizeof r->what, "%s", what ? what : "?");
    for (char *p = r->what; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    memcpy(r->why, w, sizeof w); r->count = 1;
}
static inline void nvmtl_route_stats_compile(nvmtl_route_stats *s, const char *fn, uint64_t ns)
{
    s->compile_ns_total += ns;
    if (ns > s->compile_ns_max) { s->compile_ns_max = ns; snprintf(s->compile_max_fn, sizeof s->compile_max_fn, "%s", fn ? fn : "?"); }
}

// A field of a tab-separated line: tabs, newlines and carriage returns become blanks; NULL or "" is "-".
static inline void nvmtl_route_stats_field(char *out, size_t cap, const char *v)
{
    snprintf(out, cap, "%s", v && *v ? v : "-");
    for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
}
static inline void nvmtl_route_recent_add(nvmtl_route_recent *r, const char *line)
{
    for (unsigned i = 0; i < r->n; i++)
        if (!strcmp(r->line[i], line)) {
            if (i + 1 < r->n) {
                char keep[NVMTL_ROUTE_STATS_LINE]; memcpy(keep, r->line[i], sizeof keep);
                memmove(r->line[i], r->line[i + 1], (size_t)(r->n - i - 1) * sizeof r->line[0]);
                memcpy(r->line[r->n - 1], keep, sizeof keep);
            }
            return;
        }
    if (r->n == NVMTL_ROUTE_STATS_RECENT) {
        memmove(r->line[0], r->line[1], (size_t)(r->n - 1) * sizeof r->line[0]);
        r->n--; r->dropped++;
    }
    snprintf(r->line[r->n++], sizeof r->line[0], "%s", line);
}
static inline void nvmtl_route_stats_hex(char *out, const uint8_t *sha, unsigned bytes)
{
    if (!sha) { snprintf(out, 3, "-"); return; }
    for (unsigned i = 0; i < bytes; i++) snprintf(out + 2 * i, 3, "%02x", sha[i]);
}
// A function made under the route: "<stage>\t<entry>\t<library sha prefix>\t<bitcode sha prefix>\t<nir|spirv>". The
// library hash is the whole library's SHA-256 (nvmtl_library_origin; NULL: a library with no file), the bitcode's is
// the entry's AIR (the nircache key's input); both shortened to 6 bytes.
static inline void nvmtl_route_stats_fn(nvmtl_route_stats *s, const char *stage, const char *entry,
                                        const uint8_t library_sha[32], const uint8_t bitcode_sha[32], int nir)
{
    char st[24], en[160], ls[13], bs[13], line[NVMTL_ROUTE_STATS_LINE];
    nvmtl_route_stats_field(st, sizeof st, stage); nvmtl_route_stats_field(en, sizeof en, entry);
    nvmtl_route_stats_hex(ls, library_sha, 6); nvmtl_route_stats_hex(bs, bitcode_sha, 6);
    snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%s", st, en, ls, bs, nir ? "nir" : "spirv");
    nvmtl_route_recent_add(&s->fns, line);
}
// #619: one use of the override list: a function made SPIR-V (stage, entry, its AIR's SHA-256 or NULL) by the entry
// on line of the file. Distinct by stage, entry and AIR; the first NVMTL_ROUTE_STATS_REASONS keep a count.
static inline void nvmtl_route_stats_override(nvmtl_route_stats *s, const char *stage, const char *entry, const uint8_t bitcode_sha[32],
                                              unsigned line)
{
    char st[24], en[96], bs[13], what[sizeof s->ov[0].what];
    nvmtl_route_stats_field(st, sizeof st, stage); nvmtl_route_stats_field(en, sizeof en, entry); nvmtl_route_stats_hex(bs, bitcode_sha, 6);
    snprintf(what, sizeof what, "%s\t%s\t%s", st, en, bs);
    s->overrides++;
    for (unsigned i = 0; i < s->n_overrides; i++)
        if (!strcmp(s->ov[i].what, what)) { s->ov[i].count++; return; }
    if (s->n_overrides == NVMTL_ROUTE_STATS_REASONS) { s->overrides_other++; return; }
    nvmtl_route_reason *r = &s->ov[s->n_overrides++];
    memcpy(r->what, what, sizeof what); snprintf(r->why, sizeof r->why, "line %u", line); r->count = 1;
}
// A pipeline built: "<render|compute>\t<vertex entry>\t<fragment or kernel entry>\t<nir|spirv>\t<pixel-sampler variant
// yes|no>". A compute pipeline's vertex entry is "-", so is a render pipeline's missing fragment stage.
static inline void nvmtl_route_stats_pl(nvmtl_route_stats *s, int compute, const char *vertex, const char *other, int nir, int pixel)
{
    char v[112], o[112], line[NVMTL_ROUTE_STATS_LINE];
    nvmtl_route_stats_field(v, sizeof v, compute ? NULL : vertex); nvmtl_route_stats_field(o, sizeof o, other);
    snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%s", compute ? "compute" : "render", v, o, nir ? "nir" : "spirv", pixel ? "yes" : "no");
    nvmtl_route_recent_add(&s->pls, line);
}
// A lost device: "<unix time with ms>\t<what failed>". The first NVMTL_ROUTE_STATS_LOST are kept, later ones counted.
static inline void nvmtl_route_stats_lost(nvmtl_route_stats *s, double when_s, const char *what)
{
    if (s->n_lost == NVMTL_ROUTE_STATS_LOST) { s->lost_other++; return; }
    char w[200]; nvmtl_route_stats_field(w, sizeof w, what);
    snprintf(s->lost[s->n_lost++], sizeof s->lost[0], "%.3f\t%s", when_s, w);
}

// The writer's clock. mark: a counter changed at now; returns -1 when a write is already scheduled, else the delay
// in ns after which to write (0: now). fired: the scheduled write ran at now.
typedef struct { uint64_t last; int scheduled, written; } nvmtl_route_stats_clock;
static inline int64_t nvmtl_route_stats_mark(nvmtl_route_stats_clock *c, uint64_t now, uint64_t period)
{
    if (c->scheduled) return -1;
    c->scheduled = 1;
    if (!c->written || now >= c->last + period) return 0;
    return (int64_t)(c->last + period - now);
}
static inline void nvmtl_route_stats_fired(nvmtl_route_stats_clock *c, uint64_t now) { c->scheduled = 0; c->written = 1; c->last = now; }

// .nvmtl-route.<program>.<uid>, the program name reduced to [A-Za-z0-9._-]. 0 on success.
static inline int nvmtl_route_stats_name(const char *prog, unsigned uid, char *out, size_t cap)
{
    char p[64]; size_t i = 0;
    for (const char *q = prog && *prog ? prog : "unknown"; *q && i < sizeof p - 1; q++)
        p[i++] = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '.' || *q == '-' || *q == '_' ? *q : '_';
    p[i] = 0;
    const int n = snprintf(out, cap, NVMTL_ROUTE_STATS_PREFIX "%s.%u", p, uid);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

// The file's text: one "key=value" per line, then one "fallback=<count>\t<what>\t<why>" line per kept reason, the
// override counts and one "override=<count>\t<stage>\t<entry>\t<AIR sha prefix>\tline <n>" line per kept function (#619),
// then the fn= lines, the pl= lines (oldest first) and the device.lost= lines.
static inline int nvmtl_route_stats_format(const nvmtl_route_stats *s, const char *route_text, const char *plugin,
                                           const char *program, int pid, const char *nircache, long now_s, char *out, size_t cap)
{
    size_t n = 0;
#define NVMTL_RS_PUT(...) do { const int k_ = snprintf(out + n, n < cap ? cap - n : 0, __VA_ARGS__); if (k_ < 0) return -1; n += (size_t)k_; } while (0)
    NVMTL_RS_PUT("nvmtl-route-stats 1\n%s\nplugin=%s\nprogram=%s\npid=%d\nwritten=%ld\nseq=%lu\nnircache=%s\n",
                 route_text ? route_text : "route=?", plugin ? plugin : "?", program ? program : "?", pid, now_s, s->seq,
                 nircache ? nircache : "none");
    NVMTL_RS_PUT("functions.nir=%lu\nfunctions.spirv=%lu\n", s->fn_nir, s->fn_spirv);
    NVMTL_RS_PUT("nircache.hit=%lu\nnircache.miss=%lu\nnircache.refused=%lu\nnircache.deferred=%lu\n", s->nc_hit, s->nc_miss, s->nc_refused, s->nc_deferred);
    // #711: the same hits by the layer that answered (the three sum to nircache.hit above).
    NVMTL_RS_PUT("nircache.hit.memo=%lu\nnircache.hit.own=%lu\nnircache.hit.shared=%lu\n", s->nc_hit_memo, s->nc_hit_own, s->nc_hit_shared);
    NVMTL_RS_PUT("pipelines.render.nir=%lu\npipelines.render.spirv=%lu\npipelines.render.source1=%lu\npipelines.compute.nir=%lu\npipelines.compute.spirv=%lu\n",
                 s->render_nir, s->render_spirv, s->render_source1, s->compute_nir, s->compute_spirv);
    NVMTL_RS_PUT("fallbacks=%lu\nrefusals=%lu\nlink.refused=%lu\n", s->fallbacks, s->refusals, s->link_refused);
    NVMTL_RS_PUT("recipes.unspooled=%lu\nrecipes.too_large=%lu\n", s->recipes_unspooled, s->recipes_too_large);
    NVMTL_RS_PUT("compile.ms.total=%.1f\ncompile.ms.max=%.1f\ncompile.max.function=%s\n", s->compile_ns_total / 1e6,
                 s->compile_ns_max / 1e6, s->compile_max_fn[0] ? s->compile_max_fn : "-");
    NVMTL_RS_PUT("fallback.reasons=%u\nfallback.other=%lu\n", s->n_reasons, s->reasons_other);
    for (unsigned i = 0; i < s->n_reasons; i++)
        NVMTL_RS_PUT("fallback=%lu\t%s\t%s\n", s->reasons[i].count, s->reasons[i].what, s->reasons[i].why);
    NVMTL_RS_PUT("overrides=%lu\npipelines.override=%lu\noverride.functions=%u\noverride.other=%lu\n", s->overrides,
                 s->pipelines_override, s->n_overrides, s->overrides_other);
    for (unsigned i = 0; i < s->n_overrides; i++)
        NVMTL_RS_PUT("override=%lu\t%s\t%s\n", s->ov[i].count, s->ov[i].what, s->ov[i].why);
    NVMTL_RS_PUT("functions.recent=%u\nfunctions.recent.dropped=%lu\n", s->fns.n, s->fns.dropped);
    for (unsigned i = 0; i < s->fns.n; i++) NVMTL_RS_PUT("fn=%s\n", s->fns.line[i]);
    NVMTL_RS_PUT("pipelines.recent=%u\npipelines.recent.dropped=%lu\n", s->pls.n, s->pls.dropped);
    for (unsigned i = 0; i < s->pls.n; i++) NVMTL_RS_PUT("pl=%s\n", s->pls.line[i]);
    if (s->n_lost) NVMTL_RS_PUT("device.lost.other=%lu\n", s->lost_other);
    for (unsigned i = 0; i < s->n_lost; i++) NVMTL_RS_PUT("device.lost=%s\n", s->lost[i]);
    if (s->recovered) NVMTL_RS_PUT("device.recovered=%lu\n", s->recovered);
#undef NVMTL_RS_PUT
    return n < cap ? (int)n : -1;
}

// Replaces dir/name with text: written to dir/name.<pid>.tmp (O_EXCL, O_NOFOLLOW, 0644), then renamed over it, so a
// reader sees the old or the new file whole. Refuses a dir that is a link. 0, or -1 with errno.
static inline int nvmtl_route_stats_write(const char *dir, const char *name, const char *text, size_t len)
{
    struct stat st; char path[1024], tmp[1100];
    if (lstat(dir, &st)) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path ||
        snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid()) >= (int)sizeof tmp) { errno = ENAMETOOLONG; return -1; }
    unlink(tmp);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t done = 0; int bad = 0;
    while (done < len) {
        const ssize_t k = write(fd, text + done, len - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { bad = 1; break; }
        done += (size_t)k;
    }
    fchmod(fd, 0644);   // readable whatever the writer's umask
    if (close(fd)) bad = 1;
    if (bad || rename(tmp, path)) { const int e = errno; unlink(tmp); errno = e; return -1; }
    return 0;
}
// #105 N4: a sandboxed process (mediaanalysisd: EPERM on the spool) writes the file under the same name in the folder
// its plugin log goes to, its own temporary directory (~/Library/Containers/<bundle id>/Data/tmp/ for an app sandbox).
// The folder of log_path into out, without the trailing '/'; -1 when there is none or it does not fit.
static inline int nvmtl_route_stats_own_dir(const char *log_path, char *out, size_t cap)
{
    const char *slash = log_path ? strrchr(log_path, '/') : NULL;
    if (!slash || slash == log_path || (size_t)(slash - log_path) >= cap) return -1;
    memcpy(out, log_path, (size_t)(slash - log_path)); out[slash - log_path] = 0;
    return 0;
}
// #623: the folders a route file (counter file, refusal record, AIR) is written to, tried in this order: the spool
// when may_create(spool) says this process may create files there (nvmtl_sandbox_may_create asks the sandbox without
// trying, so a refusing profile logs no denial), then the folder of log_path (own, the process's own temporary
// directory) when it is another folder. dirs[] gets 0-2 entries; their count is returned.
static inline int nvmtl_route_stats_dirs(const char *spool, int (*may_create)(const char *dir), const char *log_path,
                                         char *own, size_t cap, const char *dirs[2])
{
    int nd = 0;
    if (may_create(spool)) dirs[nd++] = spool;
    if (!nvmtl_route_stats_own_dir(log_path, own, cap) && strcmp(own, spool)) dirs[nd++] = own;
    return nd;
}
#endif
