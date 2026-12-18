// SPDX-License-Identifier: MIT
// Kernel log ring behind debug.bigsurfxe_log and the console output of `BigSurfXe: v1` lines
// (glue-plan.md §2.2, §2.7; WTL xg_kext.cpp:902-916 pattern: last 256 KiB, oldest bytes overwritten).
#include <kern/clock.h>

extern "C" boolean_t preemption_enabled(void);  // com.apple.kpi.mach (osfmk/kern/sched_prim.c)

#include "ServiceInternal.hpp"

namespace bsxe {
namespace {

IOLock *gLogLock;
char *gRing;            // kLogRingBytes
size_t gHead;           // next write offset
size_t gUsed;           // bytes held (<= kLogRingBytes)
uint64_t gStartAbs;
char gLine[kLogLineMax + 1];  // logV1's line, under gLogLock
KmsgBudget gKmsgBudget;        // under gLogLock
uint64_t gKmsgNotPreemptible;  // atomic: kmsg lines printed where the ring lock may not be taken

void ringPut(const char *s, size_t n) {
    if (n >= kLogRingBytes) {
        s += n - (kLogRingBytes - 1);
        n = kLogRingBytes - 1;
    }
    for (size_t i = 0; i < n; ++i) {
        gRing[gHead] = s[i];
        gHead = (gHead + 1) % kLogRingBytes;
    }
    gUsed = gUsed + n > kLogRingBytes ? kLogRingBytes : gUsed + n;
}

void appendLocked(const char *line) {
    if (!gRing) return;
    ringPut(line, strLen(line, kLogLineMax + 1));
    ringPut("\n", 1);
}

}  // namespace

bool logInit() {
    if (!gLogLock) gLogLock = IOLockAlloc();
    if (!gRing) gRing = static_cast<char *>(IOMallocZero(kLogRingBytes));
    gHead = 0;
    gUsed = 0;
    gStartAbs = mach_absolute_time();
    return gLogLock && gRing;
}

void logFini() {
    if (gLogLock) IOLockLock(gLogLock);
    char *ring = gRing;
    gRing = nullptr;
    gHead = gUsed = 0;
    if (gLogLock) IOLockUnlock(gLogLock);
    if (ring) IOFree(ring, kLogRingBytes);
    if (gLogLock) {
        IOLockFree(gLogLock);
        gLogLock = nullptr;
    }
}

uint64_t logNowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - gStartAbs, &ns);
    return ns / 1000000;
}

void logEmit(const char *line, bool mayBlock) {
    if (!line) return;
    IOLog("%s\n", line);
    if (!gLogLock) return;
    if (mayBlock) IOLockLock(gLogLock);
    else if (!IOLockTryLock(gLogLock)) return;
    appendLocked(line);
    IOLockUnlock(gLogLock);
}

void logV1(LogSequencer *seq, int stage, Event ev, int64_t rc, const char *pairs, const char *badEvent) {
    if (!gLogLock) {
        IOLog("BigSurfXe: v1 seq=0 t_ms=0 stage=%d ev=%s rc=%lld %s\n", stage, eventName(ev),
              static_cast<long long>(rc), pairs ? pairs : "");
        return;
    }
    IOLockLock(gLogLock);
    LogLine line(gLine, sizeof gLine);
    if (stage < 0 || stage >= kStageCount) stage = 0;
    if (line.begin(seq ? seq->next() : 0, logNowMs(), stage, ev, rc)) {
        if (badEvent) line.addStr("bad-ev", badEvent);  // dropped (counted) when not a legal value
        line.addPairs(pairs);
        const char *s = line.finish();
        IOLog("%s\n", s);
        appendLocked(s);
    }
    IOLockUnlock(gLogLock);
}

void logKmsg(int level, const char *who, const char *text) {
    if (!text || level < 0 || level > kKmsgMaxLevel) return;
    // LinuxKPI prints from spin locks and critical sections (interrupts off) as well: never block there
    if (!preemption_enabled()) {
        __atomic_add_fetch(&gKmsgNotPreemptible, 1, __ATOMIC_RELAXED);
        return;
    }
    if (!gLogLock) return;
    IOLockLock(gLogLock);
    if (gRing) {
        uint64_t now = logNowMs(), over = 0;
        bool admitted = gKmsgBudget.admit(now, over);
        uint64_t skipped = __atomic_exchange_n(&gKmsgNotPreemptible, 0, __ATOMIC_RELAXED);
        if (over || skipped) {
            size_t n = kmsgDroppedLine(gLine, sizeof gLine, now, over, skipped);
            ringPut(gLine, n);
            ringPut("\n", 1);
        }
        size_t pos = 0;
        while (admitted) {
            size_t n = kmsgLine(gLine, sizeof gLine, now, level, who, text, pos);
            if (!n) break;
            ringPut(gLine, n);
            ringPut("\n", 1);
        }
    }
    IOLockUnlock(gLogLock);
}

size_t logLength() {
    if (!gLogLock) return 0;
    IOLockLock(gLogLock);
    size_t n = gUsed;
    IOLockUnlock(gLogLock);
    return n;
}

size_t logCopy(char *dst, size_t cap) {
    if (!dst || cap == 0) return 0;
    dst[0] = 0;
    if (!gLogLock) return 0;
    IOLockLock(gLogLock);
    size_t n = gUsed < cap - 1 ? gUsed : cap - 1;  // newest n bytes
    size_t start = (gHead + kLogRingBytes - n) % kLogRingBytes;
    for (size_t i = 0; i < n; ++i) dst[i] = gRing ? gRing[(start + i) % kLogRingBytes] : 0;
    dst[n] = 0;
    IOLockUnlock(gLogLock);
    return n;
}

}  // namespace bsxe
