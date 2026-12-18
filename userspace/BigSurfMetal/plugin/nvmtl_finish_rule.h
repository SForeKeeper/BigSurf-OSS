#ifndef NVMTL_FINISH_RULE_H
#define NVMTL_FINISH_RULE_H
#include <stddef.h>
#include <string.h>

// #921 (SM1): CoreAnimation's throttle finish. On a device without MTLGPUFamilyApple3 (every Intel Mac's, so this
// plugin's) CA::OGL::new_metal_context sets a finish interval of 128, and CA::OGL::MetalContext::set_surface calls
// finish() at every 128th counted destination switch of a render; finish() is flush(true) and -waitUntilCompleted on
// the buffer it just committed (QuartzCore 26.7.1: new_metal_context +4514..+4534, set_surface +281..+366). On Apple
// GPUs CoreAnimation only flushes there, so nothing after the call reads what the buffer wrote: the wait only bounds
// how far the CPU runs ahead. With bigsurf-metal-opt bit 0x400 in WindowServer, that one call returns once the buffer
// is submitted (-waitUntilScheduled's wait), while fewer than `bound` parts of other buffers are on the GPU; every
// other caller, a buffer with an error, and a call at the bound keep the full wait.
//
// The call site is recognised by the two return addresses above -waitUntilCompleted (its caller and the caller's
// caller), resolved with dladdr to these names; verdicts are kept per address pair in a 4-entry table.
#define NVFR_SYM_FINISH "_ZN2CA3OGL12MetalContext6finishEv"
#define NVFR_SYM_SET_SURFACE "_ZN2CA3OGL12MetalContext11set_surfaceEPNS0_7SurfaceE"
enum { NVFR_WAIT = 0, NVFR_SUBMITTED = 1 };
// on: WindowServer and the bit; throttle_site: the caller pair is finish < set_surface; error: the buffer has failed;
// inflight: parts of other buffers submitted and not yet finished; bound: half of the submit-ahead cap (8 of 16).
typedef struct { int on, throttle_site, error; unsigned inflight, bound; } nvfr_in;
static inline int nvfr_decide(const nvfr_in *i)
{ return i->on && i->throttle_site && !i->error && i->inflight < i->bound ? NVFR_SUBMITTED : NVFR_WAIT; }

// The caller pair's names: caller (the function that called -waitUntilCompleted) and its caller.
static inline int nvfr_site_names(const char *caller, const char *caller2)
{ return caller && caller2 && !strcmp(caller, NVFR_SYM_FINISH) && !strcmp(caller2, NVFR_SYM_SET_SURFACE); }

enum { NVFR_SITES = 4 };
typedef struct { const void *a, *b; int verdict; } nvfr_site;
typedef struct { nvfr_site s[NVFR_SITES]; unsigned used, next; } nvfr_sites;
// The kept verdict for the pair, or -1 when it has none.
static inline int nvfr_site_get(const nvfr_sites *t, const void *a, const void *b)
{
    for (unsigned i = 0; i < t->used; i++) if (t->s[i].a == a && t->s[i].b == b) return t->s[i].verdict;
    return -1;
}
// Keeps a verdict, replacing the oldest entry when all four are taken.
static inline void nvfr_site_put(nvfr_sites *t, const void *a, const void *b, int verdict)
{
    nvfr_site *e = t->used < NVFR_SITES ? &t->s[t->used++] : &t->s[t->next++ % NVFR_SITES];
    e->a = a; e->b = b; e->verdict = verdict;
}
#endif
