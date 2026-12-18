// #334, host tests only (EncodeCostTests clock): an inserted library that counts the clock_gettime_nsec_np(
// CLOCK_MONOTONIC_RAW) calls made on one thread (dyld honours __interpose only in inserted images).
// Build: xcrun clang -arch x86_64 -dynamiclib -Wall -Wextra -Werror tests/ClockCount.c -o libclockcount.dylib
// Run:   DYLD_INSERT_LIBRARIES=<shim>:libclockcount.dylib ./EncodeCostTests <bundle> clock
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

static _Atomic(pthread_t) g_thread;
static _Atomic unsigned long g_reads;
__attribute__((visibility("default"))) void clockcount_thread(pthread_t t) { atomic_store(&g_thread, t); }
__attribute__((visibility("default"))) unsigned long clockcount_reads(void) { return atomic_load(&g_reads); }
static uint64_t counted(clockid_t id)
{
    pthread_t t = atomic_load(&g_thread);
    if (id == CLOCK_MONOTONIC_RAW && t && pthread_equal(pthread_self(), t)) atomic_fetch_add(&g_reads, 1);
    return clock_gettime_nsec_np(id);
}
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *with, *what; } g_interpose =
    { (const void *)counted, (const void *)clock_gettime_nsec_np };
