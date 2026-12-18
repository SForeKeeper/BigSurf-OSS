/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef NVMTL_BOOT_ARGS_H
#define NVMTL_BOOT_ARGS_H
// The one reader of the boot-args for every plugin option (bigsurf-metal-opt, -vtdec, -vtenc, the shader route, the
// trace switches). The plugin's options are whole tokens of kern.bootargs; Chromium's and Electron's GPU-process
// sandbox (refs/chromium sandbox/policy/mac/common.sb and gpu.sb) denies that sysctl; read as an empty boot line, the
// denial turns every option off in exactly those processes. So a denied sysctl falls back to the
// kernel driver: BSXE_DRM_IOCTL_BOOT_ARGS (kexts/BigSurfXe/glue/include/bsxe_boot_args.h) on a DRM file of the
// caller's own, opened the way ANV opens its node, which the same sandbox admits. "Unreadable" is not "absent":
//   NVMTL_BOOT_READ        the string, from the sysctl or the driver;
//   NVMTL_BOOT_UNREADABLE  the sysctl is denied and the driver answered without the string (a BigSurfXe without the
//                          query refuses its word with ENOTTY), or no libdrm is beside the plugin: final for the process;
//   NVMTL_BOOT_UNDECIDED   the sysctl is denied and no DRM file could be opened yet (driver not started, gate not
//                          open): nothing is cached, and the next call asks the driver again.
// A caller that decides an option once latches it only on READ or UNREADABLE (nvmtl_boot_once_run); on UNDECIDED it
// uses its provisional value (the option as if the boot line were empty) for that call and asks again on the next.
//
// The plugin supplies the two sources (NVMTLDevice.m nvmtl_boot_sysctl, nvmtl_boot_query); tests/BootArgsTests.c
// supplies doubles.
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include "../../../kexts/BigSurfXe/glue/include/bsxe_boot_args.h"

// The callers' buffer, kept from the sysctl reads it replaces; XNU's boot line is at most BSXE_BOOT_ARGS_MAX.
#define NVMTL_BOOT_ARGS_BYTES 4097

enum { NVMTL_BOOT_UNDECIDED = -1, NVMTL_BOOT_UNREADABLE = 0, NVMTL_BOOT_READ = 1 };

typedef struct nvmtl_boot_src {
    // kern.bootargs as sysctlbyname reads it: 0, or -1 when refused (the sandbox's EPERM).
    int (*sysctl)(char *buf, size_t *len);
    // BSXE_DRM_IOCTL_BOOT_ARGS: 0 with *arg filled; a positive errno when the driver (or the missing libdrm) answers
    // that there is no string, which is final; -1 when no DRM file could be opened or the call did not reach the
    // query, which is retried. Runs under the cache lock, so it is never called twice at once.
    int (*query)(struct bsxe_boot_args *arg);
} nvmtl_boot_src;

// One per process. state moves from UNDECIDED to READ or UNREADABLE once and never back; args is the string when
// READ. sysctl_refused keeps a denied sysctl from being asked again (each denied call is a sandbox violation report,
// and a process's sandbox does not loosen). queries counts calls of src->query. All fields under lock.
typedef struct nvmtl_boot_cache {
    pthread_mutex_t lock;
    int state;
    int sysctl_refused;
    unsigned queries;
    char args[NVMTL_BOOT_ARGS_BYTES];
} nvmtl_boot_cache;
#define NVMTL_BOOT_CACHE_INIT { PTHREAD_MUTEX_INITIALIZER, NVMTL_BOOT_UNDECIDED, 0, 0, { 0 } }

// Any thread; blocks on the cache lock while another caller's driver query (an open, one ioctl, a close) runs.
// Returns the state; out (size bytes, size > 0) holds the string when READ and "" otherwise.
static inline int nvmtl_boot_args_get(nvmtl_boot_cache *c, const nvmtl_boot_src *src, char *out, size_t size)
{
    pthread_mutex_lock(&c->lock);
    if (c->state == NVMTL_BOOT_UNDECIDED && !c->sysctl_refused) {
        size_t n = sizeof c->args - 1;
        memset(c->args, 0, sizeof c->args);
        if (src->sysctl(c->args, &n) == 0) c->state = NVMTL_BOOT_READ;
        else c->sysctl_refused = 1;
    }
    if (c->state == NVMTL_BOOT_UNDECIDED) {
        struct bsxe_boot_args q;
        memset(&q, 0, sizeof q);
        q.size = BSXE_BOOT_ARGS_MAX;
        c->queries++;
        const int r = src->query(&q);
        if (r == 0 && q.length < BSXE_BOOT_ARGS_MAX) {
            memcpy(c->args, q.args, q.length);
            c->args[q.length] = '\0';
            c->state = NVMTL_BOOT_READ;
        } else if (r >= 0) {
            c->state = NVMTL_BOOT_UNREADABLE;   // r == 0 with a length the struct cannot hold counts as no answer
        }
    }
    const int state = c->state;
    if (state == NVMTL_BOOT_READ) {
        const size_t n = strnlen(c->args, sizeof c->args - 1);
        const size_t k = n < size - 1 ? n : size - 1;
        memcpy(out, c->args, k);
        out[k] = '\0';
    } else {
        out[0] = '\0';
    }
    pthread_mutex_unlock(&c->lock);
    return state;
}

// An option decided once per process from the boot-args. decide(args) runs exactly once, at the first call whose
// read is READ (args is the string) or UNREADABLE (args is NULL, as the decide functions take an unreadable line);
// it runs under the latch's lock, so it must not reach the same latch again. Returns 1 once decide has run, 0 while
// the read is UNDECIDED (decide not run; the caller answers with its provisional value).
typedef struct nvmtl_boot_once_s {
    _Atomic int done;
    pthread_mutex_t lock;
} nvmtl_boot_once_t;
#define NVMTL_BOOT_ONCE_INIT { 0, PTHREAD_MUTEX_INITIALIZER }

static inline int nvmtl_boot_once_run(nvmtl_boot_once_t *o, nvmtl_boot_cache *c, const nvmtl_boot_src *src,
                                      void (^decide)(const char *args))
{
    if (atomic_load_explicit(&o->done, memory_order_acquire)) return 1;
    pthread_mutex_lock(&o->lock);
    if (!atomic_load_explicit(&o->done, memory_order_relaxed)) {
        char args[NVMTL_BOOT_ARGS_BYTES];
        const int r = nvmtl_boot_args_get(c, src, args, sizeof args);
        if (r != NVMTL_BOOT_UNDECIDED) {
            decide(r == NVMTL_BOOT_READ ? args : NULL);
            atomic_store_explicit(&o->done, 1, memory_order_release);
        }
    }
    const int done = atomic_load_explicit(&o->done, memory_order_relaxed);
    pthread_mutex_unlock(&o->lock);
    return done;
}
#endif
