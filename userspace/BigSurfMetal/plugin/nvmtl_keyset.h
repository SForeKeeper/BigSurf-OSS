#ifndef NVMTL_KEYSET_H
#define NVMTL_KEYSET_H
#include <stdint.h>

// A fixed set of 64-bit keys (PLAN-icons IC-1): open addressing, linear probing, no removal. The caller holds the
// lock. Key 0 marks an empty slot and is stored as 1; a false member costs only a shortcut taken wrongly, which the
// users of this set tolerate. A full table refuses new keys and keeps the ones it has.
#define NVMTL_KEYSET_N 4096u

typedef struct { uint64_t slot[NVMTL_KEYSET_N]; unsigned count; } nvmtl_keyset;

static inline unsigned nvmtl_keyset_home(uint64_t key) {
    return (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 52) & (NVMTL_KEYSET_N - 1);
}
static inline int nvmtl_keyset_has(const nvmtl_keyset *s, uint64_t key) {
    if (!key) key = 1;
    for (unsigned i = 0, at = nvmtl_keyset_home(key); i < NVMTL_KEYSET_N; ++i, at = (at + 1) & (NVMTL_KEYSET_N - 1)) {
        if (s->slot[at] == key) return 1;
        if (!s->slot[at]) return 0;
    }
    return 0;
}
// 1 when the key is in the set afterwards (added now or before), 0 when the table is full.
static inline int nvmtl_keyset_add(nvmtl_keyset *s, uint64_t key) {
    if (!key) key = 1;
    for (unsigned i = 0, at = nvmtl_keyset_home(key); i < NVMTL_KEYSET_N; ++i, at = (at + 1) & (NVMTL_KEYSET_N - 1)) {
        if (s->slot[at] == key) return 1;
        if (!s->slot[at]) { s->slot[at] = key; s->count++; return 1; }
    }
    return 0;
}
#endif
