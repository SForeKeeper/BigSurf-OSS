#pragma once
// Passive readout of the x86_64 pmap PV head table for a few physical pages (#676).
//
// pmap_recycle_page panics with "page ... is referenced" when pmap_verify_free(pn) is false
// (xnu-12377 osfmk/x86_64/pmap.c:1405-1430, 1497-1513): the page is outside the managed
// table, its PHYS_MANAGED attribute bit is clear, or pv_head_table[pn].pmap is still set.
// readPage reports each of those for one page, the root entry's pmap and va, and, when the
// caller can take the page's PV lock, the hashed entries chained on the root.
//
// Layout of kernel 25G241 (UUID 1291D44A-C0CD-3AC7-A9E4-CA2749B33959), from the KDK DWARF and
// the release kernel's pmap_verify_free (ffffff80003c6840: cmpl last_managed_page; testb $0x1,
// (pmap_phys_attributes,pn); shlq $5; cmpq $0,0x18(pv_head_table,pn<<5)):
//   struct pv_rooted_entry (0x20): qlink 0x00 (queue_head_t), va_and_flags 0x10, pmap 0x18
//   struct pv_hashed_entry (0x30): qlink 0x00, va_and_flags 0x10, pmap 0x18, ppn 0x20, nexth 0x28
//   struct pmap: ref_count 0x138 (os_refcnt_t, a uint32 count on RELEASE; pm_pdpt follows at 0x140)
// Pure: the kernel glue in BigSurfWatchdog.cpp supplies the loads and the lock; the host
// tests run it over a fake table.
#include <stddef.h>
#include <stdint.h>

namespace bsw {
namespace pv {

constexpr uint32_t DefaultBase = 0x140000;  // the three panics' pages 0x140003-0x140005
constexpr uint32_t DefaultCount = 16;
constexpr uint32_t MaxCount = 64;
constexpr uint32_t MaxChain = 256;          // hashed entries counted per page before giving up

constexpr uintptr_t RootSize = 0x20;
constexpr uintptr_t QueueNext = 0x00;       // qlink.next in both entry types
constexpr uintptr_t EntryVa = 0x10;         // va_and_flags
constexpr uintptr_t EntryPmap = 0x18;
constexpr uintptr_t PmapRefCount = 0x138;
constexpr uint8_t PhysManaged = 0x01;       // INTEL_PTE_VALID
constexpr uint64_t PageMask = 0xfff;        // PVE_VA masks it off; the low bits are PV flags

enum class Root : uint8_t { OutsideTable, Null, Kernel, Other };

struct Tables {
    uintptr_t pvHead = 0;      // value of pv_head_table
    uintptr_t attrs = 0;       // value of pmap_phys_attributes
    uint32_t lastManaged = 0;  // value of last_managed_page
    uintptr_t kernelPmap = 0;  // value of kernel_pmap
};

struct Page {
    uint32_t pn = 0;
    Root root = Root::OutsideTable;
    bool managed = false;      // pn <= last_managed_page and PHYS_MANAGED
    uint8_t attr = 0;
    uint64_t pmap = 0;
    uint64_t va = 0;           // PVE_VA
    uint64_t flags = 0;        // va_and_flags & PAGE_MASK
    int32_t extra = -1;        // hashed entries on the root's queue; -1 when not read
    bool chainCapped = false;  // more than MaxChain
    bool chainBroken = false;  // an entry could not be read
    uint64_t firstPmap = 0;    // first hashed entry, when extra > 0
    uint64_t firstVa = 0;
    bool refRead = false;      // ref_count of an Other pmap, read without faulting
    int32_t refCount = 0;
};

inline bool validRange(uint64_t base, uint64_t count) {
    return count >= 1 && count <= MaxCount && base <= 0xffffffffULL && base + count - 1 <= 0xffffffffULL;
}
inline uint64_t packRange(uint32_t base, uint32_t count) { return uint64_t(base) << 32 | count; }
inline uint32_t rangeBase(uint64_t word) { return uint32_t(word >> 32); }
inline uint32_t rangeCount(uint64_t word) { return uint32_t(word); }

// Mem: load8/load64 read the permanent pmap tables with plain loads; copy(src, dst, n) reads
// anything else without faulting and returns false when it cannot; lock(pai) takes the page's
// PV lock exactly as LOCK_PVH does and returns false when it cannot; unlock(pai) releases it.
template <class Mem> Page readPage(const Tables &t, uint32_t pn, Mem &mem) {
    Page p;
    p.pn = pn;
    if (pn > t.lastManaged) return p;  // IS_MANAGED_PAGE's bound: never index past it
    p.attr = mem.load8(t.attrs + pn);
    p.managed = p.attr & PhysManaged;
    const uintptr_t root = t.pvHead + uintptr_t(pn) * RootSize;
    // pmap only takes the PV lock of managed pages; an unmanaged root is read unlocked.
    const bool locked = p.managed && mem.lock(pn);
    const uint64_t vaFlags = mem.load64(root + EntryVa);
    p.pmap = mem.load64(root + EntryPmap);
    p.va = vaFlags & ~PageMask;
    p.flags = vaFlags & PageMask;
    p.root = !p.pmap ? Root::Null : p.pmap == t.kernelPmap ? Root::Kernel : Root::Other;
    if (locked) {
        // A root that was never used has qlink.next 0; queue_init makes an empty one point at itself.
        uint64_t next = mem.load64(root + QueueNext);
        int32_t n = 0;
        while (next && next != root) {
            if (uint32_t(n) == MaxChain) { p.chainCapped = true; break; }
            uint64_t entry[4];
            if (!mem.copy(uintptr_t(next), entry, sizeof(entry))) { p.chainBroken = true; break; }
            if (n == 0) { p.firstVa = entry[EntryVa / 8] & ~PageMask; p.firstPmap = entry[EntryPmap / 8]; }
            ++n;
            next = entry[QueueNext / 8];
        }
        p.extra = n;
        mem.unlock(pn);
    }
    if (p.root == Root::Other) p.refRead = mem.copy(uintptr_t(p.pmap + PmapRefCount), &p.refCount, sizeof(p.refCount));
    return p;
}

// Panic-only observer. Unlike readPage it never acquires a lock, dereferences a
// pmap or writes a target. All addresses (including symbol storage) go through
// full-length nofault copies. The kernel glue supplies only copy().
namespace panicpv {
constexpr unsigned Pages = 16, PerPage = 2, Nodes = 16, Reads = 128;
constexpr size_t MaxRead = 48, RootText = 128, NodeText = 80, TextSize = 4096;
// One gate read, five globals, two snapshots of attr/root/lock for each
// page, then at most sixteen node attempts (failures included).
static_assert(1 + 5 + 6 * Pages + Nodes <= Reads, "reserve all root snapshots and the Begin gate");
constexpr unsigned Begin = 7;  // IOPlatformExpert.h kPEPanicBegin
struct Symbols { uintptr_t head, attrs, last, kernel, locks; };
struct RootEntry { uint64_t next, prev, vaFlags, pmap; };
struct Node { uint64_t next, prev, vaFlags, pmap; uint32_t ppn, pad; uint64_t hashNext; };
static_assert(sizeof(RootEntry) == 32 && sizeof(Node) == 48, "25G241 PV layout");
enum class State : uint8_t {
    Unreadable, Outside, Held, UnknownLock, Unmanaged, End, NeverUsed,
    PageCap, GlobalCap, Cycle, Malformed, Changed, ReadCap
};
struct Observation {
    RootEntry root;
    Node nodes[PerPage];
    uintptr_t address;
    uint8_t attr, lock;
    bool rootOK, attrOK, lockOK;
    unsigned count;
    State state;
};
struct Capture {
    Observation pages[Pages];
    unsigned reads, nodes;
    uint32_t last;
    uintptr_t kernel;
    bool frozen, globalsOK;
};
inline bool address(uintptr_t a, size_t n, size_t alignment = 1) {
    return n && n <= MaxRead && a >= 0xffff800000000000ULL &&
           a <= UINTPTR_MAX - (n - 1) && !(a & (alignment - 1));
}
inline bool add(uintptr_t base, uintptr_t offset, uintptr_t &out) {
    if (base > UINTPTR_MAX - offset) return false;
    out = base + offset;
    return true;
}
// Readiness precedes admission, but admission precedes the first nofault read
// (including the gate). Other messages/unready calls do not consume the guard;
// disabled/unreadable gates and running CPUs consume it without retry.
inline bool claim(unsigned action, bool ready, unsigned &once) {
    if (action != Begin || !ready) return false;
    unsigned expected = 0;
    return __atomic_compare_exchange_n(&once, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}
template <class Mem> int gate(uintptr_t a, Mem &mem) {
    uint32_t enabled = 0;  // 25G241 boolean_t
    if (!address(a, sizeof(enabled), 4) || !mem.copy(a, &enabled, sizeof(enabled))) return -1;
    return enabled ? 1 : 0;
}
template <class Mem> bool read(Capture &c, Mem &mem, uintptr_t a, void *dst, size_t n, size_t alignment = 1) {
    if (!address(a, n, alignment) || c.reads == Reads) return false;
    ++c.reads;  // failed/short copies consume their call; there are no retries
    uint8_t scratch[MaxRead];
    if (!mem.copy(a, scratch, n)) return false;
    // A short nofault copy may have written a prefix. Publish only full reads,
    // leaving the caller's observation unchanged on every failure.
    auto *bytes = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i) bytes[i] = scratch[i];
    return true;
}
template <class Mem> void capture(const Symbols &s, bool frozen, Mem &mem, Capture &c) {
    c = Capture{};
    c.frozen = frozen;
    if (!frozen) return;
    uintptr_t head = 0, attrs = 0, locks = 0;
    const bool h = read(c, mem, s.head, &head, sizeof(head), 8);
    const bool a = read(c, mem, s.attrs, &attrs, sizeof(attrs), 8);
    const bool l = read(c, mem, s.last, &c.last, sizeof(c.last), 4);
    const bool k = read(c, mem, s.kernel, &c.kernel, sizeof(c.kernel), 8);
    // Missing/unreadable lock storage must not prevent root observations.
    const bool b = read(c, mem, s.locks, &locks, sizeof(locks), 8);
    c.globalsOK = h && a && l && k && address(head, sizeof(RootEntry), 8) &&
                  address(attrs, 1) && address(c.kernel, 8, 8);
    if (!c.globalsOK) return;
    // Reserve the entire first pass for all sixteen roots. No chain can spend
    // another page's initial-read allowance.
    for (unsigned i = 0; i < Pages; ++i) {
        Observation &p = c.pages[i];
        const uint32_t pn = DefaultBase + i;
        if (pn > c.last) { p.state = State::Outside; continue; }
        uintptr_t at = 0;
        if (add(attrs, pn, at)) p.attrOK = read(c, mem, at, &p.attr, 1);
        if (add(head, uintptr_t(pn) * sizeof(RootEntry), p.address))
            p.rootOK = read(c, mem, p.address, &p.root, sizeof(p.root), 8);
        if (b && add(locks, pn / 8, at)) {
            p.lockOK = read(c, mem, at, &p.lock, 1);
            p.lock &= uint8_t(1U << (pn % 8));
        }
    }
    for (unsigned i = 0; i < Pages; ++i) {
        Observation &p = c.pages[i];
        if (p.state == State::Outside) continue;
        if (!p.rootOK || !p.attrOK) p.state = State::Unreadable;
        else if (!p.lockOK) p.state = State::UnknownLock;
        else if (p.lock) p.state = State::Held;
        else if (!(p.attr & PhysManaged)) p.state = State::Unmanaged;
        else {
            uintptr_t next = p.root.next, previous = p.address;
            uintptr_t visited[PerPage] = {};
            for (;;) {
                if (next == p.address) {
                    p.state = p.root.prev == previous ? State::End : State::Malformed;
                    break;
                }
                if (!next) {
                    p.state = !p.count && !p.root.prev && !p.root.pmap && !p.root.vaFlags
                              ? State::NeverUsed : State::Malformed;
                    break;
                }
                bool seen = false;
                for (unsigned j = 0; j < p.count; ++j) seen |= visited[j] == next;
                if (seen) { p.state = State::Cycle; break; }
                if (!address(next, sizeof(Node), 8)) { p.state = State::Malformed; break; }
                if (p.count == PerPage) { p.state = State::PageCap; break; }
                if (c.nodes == Nodes) { p.state = State::GlobalCap; break; }
                if (c.reads == Reads) { p.state = State::ReadCap; break; }
                Node node{};
                ++c.nodes;  // attempted node reads, including unreadable nodes
                if (!read(c, mem, next, &node, sizeof(node), 8)) { p.state = State::Unreadable; break; }
                if (node.ppn != DefaultBase + i || node.prev != previous || !address(node.pmap, 8, 8)) {
                    p.state = State::Malformed;
                    break;
                }
                visited[p.count] = next;
                p.nodes[p.count++] = node;
                previous = next;
                next = node.next;  // qlink.next, never hashNext
            }
        }
        // Frozen CPUs are necessary but lock ownership can mark an interrupted
        // mutation. Even an apparently unlocked queue gets a second snapshot.
        RootEntry root{};
        uint8_t attr = 0, lock = 0;
        uintptr_t at = 0;
        const bool rr = read(c, mem, p.address, &root, sizeof(root), 8);
        const bool ar = add(attrs, DefaultBase + i, at) && read(c, mem, at, &attr, 1);
        const bool lr = b && add(locks, (DefaultBase + i) / 8, at) && read(c, mem, at, &lock, 1);
        lock &= uint8_t(1U << ((DefaultBase + i) % 8));
        if ((p.rootOK && rr && (root.next != p.root.next || root.prev != p.root.prev ||
             root.vaFlags != p.root.vaFlags || root.pmap != p.root.pmap)) ||
            (p.attrOK && ar && attr != p.attr) || (p.lockOK && lr && lock != p.lock))
            p.state = State::Changed;
        else if (!rr || !ar || (p.lockOK && !lr)) p.state = State::Unreadable;
    }
}
}  // namespace panicpv

}  // namespace pv
}  // namespace bsw
