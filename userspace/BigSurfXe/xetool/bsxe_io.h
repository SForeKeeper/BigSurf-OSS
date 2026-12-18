/*
 * bsxe-xe transport: one ioctl entry point over the BigSurfXe render node, the IOKit user client or the
 * host fake. Every implementation keeps XNU's ioctl contract: the argument block is IOCPARM_LEN(cmd) bytes, it is
 * copied out only when the call returns 0, and the return value is 0 or a positive errno (never -1).
 */
#ifndef BSXE_IO_H
#define BSXE_IO_H

#include <stddef.h>
#include <stdint.h>

#define BSXE_STATS_MAX 48u

struct bsxe_stat {
    char name[32];
    int64_t value;
};

/* A snapshot of the kernel's BigSurfXeUapi counters (or the fake's own), in the order the source lists them.
 * lag_ms: how long the source may lag a change (0 for the live sysctl record, 1500 for the registry dictionary,
 * which the service's monitor republishes at most once per second). */
struct bsxe_stats {
    unsigned count;
    unsigned lag_ms;
    struct bsxe_stat items[BSXE_STATS_MAX];
};

struct bsxe_io;

struct bsxe_io_ops {
    const char *name;
    /* One ioctl; returns 0 or a positive errno. */
    int (*ioctl)(struct bsxe_io *io, unsigned long cmd, void *arg);
    /* Nanoseconds on the clock the kernel's ktime_get() reads (NullMoth: mach_absolute_time, so CLOCK_UPTIME_RAW in
     * userspace). Absolute wait deadlines are built from it. */
    uint64_t (*now_ns)(struct bsxe_io *io);
    /* 0 and a snapshot, or ENOENT when no counters are published. */
    int (*stats)(struct bsxe_io *io, struct bsxe_stats *out);
    /* Sleeps on the transport's clock (the fake advances its virtual clock instead). */
    void (*sleep_ms)(struct bsxe_io *io, unsigned ms);
    /* Closes the node (Linux drm_file release semantics: everything still live is freed by the kernel). */
    void (*close)(struct bsxe_io *io);
};

struct bsxe_io {
    const struct bsxe_io_ops *ops;
};

/* Each returns 0 and a transport, or a positive errno from the open. */
int bsxe_io_open_fd(const char *path, struct bsxe_io **out);
int bsxe_io_open_iokit(struct bsxe_io **out);
#ifdef BSXE_WITH_FAKE
/* spec: the fake's option string (fake_xe.h). EINVAL with a message in err for a bad spec. */
int bsxe_io_open_fake(const char *spec, struct bsxe_io **out, char *err, size_t errlen);
#endif

/* The kernel's counters: debug.bigsurfxe_uapi_stats (a supported struct bsxe_uapi_stats v1-v3, live) when it is
 * present with the expected version and size, else the BigSurfXeUapi dictionary of the BigSurfXe service (integer
 * values only). 0, or ENOENT when neither exists. */
int bsxe_kernel_stats(struct bsxe_stats *out);

/* Value of the named counter, or def when absent. */
int64_t bsxe_stats_get(const struct bsxe_stats *stats, const char *name, int64_t def);

#endif
