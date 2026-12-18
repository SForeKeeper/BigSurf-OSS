/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// WindowServer's cache warm (PLAN-rest R2-W): at start it reads its recently used cache files once, so the page cache
// holds them before CoreAnimation asks (a cold 700 KB read cost 16-19 ms). This header lists the candidates and picks
// what to read: regular files used in the last max_age seconds, newest first, while the total stays within the byte
// cap. Directories (followed when recursive) and links are not read. Plain C.
#pragma once
#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct { char path[PATH_MAX]; uint64_t size; time_t mtime; } nvmtl_warm_entry;
typedef struct { nvmtl_warm_entry *e; size_t n, cap; } nvmtl_warm_list;

// Adds the regular files of dir (and of its subdirectories when recursive) to l. lstat: a link is skipped.
static inline void nvmtl_warm_list_dir(nvmtl_warm_list *l, const char *dir, int recursive)
{
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *de; (de = readdir(d)); ) {
        if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2]))) continue;
        char p[PATH_MAX];
        if (snprintf(p, sizeof p, "%s/%s", dir, de->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (lstat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (recursive) nvmtl_warm_list_dir(l, p, 1); continue; }
        if (!S_ISREG(st.st_mode)) continue;
        if (l->n == l->cap) {
            const size_t cap = l->cap ? l->cap * 2 : 256;
            nvmtl_warm_entry *g = (nvmtl_warm_entry *)realloc(l->e, cap * sizeof *g);
            if (!g) break;
            l->e = g; l->cap = cap;
        }
        nvmtl_warm_entry *e = &l->e[l->n++];
        memcpy(e->path, p, sizeof p); e->size = (uint64_t)st.st_size; e->mtime = st.st_mtime;
    }
    closedir(d);
}

static inline int nvmtl_warm_newer(const void *a, const void *b)
{
    const time_t x = ((const nvmtl_warm_entry *)a)->mtime, y = ((const nvmtl_warm_entry *)b)->mtime;
    return x < y ? 1 : x > y ? -1 : 0;
}

// Orders l newest first and returns how many of its first entries to read: those used since now - max_age, until
// the next one would take the total above cap. *bytes: their total.
static inline size_t nvmtl_warm_select(nvmtl_warm_list *l, time_t now, time_t max_age, uint64_t cap, uint64_t *bytes)
{
    if (l->n) qsort(l->e, l->n, sizeof *l->e, nvmtl_warm_newer);
    uint64_t total = 0; size_t k = 0;
    for (; k < l->n; k++) {
        if (l->e[k].mtime < now - max_age || total + l->e[k].size > cap) break;
        total += l->e[k].size;
    }
    if (bytes) *bytes = total;
    return k;
}

static inline void nvmtl_warm_list_free(nvmtl_warm_list *l) { free(l->e); l->e = NULL; l->n = l->cap = 0; }
