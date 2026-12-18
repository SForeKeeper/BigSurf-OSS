/* Transport over the BigSurfXe DRM node (/dev/dri/renderD128 by default), and the shared counter reader. */
#include "bsxe_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

struct io_fd {
    struct bsxe_io base;
    int fd;
};

static int fd_ioctl(struct bsxe_io *io, unsigned long cmd, void *arg)
{
    struct io_fd *self = (struct io_fd *)io;
    /* EINTR is not retried here: only the caller knows whether the call is a wait with an absolute deadline */
    return ioctl(self->fd, cmd, arg) == 0 ? 0 : errno;
}

static uint64_t fd_now_ns(struct bsxe_io *io)
{
    (void)io;
    /* NullMoth's ktime_get()/nanouptime() is mach_absolute_time() in ns (bsdcompat/src/nmx_time.c) */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int fd_stats(struct bsxe_io *io, struct bsxe_stats *out)
{
    (void)io;
    return bsxe_kernel_stats(out);
}

static void fd_sleep_ms(struct bsxe_io *io, unsigned ms)
{
    (void)io;
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void fd_close(struct bsxe_io *io)
{
    struct io_fd *self = (struct io_fd *)io;
    close(self->fd);
    free(self);
}

static const struct bsxe_io_ops fd_ops = {
    .name = "fd", .ioctl = fd_ioctl, .now_ns = fd_now_ns, .stats = fd_stats, .sleep_ms = fd_sleep_ms,
    .close = fd_close,
};

int bsxe_io_open_fd(const char *path, struct bsxe_io **out)
{
    struct io_fd *self = calloc(1, sizeof(*self));
    if (!self)
        return ENOMEM;
    self->fd = open(path, O_RDWR | O_CLOEXEC);
    if (self->fd < 0) {
        int err = errno;
        free(self);
        return err;
    }
    self->base.ops = &fd_ops;
    *out = &self->base;
    return 0;
}

struct stats_ctx {
    struct bsxe_stats *out;
};

static void stats_apply(const void *key, const void *value, void *context)
{
    struct stats_ctx *ctx = context;
    if (ctx->out->count >= BSXE_STATS_MAX || CFGetTypeID(key) != CFStringGetTypeID() ||
        CFGetTypeID(value) != CFNumberGetTypeID())
        return;
    struct bsxe_stat *stat = &ctx->out->items[ctx->out->count];
    if (!CFStringGetCString((CFStringRef)key, stat->name, sizeof(stat->name), kCFStringEncodingUTF8))
        return;
    long long v = 0;
    if (!CFNumberGetValue((CFNumberRef)value, kCFNumberLongLongType, &v))
        return;
    stat->value = (int64_t)v;
    ctx->out->count++;
}

static int stat_cmp(const void *a, const void *b)
{
    return strcmp(((const struct bsxe_stat *)a)->name, ((const struct bsxe_stat *)b)->name);
}

/* Counter order of struct bsxe_uapi_stats (K1: kexts/BigSurfXe/glue/core/UapiStats.hpp kUapiCounterNames):
 * {u32 version, u32 size, u64 values[n], u32 malloc_types, u32 reserved, malloc table}. Each version only appends:
 * v1 has 31 counters, v2 adds the two suballocator counters, and v3 adds the three reset-outcome counters. */
static const char *const uapi_names[] = {
    "opens-live",     "opens-total",      "opens-refused",       "inflight",           "ioctls",
    "ioctl-refused",  "ioctl-etime",      "ioctl-restart",       "umaps-live",         "umap-bytes-live",
    "umaps-total",    "umap-refused-bar2", "umap-refused-foreign", "xe-files-live",    "bo-live",
    "bo-bytes-live",  "vm-live",          "execq-live",          "syncobj-live",       "jobs-submitted",
    "jobs-done",      "job-timeouts",     "wedged",              "gt-resets",          "ttm-pages-live",
    "page-pool-live", "lkpi-thread-records", "lkpi-proc-records", "crit-max-us",       "crit-over-1ms",
    "irq-leaks",      "suballocs",        "suballoc-fences",     "engine-resets",     "engine-reset-failures",
    "gt-reset-failures",
};
#define UAPI_V3_COUNT (sizeof(uapi_names) / sizeof(uapi_names[0]))
#define UAPI_V2_COUNT (UAPI_V3_COUNT - 3)
#define UAPI_V1_COUNT (UAPI_V2_COUNT - 2)

static int sysctl_stats(struct bsxe_stats *out)
{
    static uint8_t buf[4096];
    size_t len = sizeof(buf);
    if (sysctlbyname("debug.bigsurfxe_uapi_stats", buf, &len, NULL, 0) != 0)
        return ENOENT;
    uint32_t version, size;
    if (len < 8)
        return ENOENT;
    memcpy(&version, buf, 4);
    memcpy(&size, buf + 4, 4);
    const unsigned n = version == 1 ? UAPI_V1_COUNT : version == 2 ? UAPI_V2_COUNT :
                       version == 3 ? UAPI_V3_COUNT : 0;
    if (!n || size != len || len < 8 + 8 * n)
        return ENOENT;              /* another layout: use the registry dictionary rather than misread it */
    out->count = 0;
    out->lag_ms = 0;
    for (unsigned i = 0; i < n && i < BSXE_STATS_MAX; i++) {
        uint64_t v;
        memcpy(&v, buf + 8 + 8 * i, 8);
        strncpy(out->items[i].name, uapi_names[i], sizeof(out->items[i].name) - 1);
        out->items[i].name[sizeof(out->items[i].name) - 1] = '\0';
        out->items[i].value = (int64_t)v;
        out->count++;
    }
    return 0;
}

static int registry_stats(struct bsxe_stats *out)
{
    out->count = 0;
    out->lag_ms = 1500;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfXe"));
    if (service == IO_OBJECT_NULL)
        return ENOENT;
    CFTypeRef dict = IORegistryEntryCreateCFProperty(service, CFSTR("BigSurfXeUapi"), kCFAllocatorDefault, 0);
    IOObjectRelease(service);
    if (!dict)
        return ENOENT;
    int rc = ENOENT;
    if (CFGetTypeID(dict) == CFDictionaryGetTypeID()) {
        struct stats_ctx ctx = {out};
        CFDictionaryApplyFunction((CFDictionaryRef)dict, stats_apply, &ctx);
        /* a dictionary has no order; sort by name so the output is stable */
        qsort(out->items, out->count, sizeof(out->items[0]), stat_cmp);
        rc = 0;
    }
    CFRelease(dict);
    return rc;
}

int bsxe_kernel_stats(struct bsxe_stats *out)
{
    return sysctl_stats(out) == 0 ? 0 : registry_stats(out);
}

int64_t bsxe_stats_get(const struct bsxe_stats *stats, const char *name, int64_t def)
{
    for (unsigned i = 0; i < stats->count; i++)
        if (!strcmp(stats->items[i].name, name))
            return stats->items[i].value;
    return def;
}
