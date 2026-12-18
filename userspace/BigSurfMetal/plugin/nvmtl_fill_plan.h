/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// What one bigsurf-shaderfill run replays and deletes. Plain C.
// The stamp only starts a refill and selects what to delete; cache names are content-addressed, so a stale stamp
// cannot make a wrong hit.
#pragma once
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char plugin_uuid[33];        // LC_UUID of BigSurfMTLDriver
    char translator_tag[96];     // the plugin's SPIR-V cache tag (SHA-256 of the translator, -u2)
    char anv_uuid[33];           // VkPhysicalDeviceProperties.pipelineCacheUUID (= ANV shader_binary_uuid)
    char os_build[32];           // kern.osversion
    uint32_t recipe_version;
} nvmtl_fill_stamp;

typedef struct { char id[65]; int64_t seq; } nvmtl_fill_entry;   // seq: arrival (mtime in recipes/)

typedef struct {
    size_t *replay, n_replay;    // indices into the recipe array, in replay order
    int reset_done;              // the stored done set was made under another stamp
    int clear_air;               // OS build changed: the store's AIR text was printed by the previous LLVM
    int sweep_tags;              // once complete: delete store SPIR-V of other translator tags
} nvmtl_fill_plan;

static inline int nvmtl_fill_entry_order(const void *a, const void *b) {
    const nvmtl_fill_entry *x = a, *y = b;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return strcmp(x->id, y->id);
}
static inline int nvmtl_fill_id_order(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

// Sorts `recipes` into replay order (oldest arrival first, then id) and plans the run.
// `last` is the stamp in state.json (NULL without one); `swept_tag` the tag the last sweep kept ("" if none).
// Function recipes depend on the plugin, the translator, the OS's LLVM and the recipe format, not on ANV:
// an ANV change alone replays nothing (pipeline recipes, stage 3, would).
static inline int nvmtl_fill_plan_make(const nvmtl_fill_stamp *now, const nvmtl_fill_stamp *last, const char *swept_tag,
                                       nvmtl_fill_entry *recipes, size_t n, char (*done)[65], size_t n_done,
                                       nvmtl_fill_plan *plan) {
    memset(plan, 0, sizeof *plan);
    plan->replay = malloc((n ? n : 1) * sizeof *plan->replay);
    if (!plan->replay) return -1;
    plan->reset_done = !last || strcmp(now->plugin_uuid, last->plugin_uuid) || strcmp(now->translator_tag, last->translator_tag)
                       || strcmp(now->os_build, last->os_build) || now->recipe_version != last->recipe_version;
    plan->clear_air = last && strcmp(now->os_build, last->os_build) != 0;
    plan->sweep_tags = !swept_tag || strcmp(swept_tag, now->translator_tag) != 0;
    qsort(recipes, n, sizeof *recipes, nvmtl_fill_entry_order);
    if (!plan->reset_done) qsort(done, n_done, sizeof *done, nvmtl_fill_id_order);
    for (size_t i = 0; i < n; ++i)
        if (plan->reset_done || !bsearch(recipes[i].id, done, n_done, sizeof *done, nvmtl_fill_id_order))
            plan->replay[plan->n_replay++] = i;
    return 0;
}
static inline void nvmtl_fill_plan_free(nvmtl_fill_plan *plan) { free(plan->replay); plan->replay = NULL; plan->n_replay = 0; }

// Replays one recipe: 1 done, 0 failed for good (stale library, translator error: it counts as done),
// -1 stop now without it (power source, device lost).
typedef int (*nvmtl_fill_replay_fn)(void *ctx, size_t recipe);
typedef uint64_t (*nvmtl_fill_clock_fn)(void *ctx);
typedef struct { size_t replayed, failed; uint64_t ns; int complete, stopped; } nvmtl_fill_result;

// Runs the plan until it ends or the wall-clock budget is spent. A recipe once started runs to its end; the budget
// is checked before each one. done[i] is set for every recipe index finished in this run.
static inline void nvmtl_fill_run(const nvmtl_fill_plan *plan, uint64_t budget_ns, nvmtl_fill_clock_fn clock,
                                  nvmtl_fill_replay_fn replay, void *ctx, unsigned char *done, nvmtl_fill_result *out) {
    memset(out, 0, sizeof *out);
    const uint64_t t0 = clock(ctx);
    size_t k = 0;
    for (; k < plan->n_replay; ++k) {
        if (clock(ctx) - t0 >= budget_ns) break;
        const int r = replay(ctx, plan->replay[k]);
        if (r < 0) { out->stopped = 1; break; }
        done[plan->replay[k]] = 1;
        if (r) out->replayed++; else out->failed++;
    }
    out->ns = clock(ctx) - t0;
    out->complete = k == plan->n_replay;
}

// Lists recipes/<64 hex>.json with their mtime as arrival order. Returns the count or -1; *out is malloc'd.
static inline long nvmtl_fill_scan(const char *dir, nvmtl_fill_entry **out) {
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d) return -1;
    size_t n = 0, cap = 0; nvmtl_fill_entry *v = NULL;
    for (struct dirent *e; (e = readdir(d)); ) {
        if (strlen(e->d_name) != 69 || strcmp(e->d_name + 64, ".json") || strspn(e->d_name, "0123456789abcdef") != 64) continue;
        struct stat st;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
        if (n == cap) { nvmtl_fill_entry *g = realloc(v, (cap = cap ? 2 * cap : 64) * sizeof *v); if (!g) { free(v); closedir(d); return -1; } v = g; }
        memcpy(v[n].id, e->d_name, 64); v[n].id[64] = 0;
        v[n].seq = (int64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec;
        n++;
    }
    closedir(d);
    *out = v;
    return (long)n;
}
