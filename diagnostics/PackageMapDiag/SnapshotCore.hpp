// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef PMD_SNAPSHOT_CORE_HPP
#define PMD_SNAPSHOT_CORE_HPP

#include <stdint.h>
#include <stddef.h>

namespace pmd {

static const uint32_t MaxCpus = 8;
static const uint32_t HistoryCapacity = 16;
static const size_t ReportCapacity = 1024;
static const uint64_t PageSize = 4096;

enum Status : uint8_t {
    StatusOk = 0, StatusInvalidLayout, StatusNoReader, StatusBadArray,
    StatusAbsentSlot, StatusBadCpuData, StatusBadPackage, StatusBadAddress,
    StatusUnmapped, StatusReadFailed, StatusCrossPage, StatusMappingChanged
};
enum AnomalyKind : uint8_t { AnomalyNone = 0, AnomalyPointer, AnomalyMapping, AnomalyUnreadable };
enum RecordKind : uint8_t { RecordTransition = 1, RecordHeartbeat };

struct Reader {
    void *context;
    bool (*read)(void *, uint64_t address, void *out, size_t size);
    uint64_t (*physicalPage)(void *, uint64_t address);
};
struct Layout {
    uint64_t cpuDataArray;
    uint32_t registered;
    uint32_t packageOffset;
    uint32_t idleOffset;
};
struct CpuSample {
    uint64_t cpuData;
    uint64_t package;
    uint64_t basePage;
    uint64_t currentPage;
    uint32_t idle;
    uint8_t dataStatus;
    uint8_t packageStatus;
    uint8_t idleStatus;
    uint8_t activeKnown; // Always zero: the supplied layout has no active indicator.
};
struct Snapshot {
    uint64_t seq;
    uint64_t ticks;
    uint32_t registered;
    uint8_t status;
    uint8_t reserved[3];
    CpuSample cpus[MaxCpus];
};
struct Baseline {
    Snapshot snapshot;
    uint64_t seq[MaxCpus];
    uint64_t ticks[MaxCpus];
    uint32_t validMask;
};
struct Anomaly {
    uint64_t seq;
    uint64_t ticks;
    uint64_t baselinePackage;
    uint64_t currentPackage;
    uint64_t baselinePage;
    uint64_t baselineNowPage;
    uint64_t currentPage;
    uint32_t cpu;
    uint8_t kind;
    uint8_t status;
    uint8_t reserved[2];
};
struct HistoryRecord {
    uint64_t seq;
    uint64_t ticks;
    uint64_t package;
    uint64_t page;
    uint32_t cpu;
    uint32_t idle;
    uint8_t kind;
    uint8_t status;
    uint8_t reserved[2];
};
struct State {
    uint64_t sequence;
    uint32_t historyNext;
    uint32_t historyCount;
    uint32_t transitionCount;
    uint32_t heartbeatCount;
    uint8_t status;
    uint8_t anomalyValid;
    uint8_t reserved[2];
    Baseline baseline;
    Snapshot latest;
    Anomaly firstAnomaly;
    HistoryRecord history[HistoryCapacity];
};

namespace detail {
inline bool canonical(uint64_t p) { return p >= UINT64_C(0xffff800000000000); }
inline bool add(uint64_t a, uint64_t b, uint64_t &r) {
    if (a > UINT64_MAX - b) return false;
    r = a + b;
    return true;
}
inline uint8_t checkedRead(const Reader &r, uint64_t address, void *out, size_t n) {
    uint64_t last;
    if (!canonical(address) || n == 0 || !add(address, (uint64_t)n - 1, last) || !canonical(last))
        return StatusBadAddress;
    if ((address / PageSize) != (last / PageSize)) return StatusCrossPage;
    if (!r.physicalPage || r.physicalPage(r.context, address) == 0) return StatusUnmapped;
    if (!r.read || !r.read(r.context, address, out, n)) return StatusReadFailed;
    return StatusOk;
}
inline uint64_t page(const Reader &r, uint64_t p) {
    if (!canonical(p) || !r.physicalPage) return 0;
    return r.physicalPage(r.context, p);
}
inline bool complete(const CpuSample &c) {
    return c.dataStatus == StatusOk && c.packageStatus == StatusOk && c.idleStatus == StatusOk &&
           c.currentPage != 0;
}
inline void putHistory(State &s, uint64_t seq, uint64_t ticks, uint32_t cpu, uint8_t kind,
                       uint8_t status, uint64_t pkg, uint64_t pg, uint32_t idle) {
    HistoryRecord &h = s.history[s.historyNext];
    h.seq = seq; h.ticks = ticks; h.cpu = cpu; h.kind = kind; h.status = status;
    h.package = pkg; h.page = pg; h.idle = idle;
    s.historyNext = (s.historyNext + 1) % HistoryCapacity;
    if (s.historyCount < HistoryCapacity) ++s.historyCount;
    if (kind == RecordHeartbeat) ++s.heartbeatCount; else ++s.transitionCount;
}
inline void anomaly(State &s, const Snapshot &snap, uint32_t cpu, uint8_t kind,
                    uint8_t status, uint64_t oldPkg, uint64_t newPkg, uint64_t oldPage, uint64_t newPage) {
    if (s.anomalyValid) return;
    Anomaly &a = s.firstAnomaly;
    a.seq = snap.seq; a.ticks = snap.ticks; a.cpu = cpu; a.kind = kind; a.status = status;
    a.baselinePackage = oldPkg; a.currentPackage = newPkg;
    a.baselinePage = oldPage; a.currentPage = newPage;
    a.baselineNowPage = snap.cpus[cpu].basePage;
    s.anomalyValid = 1;
}
} // namespace detail

// Read one bounded snapshot. Baseline data is used only to recheck its original mapping.
inline void capture(Snapshot &out, const Reader &reader, const Layout &layout, const State &state, uint64_t now) {
    out = Snapshot{};
    out.seq = state.sequence + 1;
    out.ticks = now;
    if (layout.registered > MaxCpus || layout.registered == 0 || !detail::canonical(layout.cpuDataArray)) {
        out.status = StatusInvalidLayout; return;
    }
    if (!reader.read || !reader.physicalPage) { out.status = StatusNoReader; return; }
    out.status = StatusOk;
    out.registered = layout.registered;
    for (uint32_t i = 0; i < layout.registered; ++i) {
        CpuSample &c = out.cpus[i];
        if (state.baseline.validMask & (1u << i)) {
            const CpuSample &b = state.baseline.snapshot.cpus[i];
            uint64_t baselineField;
            if (detail::add(b.package, layout.idleOffset, baselineField) && detail::canonical(baselineField))
                c.basePage = detail::page(reader, baselineField);
        }
        uint64_t slot, data = 0;
        if ((uint64_t)i > UINT64_MAX / sizeof(uint64_t) ||
            !detail::add(layout.cpuDataArray, (uint64_t)i * sizeof(uint64_t), slot)) {
            c.dataStatus = StatusBadAddress; continue;
        }
        c.dataStatus = detail::checkedRead(reader, slot, &data, sizeof(data));
        if (c.dataStatus != StatusOk) continue;
        c.cpuData = data;
        if (data == 0) { c.dataStatus = StatusAbsentSlot; continue; }
        if (!detail::canonical(data)) { c.dataStatus = StatusBadCpuData; continue; }
        uint64_t packageAddress;
        if (!detail::add(data, layout.packageOffset, packageAddress) || !detail::canonical(packageAddress)) {
            c.packageStatus = StatusBadAddress; continue;
        }
        uint64_t package = 0;
        c.packageStatus = detail::checkedRead(reader, packageAddress, &package, sizeof(package));
        if (c.packageStatus != StatusOk) continue;
        c.package = package;
        if (package == 0 || !detail::canonical(package)) { c.packageStatus = StatusBadPackage; continue; }
        uint64_t idleAddress;
        if (!detail::add(package, layout.idleOffset, idleAddress) || !detail::canonical(idleAddress)) {
            c.idleStatus = StatusBadAddress; continue;
        }
        c.currentPage = detail::page(reader, idleAddress);
        c.idleStatus = detail::checkedRead(reader, idleAddress, &c.idle, sizeof(c.idle));
        if (c.idleStatus == StatusOk && c.currentPage == 0) c.idleStatus = StatusUnmapped;
    }
}

inline void sample(State &state, const Reader &reader, const Layout &layout, uint64_t now) {
    const Snapshot previous = state.latest;
    Snapshot snap{};
    capture(snap, reader, layout, state, now);
    state.sequence = snap.seq;
    state.status = snap.status;
    state.latest = snap;
    if (snap.status != StatusOk) return;
    bool anyChange = false;
    for (uint32_t i = 0; i < snap.registered; ++i) {
        CpuSample &c = state.latest.cpus[i];
        bool justBaselined = false;
        if (detail::complete(c) && !(state.baseline.validMask & (1u << i))) {
            justBaselined = true;
            c.basePage = c.currentPage;
            state.baseline.snapshot.cpus[i] = c;
            state.baseline.snapshot.cpus[i].basePage = c.currentPage;
            state.baseline.snapshot.seq = snap.seq;
            state.baseline.snapshot.ticks = now;
            state.baseline.seq[i] = snap.seq;
            state.baseline.ticks[i] = now;
            state.baseline.snapshot.registered = snap.registered;
            state.baseline.snapshot.status = StatusOk;
            state.baseline.validMask |= (1u << i);
        }
        if (!(state.baseline.validMask & (1u << i))) continue;
        const CpuSample &b = state.baseline.snapshot.cpus[i];
        uint8_t issue = AnomalyNone, issueStatus = StatusOk;
        if (!justBaselined && c.basePage != b.currentPage) {
            issue = AnomalyMapping;
            issueStatus = c.basePage == 0 ? StatusUnmapped : StatusMappingChanged;
        } else if (!justBaselined && c.dataStatus == StatusOk && c.packageStatus == StatusOk && c.package != b.package) {
            issue = AnomalyPointer;
        } else if (!justBaselined && c.dataStatus == StatusOk && c.packageStatus == StatusOk &&
                   c.package == b.package && c.currentPage != b.currentPage) {
            issue = AnomalyMapping;
            issueStatus = c.currentPage == 0 ? StatusUnmapped : StatusMappingChanged;
        } else if (!justBaselined &&
                   (c.packageStatus != StatusOk || c.idleStatus != StatusOk || c.dataStatus != StatusOk)) {
            issue = AnomalyUnreadable;
            issueStatus = c.dataStatus != StatusOk ? c.dataStatus :
                          (c.packageStatus != StatusOk ? c.packageStatus : c.idleStatus);
        }
        if (issue != AnomalyNone)
            detail::anomaly(state, snap, i, issue, issueStatus, b.package, c.package, b.currentPage, c.currentPage);
        bool changed = previous.status != StatusOk || i >= previous.registered;
        if (!changed) {
            const CpuSample &p = previous.cpus[i];
            changed = p.cpuData != c.cpuData || p.package != c.package ||
                      p.basePage != c.basePage || p.currentPage != c.currentPage ||
                      p.dataStatus != c.dataStatus || p.packageStatus != c.packageStatus ||
                      p.idleStatus != c.idleStatus;
        }
        if (changed) {
            detail::putHistory(state, snap.seq, now, i, RecordTransition,
                               c.idleStatus, c.package, c.currentPage, c.idle);
            anyChange = true;
        }
    }
    if (!anyChange && (snap.seq % 16u) == 0)
        detail::putHistory(state, snap.seq, now, UINT32_MAX, RecordHeartbeat, StatusOk, 0, 0, 0);
}

namespace detail {
struct Writer {
    char *out; size_t cap; size_t n; bool truncated;
    void ch(char c) { if (n + 1 < cap) out[n++] = c; else truncated = true; }
    void text(const char *s) { while (*s) ch(*s++); }
    void dec(uint64_t v) {
        char b[20]; size_t count = 0;
        do { b[count++] = (char)('0' + v % 10); v /= 10; } while (v && count < sizeof(b));
        while (count) ch(b[--count]);
    }
    void hex(uint64_t v) {
        static const char d[] = "0123456789abcdef"; char b[16]; size_t count = 0;
        do { b[count++] = d[v & 15]; v >>= 4; } while (v && count < sizeof(b));
        text("0x"); while (count) ch(b[--count]);
    }
    void status(uint8_t s) { text("s"); dec(s); }
};
inline void shortHex(Writer &w, uint64_t v) {
    static const char d[] = "0123456789abcdef"; char b[16]; size_t n = 0;
    do { b[n++] = d[v & 15]; v >>= 4; } while (v && n < sizeof(b));
    while (n) w.ch(b[--n]);
}
inline void cpuValue(Writer &w, const char *tag, const CpuSample &c) {
    w.text(tag); shortHex(w, c.package); w.ch('/'); shortHex(w, c.currentPage);
    w.ch('^'); shortHex(w, c.basePage);
    w.ch(','); w.dec(c.idle); w.ch('!'); w.dec(c.dataStatus);
    w.ch('.'); w.dec(c.packageStatus); w.ch('.'); w.dec(c.idleStatus);
}
inline void cpuComparison(Writer &w, uint32_t i, const State &s, const Snapshot *fresh) {
    w.ch('C'); w.dec(i);
    if (s.baseline.validMask & (1u << i)) {
        const CpuSample &b = s.baseline.snapshot.cpus[i];
        w.text(" B"); shortHex(w, b.package); w.ch('/'); shortHex(w, b.currentPage);
        w.ch('@'); w.dec(s.baseline.ticks[i]); w.ch('#'); w.dec(s.baseline.seq[i]);
    } else w.text(" B-");
    if (i < s.latest.registered) { w.ch(' '); cpuValue(w, "L", s.latest.cpus[i]); }
    if (fresh && i < fresh->registered) { w.ch(' '); cpuValue(w, "F", fresh->cpus[i]); }
    w.text(" ?\n");
}
} // namespace detail

inline size_t formatReport(const State &state, const Snapshot *panicSnapshot, uint64_t now,
                           char *out, size_t capacity) {
    if (!out || capacity == 0) return 0;
    if (capacity > ReportCapacity) capacity = ReportCapacity;
    detail::Writer w = { out, capacity, 0, false };
    w.text("PMD1 t="); w.dec(now); w.text(" kpm/cached age=");
    w.dec(now >= state.latest.ticks ? now - state.latest.ticks : 0);
    w.text(panicSnapshot ? " panic=fresh\n" : " panic=skipped\n");
    if (state.anomalyValid) {
        const Anomaly &a = state.firstAnomaly;
        w.ch('A'); w.dec(a.cpu); w.text(" q"); w.dec(a.seq); w.text(" k"); w.dec(a.kind); w.text(" s"); w.dec(a.status);
        w.text(" B"); detail::shortHex(w, a.baselinePackage); w.ch('/'); detail::shortHex(w, a.baselinePage);
        w.ch('^'); detail::shortHex(w, a.baselineNowPage);
        w.text(" L"); detail::shortHex(w, a.currentPackage); w.ch('/'); detail::shortHex(w, a.currentPage);
        w.text(" @"); w.dec(a.ticks); w.ch('\n');
    }
    w.text("q"); w.dec(state.latest.seq); w.text(" s"); w.dec(state.latest.status); w.text(" m");
    detail::shortHex(w, state.baseline.validMask); w.ch('\n');
    uint32_t n = state.latest.registered;
    if (n > MaxCpus) n = MaxCpus;
    uint32_t emitted = 0;
    if (state.anomalyValid && state.firstAnomaly.cpu < n) {
        uint32_t i = state.firstAnomaly.cpu;
        detail::cpuComparison(w, i, state, panicSnapshot); emitted |= (1u << i);
    }
    if (panicSnapshot) {
        uint32_t pn = panicSnapshot->registered;
        if (pn > MaxCpus) pn = MaxCpus;
        for (uint32_t i = 0; i < n && i < pn; ++i) {
            if (emitted & (1u << i)) continue;
            const CpuSample &a = state.latest.cpus[i], &b = panicSnapshot->cpus[i];
            if (a.cpuData != b.cpuData || a.package != b.package || a.currentPage != b.currentPage ||
                a.basePage != b.basePage || a.dataStatus != b.dataStatus ||
                a.packageStatus != b.packageStatus || a.idleStatus != b.idleStatus) {
                detail::cpuComparison(w, i, state, panicSnapshot); emitted |= (1u << i);
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (emitted & (1u << i)) continue;
        detail::cpuComparison(w, i, state, panicSnapshot);
    }
    if (panicSnapshot) {
        uint32_t pn = panicSnapshot->registered;
        if (pn > MaxCpus) pn = MaxCpus;
        for (uint32_t i = n; i < pn; ++i) {
            const CpuSample &c = panicSnapshot->cpus[i];
            w.ch('P'); w.dec(i); w.ch(' '); detail::cpuValue(w, "F", c); w.text(" ?\n");
        }
    }
    uint32_t count = state.historyCount;
    if (count > HistoryCapacity) count = HistoryCapacity;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t index = (state.historyNext + HistoryCapacity - 1 - i) % HistoryCapacity;
        const HistoryRecord &h = state.history[index];
        w.ch('H'); w.dec(h.seq); w.ch('@'); w.dec(h.ticks);
        if (h.kind == RecordHeartbeat) w.text(" beat\n");
        else {
            w.ch('C'); w.dec(h.cpu); w.ch(' '); detail::shortHex(w, h.package);
            w.ch('/'); detail::shortHex(w, h.page); w.ch('!'); w.dec(h.status); w.ch('\n');
        }
    }
    if (w.truncated && capacity > 1) {
        static const char marker[] = "...[truncated]";
        const size_t m = sizeof(marker) - 1;
        size_t maxChars = capacity - 1;
        size_t keep = maxChars > m ? maxChars - m : 0;
        if (maxChars >= m) {
            if (w.n > keep) w.n = keep;
            for (size_t i = 0; i < m; ++i) out[w.n++] = marker[i];
        } else if (maxChars) {
            out[0] = '!'; w.n = 1;
        }
    }
    out[w.n] = '\0';
    return w.n;
}

} // namespace pmd
#endif
