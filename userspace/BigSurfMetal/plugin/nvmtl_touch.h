#ifndef NVMTL_TOUCH_H
#define NVMTL_TOUCH_H
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

// A cache hit sets the file's times so the trimmer and the warm-up see it as recent. #110: iconservicesagent's sandbox
// denies file-write-times in its own spvcache folder (8594 denials in one boot of run-007); after the first refusal
// (EPERM or EACCES) for a folder the process stops trying there. Where the call succeeds (WindowServer's warm-up), it
// keeps being made. A file that is gone (ENOENT) refuses nothing.
#define NVMTL_TOUCH_DIRS 8
typedef struct { _Atomic(char *) dir[NVMTL_TOUCH_DIRS]; } nvmtl_touch_set;
typedef int (*nvmtl_touch_fn)(const char *, const struct timeval *);

static inline int nvmtl_touch_refused(nvmtl_touch_set *t, const char *path, size_t n) {
    for (int i = 0; i < NVMTL_TOUCH_DIRS; i++) {
        const char *d = atomic_load(&t->dir[i]);
        if (!d) return 0;
        if (strlen(d) == n && !memcmp(d, path, n)) return 1;
    }
    return 0;
}
// 0: touched; 1: not tried, its folder refused before; -1: failed (errno set). A refusal is remembered by folder (the
// path up to its last '/'); more than NVMTL_TOUCH_DIRS refusing folders are not remembered.
static inline int nvmtl_touch(nvmtl_touch_set *t, const char *path, nvmtl_touch_fn touch) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/');
    const size_t n = slash ? (size_t)(slash - path) : 0;
    if (nvmtl_touch_refused(t, path, n)) return 1;
    if (touch(path, NULL) == 0) return 0;
    const int e = errno;
    if (e == EPERM || e == EACCES) {
        char *d = strndup(path, n);
        for (int i = 0; d && i < NVMTL_TOUCH_DIRS; i++) {
            char *expect = NULL;
            if (atomic_compare_exchange_strong(&t->dir[i], &expect, d)) { d = NULL; break; }
            if (strcmp(expect, d) == 0) break;   // another thread recorded the same folder
        }
        free(d);
    }
    errno = e;
    return -1;
}
#endif
