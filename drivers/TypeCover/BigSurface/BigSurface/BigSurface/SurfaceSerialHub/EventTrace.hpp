#ifndef BIGSURF_SAM_EVENT_TRACE_HPP
#define BIGSURF_SAM_EVENT_TRACE_HPP
#include <stddef.h>
#include <stdint.h>
namespace BigSurfSAM {
// Header of one SAM event frame. Deliberately has no payload field: HID events
// carry keystrokes and touch coordinates, which must never reach the registry.
struct EventHeader {
    uint8_t tc {0}, tid {0}, iid {0}, cid {0};
    uint16_t rqid {0}, length {0};
    uint64_t time_ns {0};
};

// Last N headers, oldest first on snapshot. Caller serializes (SAM gate).
template<size_t N> class EventRing {
    EventHeader ring[N] {};
    uint64_t total {0};
public:
    void record(const EventHeader &header) { ring[total % N] = header; ++total; }
    uint64_t recorded() const { return total; }
    size_t snapshot(EventHeader *out, size_t capacity) const {
        size_t count = total < N ? static_cast<size_t>(total) : N;
        if (count > capacity) count = capacity;
        for (size_t i = 0; i < count; ++i)
            out[i] = ring[(total - count + i) % N];
        return count;
    }
};

// Exact counts per (TC, TID, IID, CID). A bounded table: a tuple seen after
// it is full is counted only in overflow, never by evicting a known tuple.
template<size_t N> class EventCounters {
public:
    struct Entry { uint8_t tc {0}, tid {0}, iid {0}, cid {0}; uint64_t count {0}; };
private:
    Entry entries[N] {};
    size_t used {0};
    uint64_t overflow {0};
public:
    void count(const EventHeader &h) {
        for (size_t i = 0; i < used; ++i) {
            Entry &e = entries[i];
            if (e.tc == h.tc && e.tid == h.tid && e.iid == h.iid && e.cid == h.cid) { ++e.count; return; }
        }
        if (used == N) { ++overflow; return; }
        Entry &e = entries[used++];
        e.tc = h.tc; e.tid = h.tid; e.iid = h.iid; e.cid = h.cid; e.count = 1;
    }
    size_t size() const { return used; }
    const Entry &at(size_t index) const { return entries[index]; }
    uint64_t overflowed() const { return overflow; }
};

// Everything the SAM receive path records about events, copied as one value.
struct EventDiagnostics {
    static const size_t kRecent = 16, kRecentNonHID = 8, kTuples = 32;
    EventRing<kRecent> recent;
    EventRing<kRecentNonHID> recentNonHID; // KIP/SAM events, not drowned by HID input
    EventCounters<kTuples> tuples;
    uint64_t unhandled {0};
    void record(const EventHeader &header, uint8_t hidCategory) {
        recent.record(header);
        if (header.tc != hidCategory) recentNonHID.record(header);
        tuples.count(header);
    }
    // Changes whenever anything above changes; lets the publisher skip work.
    uint64_t version() const { return recent.recorded() + unhandled; }
};

// Rate-limited "publish now?" decision for always-on counters. The first value
// and any value after a quiet interval are published immediately, so a single
// report arriving after silence is always visible.
struct PublishThrottle {
    uint64_t last {0};
    bool published {false};
    bool due(uint64_t now, uint64_t interval) {
        if (published && now - last < interval) return false;
        published = true;
        last = now;
        return true;
    }
};
}
#endif
