/* #458: time libva's actual coded-buffer completion call without changing it.
 * This measures the blocking vaSyncBuffer call plus driver/API overhead, not
 * full encode cost, input I/O, or GPU execution duration. Per-call logging is
 * opt-in through BIGSURF_VA_SYNC_PER_CALL=1; default E4 aggregation is unchanged.
 * VA_INVALID_ID capability probes are excluded. */
#ifndef __APPLE__
#define _GNU_SOURCE
#endif
#include <va/va.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#ifndef __APPLE__
#include <dlfcn.h>
#endif

static _Atomic uint64_t calls, total_ns, max_ns, failed;
static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}
#ifndef __APPLE__
static VAStatus (*next_sync)(VADisplay, VABufferID, uint64_t);
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void resolve(void)
{
    *(void **)(&next_sync) = dlsym(RTLD_NEXT, "vaSyncBuffer");
    if (!next_sync) { fputs("va-sync-time: missing original vaSyncBuffer\n", stderr); abort(); }
}
#define FORWARD_SYNC(dpy, buf, timeout) (pthread_once(&once, resolve), next_sync(dpy, buf, timeout))
#else
/* dyld interposition leaves this image's call to the replacee bound to the
 * original function. Other images' calls are redirected to timed_sync. */
#define FORWARD_SYNC(dpy, buf, timeout) vaSyncBuffer(dpy, buf, timeout)
#endif

#ifdef __APPLE__
static VAStatus timed_sync(VADisplay dpy, VABufferID buf, uint64_t timeout_ns)
#else
VAStatus vaSyncBuffer(VADisplay dpy, VABufferID buf, uint64_t timeout_ns)
#endif
{
    uint64_t start = monotonic_ns();
    VAStatus status = FORWARD_SYNC(dpy, buf, timeout_ns);
    uint64_t elapsed = monotonic_ns() - start;
    if (buf != VA_INVALID_ID) {
        uint64_t sequence = atomic_fetch_add(&calls, 1);
        /* Opt-in only; time excludes logging. async_depth=1/no-B caller emits
         * packet PTS records to correlate these actual coded-buffer waits. */
        const char *per_call = getenv("BIGSURF_VA_SYNC_PER_CALL");
        if (per_call && per_call[0] == '1')
            fprintf(stderr, "va-sync-call: sequence=%llu buffer=%u status=%d blocking_api_ns=%llu\n",
                    (unsigned long long)sequence, buf, status, (unsigned long long)elapsed);
        atomic_fetch_add(&total_ns, elapsed);
        if (status != VA_STATUS_SUCCESS) atomic_fetch_add(&failed, 1);
        uint64_t largest = atomic_load(&max_ns);
        while (elapsed > largest && !atomic_compare_exchange_weak(&max_ns, &largest, elapsed)) {}
    }
    return status;
}
#ifdef __APPLE__
__attribute__((used)) static struct {
    const void *replacement;
    const void *replacee;
} interpose_sync __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(uintptr_t)&timed_sync,
    (const void *)(uintptr_t)&vaSyncBuffer
};
#endif
__attribute__((destructor)) static void report(void)
{
    uint64_t count = atomic_load(&calls);
    fprintf(stderr, "va-sync-time: calls=%llu failures=%llu total_ns=%llu mean_ns=%.0f max_ns=%llu\n",
            (unsigned long long)count, (unsigned long long)atomic_load(&failed),
            (unsigned long long)atomic_load(&total_ns),
            count ? (double)atomic_load(&total_ns) / count : 0,
            (unsigned long long)atomic_load(&max_ns));
}
