/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// The shared read-only shader store: root:wheel, filled by bigsurf-shaderfill, read by every process after its own
// cache. Its aircache/, spvcache/ and nircache/ hold files under the same names as a per-user cache. Plain C.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NVMTL_SHADER_STORE "/Library/GPUBundles/BigSurfShaderStore"
// The second spool, for processes whose sandbox refuses the store's spool (WindowServer: "deny file-write-create
// /Library/GPUBundles/BigSurfShaderStore/spool"; its profile allows writes under /private/var/tmp). Made root:wheel 1733
// by the kit install like <store>/spool; bigsurf-shaderfill takes recipes from both, from this one only while it is a
// root-owned sticky directory.
#define NVMTL_SHADER_SPOOL_ALT "/private/var/tmp/BigSurfShaderSpool"
#define NVMTL_STORE_READ_MAX (1ull << 30)

typedef int (*nvmtl_store_accept_fn)(const void *bytes, size_t len);
static inline int nvmtl_store_accept_any(const void *bytes, size_t len) { (void)bytes; return len > 0; }
static inline int nvmtl_store_accept_spirv(const void *bytes, size_t len) {
    uint32_t magic = 0;
    if (len < 20 || len % 4) return 0;
    memcpy(&magic, bytes, 4);
    return magic == 0x07230203u;
}

// Whole regular file, or NULL. *len is its size.
static inline void *nvmtl_store_read_file(const char *path, size_t *len) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st; void *buf = NULL; size_t got = 0;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size <= NVMTL_STORE_READ_MAX && (buf = malloc(st.st_size ? (size_t)st.st_size : 1))) {
        while (got < (size_t)st.st_size) {
            ssize_t k = read(fd, (char *)buf + got, (size_t)st.st_size - got);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            got += (size_t)k;
        }
        if (got != (size_t)st.st_size) { free(buf); buf = NULL; }
    }
    close(fd);
    *len = got;
    return buf;
}
// The process's own file first, then the store file of the same name in store_dir (skipped when it is the same
// folder). Returns 1 for an own hit, 2 for a store hit, 0 for a miss; *out is malloc'd. Never writes anything.
static inline int nvmtl_store_lookup(const char *user_path, const char *store_dir, nvmtl_store_accept_fn accept,
                                     void **out, size_t *len) {
    *out = NULL; *len = 0;
    if (user_path) {
        void *b = nvmtl_store_read_file(user_path, len);
        if (b && accept(b, *len)) { *out = b; return 1; }
        free(b);
    }
    if (!user_path || !store_dir || !*store_dir) return 0;
    const char *slash = strrchr(user_path, '/');
    const char *name = slash ? slash + 1 : user_path;
    const size_t dl = slash ? (size_t)(slash - user_path) : 0, sl = strlen(store_dir);
    if (dl == sl && !memcmp(user_path, store_dir, dl)) return 0;
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", store_dir, name) >= (int)sizeof path) return 0;
    void *b = nvmtl_store_read_file(path, len);
    if (b && accept(b, *len)) { *out = b; return 2; }
    free(b); *len = 0;
    return 0;
}
// Delete only files of this layer's suffix whose compiler tag differs. A NIR fill never sweeps SPIR-V on revert.
static inline long nvmtl_store_sweep_layer(const char *dir, const char *tag, const char *suffix) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    char keep[256]; const int k = snprintf(keep, sizeof keep, ".%s%s", tag, suffix);
    if (k < 0 || (size_t)k >= sizeof keep) { closedir(d); return -1; }
    const size_t kl = (size_t)k, sl = strlen(suffix);
    long removed = 0;
    for (struct dirent *e; (e = readdir(d)); ) {
        const size_t n = strlen(e->d_name);
        if (n <= sl || strcmp(e->d_name + n - sl, suffix)) continue;
        if (n > kl && !strcmp(e->d_name + n - kl, keep)) continue;
        if (!unlinkat(dirfd(d), e->d_name, 0)) removed++;
    }
    closedir(d);
    return removed;
}
// Deletes the store's SPIR-V files (*.c3.spv) whose translator tag is not `tag`. Returns the count removed.
static inline long nvmtl_store_sweep_tags(const char *spvcache, const char *tag) {
    return nvmtl_store_sweep_layer(spvcache, tag, ".c3.spv");
}
// Deletes the store's AIR text (*.ll), which the previous OS's LLVM printed. Returns the count removed.
static inline long nvmtl_store_clear_air(const char *aircache) {
    DIR *d = opendir(aircache);
    if (!d) return -1;
    long removed = 0;
    for (struct dirent *e; (e = readdir(d)); ) {
        const size_t n = strlen(e->d_name);
        if (n > 3 && !strcmp(e->d_name + n - 3, ".ll") && !unlinkat(dirfd(d), e->d_name, 0)) removed++;
    }
    closedir(d);
    return removed;
}
