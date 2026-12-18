// nvmtl_pt_names.h: the pass timer's names for fragment functions (#920, #716).
//
// The pass timer accounts GPU time by fragment function. A function is known by the FNV-1a hash of its SPIR-V, which
// setRenderPipelineState (NVMTLObjects.m) computes once per pipeline state and registers here with the function's name;
// WindowServer's `#428 frame stats gpu functions` line (nvmtl_gpu_lines.h) and the reader of a BigSurfPass row's fs=
// field look the hash up. A hash that was never registered prints as "?".
//
// A fixed table with open addressing. An entry is written once and never replaced or removed, so a returned name
// stays valid for the life of the process. The caller serializes every call (nvmtl_vk.c: g_pt_lock).
//
// The table holds NVMTL_PT_NAMES functions. When it is full a further function is not stored and prints as "?";
// nvmtl_pt_names.dropped counts those, and nvmtl_vk_pt_name logs the first.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { NVMTL_PT_NAMES = 1024, NVMTL_PT_NAME_LEN = 64 };   // a power of two: the probe masks with it
typedef struct { struct { uint32_t fs; char name[NVMTL_PT_NAME_LEN]; } e[NVMTL_PT_NAMES]; unsigned n, dropped; } nvmtl_pt_names;

// The slot of fs, or the empty slot where it would go; -1 when the table is full and does not hold it. fs is not 0
// (0 marks an empty slot; the callers treat hash 0 as "no fragment function").
static inline int nvmtl_pt_names_slot(const nvmtl_pt_names *t, uint32_t fs)
{
    for (unsigned k = 0, i = fs & (NVMTL_PT_NAMES - 1); k < NVMTL_PT_NAMES; k++, i = (i + 1) & (NVMTL_PT_NAMES - 1))
        if (t->e[i].fs == fs || !t->e[i].fs) return (int)i;
    return -1;
}

// Registers name for fs; the first name a hash got stays. A function without a name of its own is registered as
// "unnamed (vs <vertex function>)", the name of the vertex function its pipeline pairs it with, so the reader can
// tell which draw it is and can tell it from a hash that was never registered.
static inline void nvmtl_pt_names_put(nvmtl_pt_names *t, uint32_t fs, const char *name, const char *vertex_name)
{
    if (!fs) return;
    const int i = nvmtl_pt_names_slot(t, fs);
    if (i < 0) { t->dropped++; return; }
    if (t->e[i].fs) return;
    if (name && *name) snprintf(t->e[i].name, sizeof t->e[i].name, "%s", name);
    else snprintf(t->e[i].name, sizeof t->e[i].name, "unnamed (vs %s)", vertex_name && *vertex_name ? vertex_name : "?");
    t->e[i].fs = fs; t->n++;
}

// The name registered for fs, NULL when none.
static inline const char *nvmtl_pt_names_get(const nvmtl_pt_names *t, uint32_t fs)
{
    if (!fs) return NULL;
    const int i = nvmtl_pt_names_slot(t, fs);
    return i >= 0 && t->e[i].fs ? t->e[i].name : NULL;
}
