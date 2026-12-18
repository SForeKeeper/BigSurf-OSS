// Host-only interposition for EncodeCostTests' gates cases. The bundle runs its normal draw, queue and report code.
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

static _Atomic unsigned counts[4];
void bs_diagnostic_test_counts(unsigned out[4]) {
    for (unsigned i = 0; i < 4; i++) out[i] = atomic_load(&counts[i]);
}
static int bootargs(const char *name, void *out, size_t *size, void *in, size_t len) {
    if (!strcmp(name, "kern.bootargs")) {
        const char *args = getenv("BS_TEST_BOOTARGS");
        if (!args || !size) return -1;
        size_t required = strlen(args) + 1;
        if (out && *size < required) return -1;
        if (out) memcpy(out, args, required);
        *size = required; return 0;
    }
    return sysctlbyname(name, out, size, in, len);
}
static int lookup(const char *name, int *mib, size_t *size) {
    if (!strcmp(name, "debug.bigsurfxe_display_flip_last")) atomic_fetch_add(&counts[1], 1);
    return sysctlnametomib(name, mib, size);
}
static int marker_stat(const char *name, struct stat *st) {
    const char *marker = getenv("NVMTL_PASSTIME_REQUEST");
    if (marker && !strcmp(name, marker)) atomic_fetch_add(&counts[0], 1);
    return stat(name, st);
}
static void *record_alloc(size_t count, size_t size) {
    if (count == 2048 && size == 776) atomic_fetch_add(&counts[2], 1);
    return calloc(count, size);
}
static void scheduled(dispatch_time_t when, dispatch_queue_t q, dispatch_block_t block) {
    if (!strcmp(dispatch_queue_get_label(q), "com.bigsurf.present-trace")) {
        atomic_fetch_add(&counts[3], 1);
        // The flush case keeps the real queue and closure and advances only its host delivery deadline.
        if (getenv("BS_TEST_SHORT_FLUSH")) when = dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC);
    }
    dispatch_after(when, q, block);
}
#define INTERPOSE(fn, orig) __attribute__((used, section("__DATA,__interpose"))) static const void *swap_##orig[] = { (void *)fn, (void *)orig }
INTERPOSE(bootargs, sysctlbyname);
INTERPOSE(lookup, sysctlnametomib);
INTERPOSE(marker_stat, stat);
INTERPOSE(record_alloc, calloc);
INTERPOSE(scheduled, dispatch_after);
