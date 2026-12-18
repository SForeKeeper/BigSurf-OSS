/*
 * The per-IOSurface write-fence table (glue/xnu/uapi/bsxe_surface_fence.c, compiled as is) against host doubles of
 * dma_fence and the syncobj lookup (stubs/surface_fence_env.h). Run by tools/tests/test_xe_surface_fence.py.
 */
#include <stdio.h>
#include <string.h>

#define NFENCES_OUT 16

#include "../../glue/xnu/uapi/bsxe_surface_fence.c"

/* Waitboost hook doubles (bsxe_boost.h): each non-zero begin is a token that exactly one done must name. */
static int boost_on = 1;
static u64 next_token, outstanding[NFENCES_OUT];
static int n_out, begins, dones, dones_signaled, done_zero;

uint64_t bsxe_boost_wait_begin(void)
{
    ++begins;
    if (!boost_on) return 0;
    assert(n_out < NFENCES_OUT);
    outstanding[n_out++] = ++next_token;
    return next_token;
}

void bsxe_boost_wait_done(uint64_t begin, int signaled)
{
    if (begin == 0) { ++done_zero; return; }
    for (int i = 0; i < n_out; i++)
        if (outstanding[i] == begin) {
            outstanding[i] = outstanding[--n_out];
            ++dones;
            dones_signaled += signaled != 0;
            return;
        }
    assert(!"done without a begin, or a second done");
}

#define NFENCES 80
static struct dma_fence fences[NFENCES];
static struct drm_file file;
static int calls;
static void *last_ctx;

static void on_signal(void *ctx) { ++calls; last_ctx = ctx; }

static struct dma_fence *mk(int i, u64 context, u64 seqno)
{
    struct dma_fence *f = &fences[i];
    memset(f, 0, sizeof(*f));
    f->context = context;
    f->seqno = seqno;
    f->refs = 1;   /* the test's own */
    return f;
}

/* record fence f for surface through syncobj handle 1 */
static int set(u32 surface, struct dma_fence *f)
{
    struct bsxe_surface_write_fence a = { surface, 1, 0, 0 };
    file.exists[1] = true;
    file.syncobj[1] = f;
    return bsxe_surface_fence_set(&file, &a);
}

static struct BsxeSurfaceWait arm_id(u32 surface, u64 identity)
{
    struct BsxeSurfaceWait w = { BSXE_SURFACE_WAIT_VERSION, surface, identity, on_signal, &file, 99, 0, (void *)1 };
    assert(bsxe_surface_wait_arm(&w) == 0);
    assert(w.state == 2 ? w.wait != NULL : w.wait == NULL);
    return w;
}

/* the tests that predate #676 attach no identity: 0 keeps the ID-only behaviour */
static struct BsxeSurfaceWait arm(u32 surface) { return arm_id(surface, 0); }

static void all_returned(void)
{
    bsxe_surface_fence_reset();
    for (int i = 0; i < NFENCES; i++) assert(fences[i].refs <= 1);
    assert(kmalloc_live == 0);
    assert(!bsxe_surface_lock.held);
    assert(n_out == 0 && done_zero == 0);   /* every begin had its done */
}

/* #676: the kernel reuses an IOSurfaceID after a destroy, so the ID alone must not return the old surface's fence */
static void reuse(void)
{
    struct dma_fence *f = mk(0, 42, 1);
    assert(set(42, f) == 0 && f->refs == 2);
    struct BsxeSurfaceWait w = arm_id(42, 0x1000);
    assert(w.state == 2 && f->refs == 3);                            /* the first consumer adopts its identity */
    bsxe_surface_wait_end(w.wait);

    w = arm_id(42, 0x1000);
    assert(w.state == 2 && f->refs == 3);                            /* the same surface keeps finding its fence */
    bsxe_surface_wait_end(w.wait);

    assert(set(42, mk(1, 43, 1)) == 0 && f->refs == 1);              /* the id is reused: a new surface's writer */
    w = arm_id(42, 0x2000);
    assert(w.state == 0 && calls == 0);                              /* the old surface's fence is dropped, not run */
    w = arm_id(42, 0x2000);
    assert(w.state == 0);                                            /* and the slot is gone, not re-adopted */

    struct dma_fence *n = mk(2, 44, 1);
    assert(set(42, n) == 0 && n->refs == 2);
    w = arm_id(42, 0x2000);
    assert(w.state == 2 && n->refs == 3);                            /* the new surface's own fence is found */
    fence_signal(n, 0);
    assert(calls == 1);
    bsxe_surface_wait_end(w.wait);
    calls = 0;
    all_returned();
}

/* a version-1 caller would read the identity field as its fn: refused rather than misread */
static void versions(void)
{
    struct BsxeSurfaceWait w = { 1, 7, 0, on_signal, &file, 99, 0, (void *)1 };
    assert(bsxe_surface_wait_arm(&w) == EINVAL);
    assert(bsxe_surface_lock.held == 0 && kmalloc_live == 0);
    assert(set(7, mk(0, 7, 1)) == 0);                                /* the current version still arms */
    w = arm_id(7, 0x10);
    assert(w.state == 2);
    bsxe_surface_wait_end(w.wait);
    all_returned();
}

static void errors(void)
{
    struct bsxe_surface_write_fence a = { 1, 5, 0, 0 };
    memset(&file, 0, sizeof(file));
    assert(bsxe_surface_fence_set(&file, &a) == ENOENT);            /* unknown handle */
    file.exists[5] = true;
    assert(bsxe_surface_fence_set(&file, &a) == EINVAL);            /* syncobj without a fence */
    file.syncobj[5] = mk(0, 1, 1);
    a.flags = 1;
    assert(bsxe_surface_fence_set(&file, &a) == EINVAL);
    a.flags = 0; a.pad = 1;
    assert(bsxe_surface_fence_set(&file, &a) == EINVAL);
    assert(fences[0].refs == 1);
    all_returned();
}

static void replacement(void)
{
    struct dma_fence *f5 = mk(0, 7, 5), *f3 = mk(1, 7, 3), *f9 = mk(2, 7, 9), *g = mk(3, 8, 1);
    assert(set(10, f5) == 0 && f5->refs == 2);
    assert(set(10, f3) == 0 && f3->refs == 1 && f5->refs == 2);   /* earlier, same context: kept */
    assert(set(10, f9) == 0 && f9->refs == 2 && f5->refs == 1);   /* later, same context: replaces */
    assert(set(10, g) == 0 && g->refs == 2 && f9->refs == 1);     /* other context: replaces */
    struct BsxeSurfaceWait w = arm(10);
    assert(w.state == 2 && g->refs == 3);
    fence_signal(g, 0);
    assert(calls == 1 && last_ctx == &file);
    bsxe_surface_wait_end(w.wait);
    calls = 0;
    all_returned();
}

static void capacity(void)
{
    for (int i = 0; i < 64; i++) assert(set(100 + i, mk(i, 100 + i, 1)) == 0);
    struct dma_fence *extra = mk(70, 500, 1);
    assert(set(999, extra) == ENOSPC && extra->refs == 1);
    assert(set(100, mk(71, 600, 1)) == 0);                          /* the surface's own slot is still taken */
    assert(fences[0].refs == 1);
    fence_signal(&fences[5], 0);
    assert(set(999, extra) == 0 && extra->refs == 2 && fences[5].refs == 1);   /* reuses the signaled slot */
    assert(arm(105).state == 0);                                     /* its old surface has no slot now */
    assert(set(998, mk(72, 700, 1)) == ENOSPC);
    all_returned();
}

/* #100 D4 drag stage 1e: an empty slot before a signaled one, then the signaled one registered longest ago */
static void retention(void)
{
    struct dma_fence *kept = mk(0, 1, 1);
    assert(set(1, kept) == 0);
    fence_signal(kept, 0);
    for (int i = 1; i <= 62; i++) {                                  /* 62 other surfaces, signaled as they land */
        assert(set(100 + i, mk(i, 100 + i, 1)) == 0);
        fence_signal(&fences[i], 0);
    }
    assert(arm(1).state == 1 && kept->refs == 2);                    /* still found, signaled */
    assert(set(163, mk(63, 163, 1)) == 0);                           /* the last empty slot */
    fence_signal(&fences[63], 0);
    assert(arm(1).state == 1);

    assert(set(1, mk(64, 2, 1)) == 0 && kept->refs == 1);            /* surface 1 registers again: now the newest */
    fence_signal(&fences[64], 0);
    assert(set(900, mk(65, 900, 1)) == 0 && fences[1].refs == 1);   /* full and all signaled: surface 101 goes */
    assert(arm(101).state == 0 && arm(1).state == 1 && arm(102).state == 1);
    assert(set(901, mk(66, 901, 1)) == 0 && fences[2].refs == 1);   /* then surface 102 */
    assert(arm(102).state == 0 && arm(103).state == 1);
    all_returned();

    for (int i = 0; i < 64; i++) assert(set(200 + i, mk(i, 200 + i, 1)) == 0);
    struct dma_fence *extra = mk(70, 500, 1);
    assert(set(999, extra) == ENOSPC && extra->refs == 1);           /* all pending: nothing is evicted */
    for (int i = 0; i < 64; i++) assert(fences[i].refs == 2);
    all_returned();
}

static void arming(void)
{
    struct BsxeSurfaceWait w = arm(1);
    assert(w.state == 0);                                            /* no slot */

    struct dma_fence *f = mk(0, 1, 1);
    assert(set(1, f) == 0);
    fence_signal(f, 0);
    w = arm(1);
    assert(w.state == 1 && f->refs == 2 && calls == 0);              /* recorded, already signaled */

    for (int err = 0; err < 2; err++) {
        f = mk(1 + err, 2 + err, 1);
        assert(set(2, f) == 0);
        w = arm(2);
        assert(w.state == 2 && f->refs == 3);
        fence_signal(f, err ? -ETIME : -ECANCELED);
        fence_signal(f, 0);
        assert(calls == 1);
        bsxe_surface_wait_end(w.wait);
        assert(f->refs == 2 && calls == 1);
        calls = 0;
    }

    f = mk(3, 4, 1);                                                 /* signal between lookup and add_callback */
    assert(set(3, f) == 0);
    signal_on_add = f;
    w = arm(3);
    signal_on_add = NULL;
    assert(w.state == 1 && f->refs == 2 && calls == 0);

    f = mk(4, 5, 1);                                                 /* end before signal: fn never runs */
    assert(set(4, f) == 0);
    w = arm(4);
    assert(w.state == 2);
    bsxe_surface_wait_end(w.wait);
    fence_signal(f, 0);
    assert(calls == 0 && f->refs == 2);

    f = mk(5, 6, 1);                                                 /* reset with an armed wait */
    assert(set(5, f) == 0);
    w = arm(5);
    bsxe_surface_fence_reset();
    assert(f->refs == 2);
    fence_signal(f, 0);
    assert(calls == 1);
    bsxe_surface_wait_end(w.wait);
    calls = 0;

    kmalloc_fail = 1;
    struct BsxeSurfaceWait n = { BSXE_SURFACE_WAIT_VERSION, 5, 0, on_signal, NULL, 0, 0, NULL };
    assert(bsxe_surface_wait_arm(&n) == ENOMEM);
    kmalloc_fail = 0;
    all_returned();
}

/* #109 O6: one begin and one done per armed wait, the begin before the callback can run */
static void hooks(void)
{
    struct dma_fence *f;
    struct BsxeSurfaceWait w;
    const int b0 = begins, d0 = dones, s0 = dones_signaled;

    assert(arm(50).state == 0);                                       /* no fence: no hook */
    f = mk(0, 50, 1);
    assert(set(50, f) == 0);
    fence_signal(f, 0);
    assert(arm(50).state == 1 && begins == b0);                        /* signalled at lookup: no hook */

    f = mk(1, 51, 1);                                                 /* signalled, then ended */
    assert(set(51, f) == 0);
    w = arm(51);
    assert(w.state == 2 && begins == b0 + 1 && n_out == 1);
    fence_signal(f, 0);
    assert(n_out == 0 && dones == d0 + 1 && dones_signaled == s0 + 1);
    bsxe_surface_wait_end(w.wait);
    assert(dones == d0 + 1);

    f = mk(2, 52, 1);                                                 /* ended unsignalled, signalled later */
    assert(set(52, f) == 0);
    w = arm(52);
    bsxe_surface_wait_end(w.wait);
    assert(dones == d0 + 2 && dones_signaled == s0 + 1);
    fence_signal(f, 0);
    assert(dones == d0 + 2);

    f = mk(3, 53, 1);                                                 /* signalled between lookup and add */
    assert(set(53, f) == 0);
    signal_on_add = f;
    w = arm(53);
    signal_on_add = NULL;
    assert(w.state == 1 && begins == b0 + 3 && dones == d0 + 3 && dones_signaled == s0 + 1);

    f = mk(4, 54, 1);                                                 /* callback runs as soon as it is added */
    assert(set(54, f) == 0);
    signal_after_add = f;
    w = arm(54);
    signal_after_add = NULL;
    assert(w.state == 2 && dones == d0 + 4 && dones_signaled == s0 + 2 && done_zero == 0);
    bsxe_surface_wait_end(w.wait);
    assert(dones == d0 + 4);

    f = mk(5, 55, 1);                                                 /* recorded fence replaced while armed */
    assert(set(55, f) == 0);
    w = arm(55);
    assert(set(55, mk(6, 55, 2)) == 0 && f->refs == 2);
    fence_signal(f, 0);
    assert(dones == d0 + 5 && dones_signaled == s0 + 3);
    bsxe_surface_wait_end(w.wait);

    f = mk(7, 57, 1);                                                 /* armed wait's slot evicted after signal */
    assert(set(57, f) == 0);
    w = arm(57);
    fence_signal(f, 0);
    for (int i = 0; i < 64; i++) (void)set(300 + i, mk(10 + i, 300 + i, 1));   /* fills the table: 57 goes */
    assert(arm(57).state == 0 && dones == d0 + 6 && dones_signaled == s0 + 4);
    bsxe_surface_wait_end(w.wait);
    assert(dones == d0 + 6);
    all_returned();

    f = mk(8, 58, 1);                                                 /* teardown with an armed wait */
    assert(set(58, f) == 0);
    w = arm(58);
    bsxe_surface_fence_reset();
    bsxe_surface_wait_end(w.wait);
    assert(dones == d0 + 7 && dones_signaled == s0 + 4);

    boost_on = 0;                                                     /* waitboost off: begin 0, done of 0 */
    f = mk(9, 59, 1);
    assert(set(59, f) == 0);
    w = arm(59);
    fence_signal(f, 0);
    bsxe_surface_wait_end(w.wait);
    assert(done_zero == 1 && dones == d0 + 7);
    done_zero = 0;
    boost_on = 1;
    all_returned();
}

int main(void)
{
    errors();
    replacement();
    capacity();
    retention();
    arming();
    reuse();
    versions();
    hooks();
    printf("surface fence all PASS\n");
    return 0;
}
