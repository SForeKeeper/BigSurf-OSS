// #705: debug.bigsurfxe_display_flip_heads on the host. The production handler (bsxe_display_xnu.cpp FlipHeads) and
// bsxe_kms_flip_heads (bsxe_kms_bridge.c) are cut in by tools/tests/test_xe_kms.py; the bridge state, its mutexes,
// bridgeEntry and the sysctl request are doubles.
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsxe_kms_internal.h"

static int failures;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                \
            failures++;                                                       \
        }                                                                     \
    } while (0)

// XNU sysctl request double: SYSCTL_OUT with a null oldptr accumulates the size, otherwise copies or gives ENOMEM.
struct sysctl_oid {};
struct sysctl_req {
    void *oldptr;
    size_t oldlen, oldidx;
    void *newptr;
};
static int sysctlOut(struct sysctl_req *r, const void *p, size_t l) {
    if (r->oldptr) {
        if (r->oldidx + l > r->oldlen) return ENOMEM;
        memcpy(static_cast<char *>(r->oldptr) + r->oldidx, p, l);
    }
    r->oldidx += l;
    return 0;
}
#define SYSCTL_OUT(r, p, l) sysctlOut((r), (p), (l))

// bsxe_kms_bridge.c's state as bsxe_kms_flip_heads reads it.
struct mutex {
    int held;
};
static int lockOps;
static void mutex_lock(struct mutex *m) {
    CHECK(!m->held);
    m->held = 1;
    lockOps++;
}
static void mutex_unlock(struct mutex *m) {
    CHECK(m->held);
    m->held = 0;
}
struct bsxe_kms_head {
    struct mutex lock;
    struct bsxe_kms_flip_record flips;
    uint64_t last_tick;
};
static struct {
    bool started;
    struct bsxe_kms_head heads[BSXE_KMS_SLOTS];
} bsxe_kms;
static struct mutex bsxe_kms_lock;

static int gEntry;
static int bridgeEntry() { return gEntry; }

// ACTUAL_FLIP_HEADS_READER

// ACTUAL_FLIP_HEADS

// What bsxe_kms_flip_account does per committed or failed flip.
static void flip(uint32_t slot, uint64_t tick) {
    bsxe_kms.heads[slot].flips.count++;
    bsxe_kms.heads[slot].last_tick = tick;
}
static void fail(uint32_t slot) { bsxe_kms.heads[slot].flips.failed++; }

static int readHeads(unsigned char *buf, size_t cap, size_t *len) {
    struct sysctl_req r{};
    r.oldptr = buf;
    r.oldlen = cap;
    const int e = flipHeadsHandler(nullptr, nullptr, 0, &r);
    *len = r.oldidx;
    return e;
}

static uint64_t u64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t u32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// The layout the stall recorder reads: per slot at 16 * slot, u32 count, u32 failed, u64 last_tick.
static void checkSlot(const unsigned char *b, uint32_t slot, uint32_t count, uint32_t failed, uint64_t tick) {
    CHECK(u32(b + 16 * slot) == count);
    CHECK(u32(b + 16 * slot + 4) == failed);
    CHECK(u64(b + 16 * slot + 8) == tick);
}

int main() {
    unsigned char buf[80];
    size_t len = 0;

    // layout: 64 bytes, 16 per slot
    CHECK(sizeof(FlipHeads) == 64 && sizeof(bsxe_kms_flip_head) == 16);
    CHECK(offsetof(bsxe_kms_flip_head, count) == 0 && offsetof(bsxe_kms_flip_head, failed) == 4 &&
          offsetof(bsxe_kms_flip_head, last_tick) == 8);

    // size probe, writes refused, bridge not up
    {
        struct sysctl_req r{};
        CHECK(flipHeadsHandler(nullptr, nullptr, 0, &r) == 0 && r.oldidx == 64);
        int v = 1;
        struct sysctl_req w{};
        w.oldptr = buf;
        w.oldlen = sizeof buf;
        w.newptr = &v;
        CHECK(flipHeadsHandler(nullptr, nullptr, 0, &w) == EPERM && w.oldidx == 0);
    }
    gEntry = ENXIO;
    CHECK(readHeads(buf, sizeof buf, &len) == ENXIO && len == 0);
    gEntry = 0;

    // not started: zeros even with state behind it
    flip(2, 77);
    memset(buf, 0xa5, sizeof buf);
    CHECK(readHeads(buf, sizeof buf, &len) == 0 && len == 64);
    for (int i = 0; i < 64; i++) CHECK(buf[i] == 0);
    memset(&bsxe_kms.heads, 0, sizeof bsxe_kms.heads);

    // started, no flips: zeros
    bsxe_kms.started = true;
    memset(buf, 0xa5, sizeof buf);
    CHECK(readHeads(buf, sizeof buf, &len) == 0 && len == 64);
    for (int i = 0; i < 64; i++) CHECK(buf[i] == 0);

    // flips on slot 0 only
    flip(0, 1000);
    flip(0, 2000);
    CHECK(readHeads(buf, sizeof buf, &len) == 0 && len == 64);
    checkSlot(buf, 0, 2, 0, 2000);
    for (uint32_t s = 1; s < BSXE_KMS_SLOTS; s++) checkSlot(buf, s, 0, 0, 0);

    // flips on slot 1 only: slot 0 keeps its reading
    flip(1, 3000);
    flip(1, 3500);
    flip(1, 4000);
    CHECK(readHeads(buf, sizeof buf, &len) == 0 && len == 64);
    checkSlot(buf, 0, 2, 0, 2000);
    checkSlot(buf, 1, 3, 0, 4000);
    checkSlot(buf, 2, 0, 0, 0);
    checkSlot(buf, 3, 0, 0, 0);

    // both, and a failed flip that leaves count and tick
    flip(0, 5000);
    flip(1, 5100);
    fail(1);
    fail(3);
    CHECK(readHeads(buf, sizeof buf, &len) == 0 && len == 64);
    checkSlot(buf, 0, 3, 0, 5000);
    checkSlot(buf, 1, 4, 1, 5100);
    checkSlot(buf, 2, 0, 0, 0);
    checkSlot(buf, 3, 0, 1, 0);

    // a buffer short of 64 bytes gets ENOMEM
    CHECK(readHeads(buf, 63, &len) == ENOMEM);

    // every lock taken is released: the bridge lock and each head's
    CHECK(!bsxe_kms_lock.held && lockOps > 0);
    for (uint32_t s = 0; s < BSXE_KMS_SLOTS; s++) CHECK(!bsxe_kms.heads[s].lock.held);

    if (failures) return 1;
    printf("flip heads PASS\n");
    return 0;
}
