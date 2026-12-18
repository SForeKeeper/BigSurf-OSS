// #704: debug.bigsurfxe_display_flip_last on the host. The production handler (bsxe_display_xnu.cpp FlipLast) and
// bsxe_kms_flip_samples (bsxe_kms_bridge.c) are cut in by tools/tests/test_xe_kms.py; the bridge state, its mutexes,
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

// bsxe_kms_bridge.c's state as bsxe_kms_flip_samples reads it.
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
};
static struct {
    bool started;
    struct bsxe_kms_head heads[1];
    struct bsxe_kms_flip_sample samples[BSXE_KMS_FLIP_SAMPLES];
    uint64_t sampled;
} bsxe_kms;
static struct mutex bsxe_kms_lock;

static int gEntry;
static int bridgeEntry() { return gEntry; }

// ACTUAL_FLIP_SAMPLES

// ACTUAL_FLIP_LAST

static void record(uint32_t seq) {
    struct bsxe_kms_flip_sample *s = &bsxe_kms.samples[bsxe_kms.sampled++ % BSXE_KMS_FLIP_SAMPLES];
    memset(s, 0, sizeof *s);
    s->tick = 1000ull * seq;
    s->seq = seq;
    s->total_us = 100 + seq;
    for (int i = 0; i < BSXE_KMS_SAMPLE_PARTS; i++) s->part_us[i] = static_cast<uint16_t>(seq * 8 + i);
}

static int readLast(unsigned char *buf, size_t cap, size_t *len) {
    struct sysctl_req r{};
    r.oldptr = buf;
    r.oldlen = cap;
    const int e = flipLastHandler(nullptr, nullptr, 0, &r);
    *len = r.oldidx;
    return e;
}

static uint64_t u64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t u32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16(const unsigned char *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// The layout the stall recorder and frame-budget.py read: u64 recorded, u64 tick, u32 seq, u32 total_us, u16 parts[8].
static void checkSample(const unsigned char *b, uint64_t recorded, uint32_t seq) {
    CHECK(u64(b) == recorded);
    CHECK(u64(b + 8) == 1000ull * seq);
    CHECK(u32(b + 16) == seq);
    CHECK(u32(b + 20) == 100 + seq);
    for (int i = 0; i < 8; i++) CHECK(u16(b + 24 + 2 * i) == static_cast<uint16_t>(seq * 8 + i));
}

int main() {
    unsigned char buf[64];
    size_t len = 0;

    // layout: 40 bytes, sample at 8, parts at 24
    CHECK(sizeof(FlipLast) == 40);
    CHECK(offsetof(FlipLast, last) == 8 && offsetof(bsxe_kms_flip_sample, seq) == 8 &&
          offsetof(bsxe_kms_flip_sample, total_us) == 12 && offsetof(bsxe_kms_flip_sample, part_us) == 16);

    // size probe, writes refused, short buffer
    {
        struct sysctl_req r{};
        CHECK(flipLastHandler(nullptr, nullptr, 0, &r) == 0 && r.oldidx == 40);
        int v = 1;
        struct sysctl_req w{};
        w.oldptr = buf;
        w.oldlen = sizeof buf;
        w.newptr = &v;
        CHECK(flipLastHandler(nullptr, nullptr, 0, &w) == EPERM && w.oldidx == 0);
    }
    gEntry = ENXIO;
    CHECK(readLast(buf, sizeof buf, &len) == ENXIO && len == 0);
    gEntry = 0;

    // bridge not started: zeros
    memset(buf, 0xa5, sizeof buf);
    CHECK(readLast(buf, sizeof buf, &len) == 0 && len == 40);
    for (int i = 0; i < 40; i++) CHECK(buf[i] == 0);

    // started, empty ring: zeros
    bsxe_kms.started = true;
    memset(buf, 0xa5, sizeof buf);
    CHECK(readLast(buf, sizeof buf, &len) == 0 && len == 40);
    for (int i = 0; i < 40; i++) CHECK(buf[i] == 0);

    // one sample
    record(1);
    CHECK(readLast(buf, sizeof buf, &len) == 0 && len == 40);
    checkSample(buf, 1, 1);

    // wrapped ring: the newest, recorded counts every sample
    for (uint32_t s = 2; s <= BSXE_KMS_FLIP_SAMPLES + 5; s++) record(s);
    CHECK(readLast(buf, sizeof buf, &len) == 0 && len == 40);
    checkSample(buf, BSXE_KMS_FLIP_SAMPLES + 5, BSXE_KMS_FLIP_SAMPLES + 5);

    // a buffer short of 40 bytes gets ENOMEM
    CHECK(readLast(buf, 39, &len) == ENOMEM);

    // both locks taken and released on each read
    CHECK(!bsxe_kms_lock.held && !bsxe_kms.heads[0].lock.held && lockOps > 0);

    if (failures) return 1;
    printf("flip last PASS\n");
    return 0;
}
