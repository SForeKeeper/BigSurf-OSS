#ifndef NVMTL_CACHE_IO_H
#define NVMTL_CACHE_IO_H
// Cache file reads and writes off the calling thread (PLAN-rest R1). WindowServer compiles on a utility- or
// background-QoS thread, and XNU throttles that thread's disk I/O one period per I/O while other I/O is in flight;
// the lookups and stores here run on a user-initiated queue instead. Results are the same as the direct calls.
#include <Block.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvmtl_shader_store.h"

// Called on the queue when a store fails (path, errno). The plugin logs it.
#ifndef NVMTL_CACHE_IO_FAILED
#define NVMTL_CACHE_IO_FAILED(path, err) ((void)(path), (void)(err))
#endif

static inline dispatch_queue_t nvmtl_cache_io_queue(void) {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("org.bigsurf.nvmtl.cache-io",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0));
    });
    return q;
}

// nvmtl_store_lookup, on the queue when the calling thread runs below user-initiated (it waits for the result).
static inline int nvmtl_cache_io_lookup(const char *user_path, const char *store_dir, nvmtl_store_accept_fn accept,
                                        void **out, size_t *len) {
    if (qos_class_self() >= QOS_CLASS_USER_INITIATED) return nvmtl_store_lookup(user_path, store_dir, accept, out, len);
    __block int r = 0;
    dispatch_block_t b = dispatch_block_create_with_qos_class(DISPATCH_BLOCK_ENFORCE_QOS_CLASS, QOS_CLASS_USER_INITIATED, 0,
        ^{ r = nvmtl_store_lookup(user_path, store_dir, accept, out, len); });
    dispatch_async(nvmtl_cache_io_queue(), b);
    dispatch_block_wait(b, DISPATCH_TIME_FOREVER);
#if !__has_feature(objc_arc)
    Block_release(b);
#endif
    return r;
}

// Temp file beside the target (unique per write), write, fsync, rename. 0, or -1 with errno; no temp file is left.
static inline int nvmtl_cache_io_write_now(const char *path, const void *bytes, size_t len) {
    static _Atomic unsigned long seq;
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.%d.%lu.tmp", path, getpid(), atomic_fetch_add(&seq, 1)) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG; return -1;
    }
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < len) {
        const ssize_t k = write(fd, (const char *)bytes + done, len - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        done += (size_t)k;
    }
    int ok = done == len && !fsync(fd);
    int err = ok ? 0 : (errno ? errno : EIO);
    if (close(fd) && ok) { ok = 0; err = errno; }
    if (ok && rename(tmp, path)) { ok = 0; err = errno; }
    if (!ok) { unlink(tmp); errno = err; return -1; }
    return 0;
}

// Copies the bytes and stores them on the queue; returns at once.
static inline void nvmtl_cache_io_write(const char *path, const void *bytes, size_t len) {
    char *p = strdup(path); void *b = malloc(len ? len : 1);
    if (!p || !b) { free(p); free(b); NVMTL_CACHE_IO_FAILED(path, ENOMEM); return; }
    memcpy(b, bytes, len);
    dispatch_async(nvmtl_cache_io_queue(), ^{
        if (nvmtl_cache_io_write_now(p, b, len)) NVMTL_CACHE_IO_FAILED(p, errno);
        free(p); free(b);
    });
}

// Returns when every store queued before it is on disk (or has failed).
static inline void nvmtl_cache_io_drain(void) {
    dispatch_barrier_sync(nvmtl_cache_io_queue(), ^{});
}
#endif
