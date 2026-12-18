// #123 fix 4 (bigsurf-metal-opt 0x04): the submit-fence pool (nvmtl_fence_pool.h). The fences are doubles with the
// state a binary syncobj has: signalled or not, and the submit that last signalled it.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra tests/FencePoolTests.c -o FencePoolTests && ./FencePoolTests
// Thread check: xcrun clang -fsanitize=thread -Wall -Wextra tests/FencePoolTests.c -o FencePoolTestsT && ./FencePoolTestsT
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "../plugin/nvmtl_fence_pool.h"

#define H(n) ((void *)(uintptr_t)(n))

typedef struct { _Atomic int signalled; _Atomic unsigned submit; } fake_fence;
static int fake_reset(void *ctx, void *h) { (void)ctx; atomic_store(&((fake_fence *)h)->signalled, 0); return 0; }
static int fake_reset_fails(void *ctx, void *h) { (void)ctx; (void)h; return 1; }

// The interleaving of the witness failure, run many times: thread A finishes submit k (its fence signalled by k), thread
// B submits k+1 at the same moment and takes a fence from the pool. A fence B takes must never be signalled yet:
// a signalled one would satisfy B's wait before its own work ran.
static nvmtl_fpool g_pool; static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static fake_fence g_f[8];
static _Atomic unsigned g_seen_signalled, g_taken;
enum { ROUNDS = 200000 };
static void *submitter(void *arg) {
    (void)arg;
    for (unsigned k = 0; k < ROUNDS; k++) {
        fake_fence *f = nvmtl_fpool_take_locked(&g_pool, &g_lock);
        if (!f) continue;
        atomic_fetch_add(&g_taken, 1);
        if (atomic_load(&f->signalled)) atomic_fetch_add(&g_seen_signalled, 1);
        // B's submit: the GPU signals it (the wait returned success), then B's finish recycles it.
        atomic_store(&f->submit, k); atomic_store(&f->signalled, 1);
        if (!nvmtl_fpool_recycle(&g_pool, &g_lock, f, fake_reset, NULL)) assert(0);
    }
    return NULL;
}

int main(void) {
    nvmtl_fpool p = {{0}, 0};
    assert(!nvmtl_fpool_take(&p));                                  // empty: the submit makes a fence
    assert(nvmtl_fpool_put(&p, H(1)) && nvmtl_fpool_take(&p) == H(1) && !nvmtl_fpool_take(&p));   // reused once
    assert(!nvmtl_fpool_put(&p, NULL) && p.n == 0);
    for (uint32_t i = 0; i < NVMTL_FPOOL_CAP; i++) assert(nvmtl_fpool_put(&p, H(100 + i)));
    assert(!nvmtl_fpool_put(&p, H(7)) && p.n == NVMTL_FPOOL_CAP);   // full: the caller destroys it
    for (uint32_t i = NVMTL_FPOOL_CAP; i-- > 0; ) assert(nvmtl_fpool_take(&p) == H(100 + i));  // each one handed out once
    assert(!nvmtl_fpool_take(&p));

    {   // recycle: reset before the fence is visible; a failed reset or a full pool hands it back for destruction.
        pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER; nvmtl_fpool q = {{0}, 0};
        fake_fence f = { 1, 5 };
        assert(nvmtl_fpool_recycle(&q, &lk, &f, fake_reset, NULL) == 1 && q.n == 1 && !atomic_load(&f.signalled));
        assert(nvmtl_fpool_take_locked(&q, &lk) == &f && q.n == 0);
        fake_fence g = { 1, 6 };
        assert(nvmtl_fpool_recycle(&q, &lk, &g, fake_reset_fails, NULL) == 0 && q.n == 0);   // still signalled: not pooled
        assert(nvmtl_fpool_recycle(&q, &lk, NULL, fake_reset, NULL) == 0);
        for (uint32_t i = 0; i < NVMTL_FPOOL_CAP; i++) assert(nvmtl_fpool_put(&q, H(200 + i)));
        fake_fence h = { 1, 7 };
        assert(nvmtl_fpool_recycle(&q, &lk, &h, fake_reset, NULL) == 0 && q.n == NVMTL_FPOOL_CAP);
    }
    {   // Two finishers and two submitters racing over a few fences.
        for (int i = 0; i < 8; i++) { atomic_store(&g_f[i].signalled, 1); assert(nvmtl_fpool_recycle(&g_pool, &g_lock, &g_f[i], fake_reset, NULL)); }
        pthread_t t[4];
        for (int i = 0; i < 4; i++) assert(!pthread_create(&t[i], NULL, submitter, NULL));
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
        assert(atomic_load(&g_taken) > 0 && atomic_load(&g_seen_signalled) == 0);
        assert(g_pool.n == 8);                                       // every fence back, none lost or doubled
        for (int i = 0; i < 8; i++) for (int j = i + 1; j < 8; j++) assert(g_pool.h[i] != g_pool.h[j]);
    }
    return 0;
}
