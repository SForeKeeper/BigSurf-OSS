// Host tests for the PV head table probe (PvProbe.hpp, #676) over a fake pmap table.
#include "../PvProbe.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <map>
#include <algorithm>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsw::pv;

struct HashedEntry { uint64_t next, prev, vaFlags, pmap, ppn, nexth; };
static_assert(sizeof(HashedEntry) == 0x30, "pv_hashed_entry size");

struct FakeMem {
    std::set<uintptr_t> unreadable;
    bool canLock = true, canCopy = true;
    std::vector<uint32_t> held;
    unsigned locks = 0;
    uint8_t load8(uintptr_t a) { return *reinterpret_cast<const uint8_t *>(a); }
    uint64_t load64(uintptr_t a) { return *reinterpret_cast<const uint64_t *>(a); }
    bool copy(uintptr_t src, void *dst, size_t n) {
        if (!canCopy || unreadable.count(src)) return false;
        memcpy(dst, reinterpret_cast<const void *>(src), n);
        return true;
    }
    bool lock(uint32_t pai) { if (!canLock) return false; held.push_back(pai); ++locks; return true; }
    void unlock(uint32_t pai) { assert(!held.empty() && held.back() == pai); held.pop_back(); }
};

struct FakeTable {
    static constexpr uint32_t Last = 0x14000f;  // last_managed_page
    std::vector<uint8_t> attrs = std::vector<uint8_t>(Last + 1, 0);  // exactly up to last_managed_page: ASan catches a read past it
    std::vector<uint64_t> roots = std::vector<uint64_t>((Last + 1) * 4, 0);
    uint64_t kernelPmapStore[0x30] = {};
    uint64_t userPmap[0x30] = {};  // 0x180 bytes like struct pmap
    Tables tables() {
        Tables t;
        t.pvHead = uintptr_t(roots.data());
        t.attrs = uintptr_t(attrs.data());
        t.lastManaged = Last;
        t.kernelPmap = uintptr_t(kernelPmapStore);
        return t;
    }
    uint64_t *root(uint32_t pn) { return &roots[size_t(pn) * 4]; }
    void setRoot(uint32_t pn, uint64_t pmap, uint64_t vaFlags) {
        attrs[pn] |= PhysManaged;
        root(pn)[2] = vaFlags;
        root(pn)[3] = pmap;
        root(pn)[0] = root(pn)[1] = uintptr_t(root(pn));  // queue_init
    }
    void chain(uint32_t pn, std::vector<HashedEntry> &entries) {  // insque at the tail, circular through the root
        uint64_t head = uintptr_t(root(pn)), prev = head;
        for (auto &e : entries) {
            e.prev = prev;
            if (prev == head) root(pn)[0] = uintptr_t(&e);
            else reinterpret_cast<HashedEntry *>(prev)->next = uintptr_t(&e);
            prev = uintptr_t(&e);
        }
        if (!entries.empty()) entries.back().next = head;
    }
};

static void ranges() {
    CHECK(!validRange(0x140000, 0));
    CHECK(validRange(0x140000, 1));
    CHECK(validRange(0x140000, MaxCount));
    CHECK(!validRange(0x140000, MaxCount + 1));
    CHECK(validRange(0xffffffffULL, 1));
    CHECK(!validRange(0xffffffffULL, 2));
    CHECK(!validRange(0x100000000ULL, 1));
    const uint64_t w = packRange(0x7da5f0, 16);
    CHECK(rangeBase(w) == 0x7da5f0 && rangeCount(w) == 16);
    CHECK(rangeBase(packRange(DefaultBase, DefaultCount)) == 0x140000 && DefaultCount == 16);
}

static void outsideTable() {
    FakeTable f;
    FakeMem m;
    const Page p = readPage(f.tables(), FakeTable::Last + 1, m);
    CHECK(p.root == Root::OutsideTable && !p.managed && p.extra == -1 && m.locks == 0);
    const Page far = readPage(f.tables(), 0x7da5fb, m);
    CHECK(far.root == Root::OutsideTable && far.pn == 0x7da5fb && m.locks == 0);
}

static void managedBoundary() {
    FakeTable f;
    f.setRoot(FakeTable::Last, 0, 0);
    FakeMem m;
    const Page p = readPage(f.tables(), FakeTable::Last, m);
    CHECK(p.root == Root::Null && p.managed && p.extra == 0 && m.locks == 1 && m.held.empty());
}

static void unmanaged() {
    FakeTable f;
    f.attrs[0x140004] = 0x20;  // PHYS_REFERENCED only: pmap_verify_free is false for this page
    f.root(0x140004)[3] = 0;
    FakeMem m;
    const Page p = readPage(f.tables(), 0x140004, m);
    CHECK(p.root == Root::Null && !p.managed && p.attr == 0x20 && p.extra == -1 && m.locks == 0);
}

static void nullRoots() {
    FakeTable f;
    f.attrs[0x140000] = PhysManaged;  // never used: qlink.next 0
    f.setRoot(0x140001, 0, 0);        // used and emptied: qlink points at itself
    FakeMem m;
    const Page a = readPage(f.tables(), 0x140000, m);
    const Page b = readPage(f.tables(), 0x140001, m);
    CHECK(a.root == Root::Null && a.extra == 0 && b.root == Root::Null && b.extra == 0 && !a.refRead);
    CHECK(m.locks == 2 && m.held.empty());
}

static void kernelRoot() {
    FakeTable f;
    f.setRoot(0x140003, uintptr_t(f.kernelPmapStore), 0xffffff8123456000ULL | 0x5);
    FakeMem m;
    const Page p = readPage(f.tables(), 0x140003, m);
    CHECK(p.root == Root::Kernel && p.va == 0xffffff8123456000ULL && p.flags == 0x5 && p.extra == 0 && !p.refRead);
}

static void userRootWithChain() {
    FakeTable f;
    f.userPmap[PmapRefCount / 8] = 3;
    f.setRoot(0x140005, uintptr_t(f.userPmap), 0x7ff812345000ULL);
    std::vector<HashedEntry> e(2);
    e[0].vaFlags = 0xffffff9000001000ULL | 0x1;
    e[0].pmap = uintptr_t(f.kernelPmapStore);
    e[1].vaFlags = 0x100000000ULL;
    e[1].pmap = uintptr_t(f.userPmap);
    f.chain(0x140005, e);
    FakeMem m;
    const Page p = readPage(f.tables(), 0x140005, m);
    CHECK(p.root == Root::Other && p.pmap == uintptr_t(f.userPmap) && p.va == 0x7ff812345000ULL);
    CHECK(p.extra == 2 && !p.chainCapped && !p.chainBroken);
    CHECK(p.firstPmap == uintptr_t(f.kernelPmapStore) && p.firstVa == 0xffffff9000001000ULL);
    CHECK(p.refRead && p.refCount == 3 && m.held.empty());
}

static void unreadable() {
    FakeTable f;
    f.setRoot(0x140006, uintptr_t(f.userPmap), 0x1000);
    std::vector<HashedEntry> e(2);
    f.chain(0x140006, e);
    FakeMem m;
    m.unreadable.insert(uintptr_t(&e[1]));
    m.unreadable.insert(uintptr_t(f.userPmap) + PmapRefCount);  // a freed pmap: ref_count reads short
    const Page p = readPage(f.tables(), 0x140006, m);
    CHECK(p.extra == 1 && p.chainBroken && !p.refRead && m.held.empty());
}

static void capped() {
    FakeTable f;
    f.setRoot(0x140007, uintptr_t(f.userPmap), 0x1000);
    std::vector<HashedEntry> e(1);
    f.chain(0x140007, e);
    e[0].next = uintptr_t(&e[0]);  // a corrupted queue that never returns to the root
    FakeMem m;
    const Page p = readPage(f.tables(), 0x140007, m);
    CHECK(p.extra == int32_t(MaxChain) && p.chainCapped && m.held.empty());
}

static void noLock() {
    FakeTable f;
    f.userPmap[PmapRefCount / 8] = 1;
    f.setRoot(0x140008, uintptr_t(f.userPmap), 0x2000);
    FakeMem m;
    m.canLock = false;
    const Page p = readPage(f.tables(), 0x140008, m);
    CHECK(p.root == Root::Other && p.extra == -1 && p.refRead && p.refCount == 1);
    FakeMem n;
    n.canCopy = false;
    const Page q = readPage(f.tables(), 0x140008, n);
    CHECK(q.extra == 0 && !q.refRead);  // empty queue needs no copy
}

namespace pp = bsw::pv::panicpv;
// Synthetic kernel addresses prevent the observer from accidentally relying on
// native host pointers. The only available operation is bounded copy: no load,
// lock, task lookup or write interface is supplied to production capture().
struct PanicMem {
    std::map<uintptr_t, std::vector<uint8_t>> bytes;
    std::map<uintptr_t, unsigned> hits;
    std::map<uintptr_t, unsigned> failAt, shortAt;
    uintptr_t change = 0;
    unsigned changeByte = 0, changeHit = 2;
    unsigned *admission = nullptr;
    std::vector<uintptr_t> calls;
    template <class T> void put(uintptr_t a, const T &v) {
        const auto *p = reinterpret_cast<const uint8_t *>(&v);
        bytes[a] = std::vector<uint8_t>(p, p + sizeof(v));
    }
    bool copy(uintptr_t src, void *dst, size_t n) {
        CHECK(pp::address(src, n));
        CHECK(n <= pp::MaxRead);
        calls.push_back(src);
        if (admission) CHECK(!pp::claim(pp::Begin, true, *admission));  // reentry during the first nofault read
        const unsigned hit = ++hits[src];
        if (failAt[src] == hit) return false;
        auto it = bytes.upper_bound(src);
        if (it == bytes.begin()) return false;
        --it;
        const size_t offset = src - it->first;
        if (offset > it->second.size() || n > it->second.size() - offset) return false;
        const bool shortCopy = shortAt[src] == hit;
        memcpy(dst, it->second.data() + offset, n - unsigned(shortCopy));
        if (src == change && hit == changeHit) static_cast<uint8_t *>(dst)[changeByte] ^= 1;
        return !shortCopy;
    }
};
struct PanicFixture {
    static constexpr uintptr_t Base = 0xffff800010000000ULL;
    pp::Symbols symbols{Base, Base + 8, Base + 16, Base + 24, Base + 32};
    const uintptr_t head = Base + 0x10000000, attrs = Base + 0x20000000,
                    locks = Base + 0x30000000, kernel = Base + 0x40000000;
    PanicMem mem;
    pp::Capture result{};
    uintptr_t root(unsigned i) const { return head + uintptr_t(DefaultBase + i) * 32; }
    uintptr_t attr(unsigned i) const { return attrs + DefaultBase + i; }
    uintptr_t lock(unsigned i) const { return locks + (DefaultBase + i) / 8; }
    uintptr_t node(unsigned i, unsigned j) const { return Base + 0x50000000 + i * 256 + j * 48; }
    PanicFixture() {
        mem.put(symbols.head, head); mem.put(symbols.attrs, attrs);
        mem.put(symbols.last, uint32_t(DefaultBase + 15)); mem.put(symbols.kernel, kernel);
        mem.put(symbols.locks, locks);
        for (unsigned i = 0; i < 16; ++i) {
            mem.put(root(i), pp::RootEntry{root(i), root(i), 0, 0});
            mem.put(attr(i), uint8_t(PhysManaged));
            mem.put(lock(i), uint8_t(0));
        }
    }
    void chain(unsigned i, unsigned count) {
        mem.put(root(i), pp::RootEntry{node(i, 0), node(i, count - 1), 0x12345003, kernel});
        for (unsigned j = 0; j < count; ++j)
            mem.put(node(i, j), pp::Node{j + 1 == count ? root(i) : node(i, j + 1),
                    j ? node(i, j - 1) : root(i), 0xabcdef005, kernel + 0x1000,
                    DefaultBase + i, 0, 0x1111});  // hashNext is intentionally invalid
    }
    void run(bool frozen = true) {
        const auto before = mem.bytes;
        pp::capture(symbols, frozen, mem, result);
        CHECK(mem.bytes == before);  // no target writes, including held lock bits
        CHECK(result.reads == mem.calls.size());
        CHECK(result.reads <= pp::Reads && result.nodes <= pp::Nodes);
        for (const auto &p : result.pages) CHECK(p.count <= pp::PerPage);
    }
};
constexpr uintptr_t PanicFixture::Base;
static void panicRootsAndBounds() {
    PanicFixture f;
    f.mem.put(f.root(1), pp::RootEntry{f.root(1), f.root(1), 0x12345abc, f.kernel});
    f.mem.put(f.root(2), pp::RootEntry{f.root(2), f.root(2), 0xabcde001, f.kernel + 0x1000});
    f.mem.put(f.attr(3), uint8_t(0x20));
    f.mem.put(f.root(4), pp::RootEntry{});
    f.run();
    CHECK(f.result.globalsOK && f.result.frozen && f.result.reads == 101);
    for (unsigned i = 0; i < 16; ++i) CHECK(f.result.pages[i].rootOK && f.result.pages[i].attrOK);
    CHECK(f.result.pages[0].root.pmap == 0);
    CHECK(f.result.pages[1].root.pmap == f.result.kernel);
    CHECK((f.result.pages[1].root.vaFlags & ~PageMask) == 0x12345000);
    CHECK((f.result.pages[1].root.vaFlags & PageMask) == 0xabc);
    CHECK(f.result.pages[2].root.pmap != f.result.kernel);
    CHECK(f.result.pages[3].state == pp::State::Unmanaged && f.result.pages[3].attr == 0x20);
    CHECK(f.result.pages[4].state == pp::State::NeverUsed);
    CHECK(f.result.pages[0].state == pp::State::End);
    PanicFixture boundary;
    boundary.mem.put(boundary.symbols.last, uint32_t(DefaultBase));
    boundary.run();
    CHECK(boundary.result.pages[0].rootOK);
    for (unsigned i = 1; i < 16; ++i) {
        CHECK(boundary.result.pages[i].state == pp::State::Outside);
        CHECK(!boundary.mem.hits[boundary.root(i)] && !boundary.mem.hits[boundary.attr(i)]);
    }
}
static void panicChainsAndCaps() {
    PanicFixture one; one.chain(0, 1); one.run();
    CHECK(one.result.pages[0].count == 1 && one.result.pages[0].state == pp::State::End);
    CHECK(one.result.pages[0].nodes[0].ppn == DefaultBase);
    PanicFixture two; two.chain(0, 2); two.run();
    CHECK(two.result.pages[0].count == 2 && two.result.pages[0].state == pp::State::End);
    PanicFixture cap; cap.chain(0, 3); cap.run();
    CHECK(cap.result.pages[0].count == 2 && cap.result.pages[0].state == pp::State::PageCap);
    CHECK(!cap.mem.hits[cap.node(0, 2)]);
    PanicFixture global;
    for (unsigned i = 0; i < 16; ++i) global.chain(i, 2);
    global.run();
    CHECK(global.result.nodes == 16 && global.result.reads == 117);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(global.result.pages[i].rootOK);
        CHECK(global.result.pages[i].state == (i < 8 ? pp::State::End : pp::State::GlobalCap));
        const auto rootRead = std::find(global.mem.calls.begin(), global.mem.calls.end(), global.root(i));
        const auto firstNode = std::find(global.mem.calls.begin(), global.mem.calls.end(), global.node(0, 0));
        CHECK(rootRead < firstNode);  // all roots before any shared node allowance
    }
}
static void panicFailures() {
    // Full and short copies at every global and every structure in both passes.
    for (unsigned shortCopy = 0; shortCopy != 2; ++shortCopy) {
        for (unsigned g = 0; g < 5; ++g) {
            PanicFixture f;
            auto &faults = shortCopy ? f.mem.shortAt : f.mem.failAt;
            faults[f.symbols.head + g * 8] = 1;
            f.run();
            CHECK(f.result.globalsOK == (g == 4));
            CHECK(g != 4 || (f.result.pages[15].rootOK && f.result.pages[0].state == pp::State::UnknownLock));
        }
        for (unsigned structure = 0; structure < 4; ++structure) {
            for (unsigned pass = 1; pass <= (structure == 3 ? 1U : 2U); ++pass) {
                PanicFixture f; f.chain(0, 1);
                const uintptr_t targets[] = {f.root(0), f.attr(0), f.lock(0), f.node(0, 0)};
                (shortCopy ? f.mem.shortAt : f.mem.failAt)[targets[structure]] = structure == 2 && pass == 2 ? 9 : pass;
                f.run();
                CHECK(f.result.pages[0].state == (structure == 2 && pass == 1 ? pp::State::UnknownLock : pp::State::Unreadable));
                CHECK(f.result.pages[15].rootOK);
            }
        }
    }
    // Invalid symbol storage and global pointer values never reach copy().
    const uintptr_t bad[] = {0, 0x0000800000000000ULL, PanicFixture::Base + 1, UINTPTR_MAX - 3};
    for (uintptr_t ptr : bad) {
        PanicFixture symbol; symbol.symbols.head = ptr; symbol.run();
        CHECK(!symbol.result.globalsOK && symbol.mem.hits[ptr] == 0);
        PanicFixture value; value.mem.put(value.symbols.head, ptr); value.run();
        CHECK(!value.result.globalsOK);
    }
    PanicFixture overflow;
    overflow.mem.put(overflow.symbols.head, uintptr_t(UINTPTR_MAX - 31));
    overflow.run();
    CHECK(overflow.result.globalsOK && !overflow.result.pages[0].rootOK);
    uintptr_t out = 0;
    CHECK(!pp::add(UINTPTR_MAX - 1, 2, out));
    CHECK(!pp::address(UINTPTR_MAX, 2));
    // Failed/short nofault copies must never publish partial observations.
    for (size_t n : {size_t(1), size_t(4), size_t(8), size_t(32), size_t(48)}) {
        for (unsigned shortCopy = 0; shortCopy < 2; ++shortCopy) {
            PanicMem staged;
            uint8_t source[48], destination[48], before[48];
            memset(source, 0xa5, sizeof(source));
            memset(destination, 0x5a, sizeof(destination));
            memcpy(before, destination, sizeof(before));
            staged.put(PanicFixture::Base, source);
            (shortCopy ? staged.shortAt : staged.failAt)[PanicFixture::Base] = 1;
            pp::Capture capture{};
            CHECK(!pp::read(capture, staged, PanicFixture::Base, destination, n));
            CHECK(!memcmp(destination, before, sizeof(destination)));
            CHECK(capture.reads == 1);
            CHECK(pp::read(capture, staged, PanicFixture::Base, destination, n));
            CHECK(!memcmp(destination, source, n));
            CHECK(!memcmp(destination + n, before + n, sizeof(destination) - n));
        }
    }
    // The nofault budget charges failures and rejects attempts past the cap.
    PanicMem mem;
    pp::Capture c{};
    uint64_t word = 0;
    for (unsigned i = 0; i < pp::Reads + 2; ++i) CHECK(!pp::read(c, mem, PanicFixture::Base, &word, sizeof(word), 8));
    CHECK(c.reads == pp::Reads && mem.calls.size() == pp::Reads);
}
static void panicMalformedAndLocks() {
    for (unsigned variant = 0; variant < 8; ++variant) {
        PanicFixture f; f.chain(0, 2);
        pp::Node node{f.root(0), f.root(0), 0x1001, f.kernel, DefaultBase, 0, 0};
        pp::State expected = pp::State::Malformed;
        switch (variant) {
            case 0: node.next = f.node(0, 0); expected = pp::State::Cycle; break;
            case 1: node.ppn++; break;
            case 2: node.prev = 0; break;
            case 3: node.next = 0; break;
            case 4: node.next = 0x1000; break;
            case 5: node.next = f.node(0, 1) + 1; break;
            case 6: node.next = UINTPTR_MAX - 7; break;
            case 7: node.pmap = 0; break;
        }
        f.mem.put(f.node(0, 0), node); f.run();
        CHECK(f.result.pages[0].state == expected);
    }
    PanicFixture twoCycle; twoCycle.chain(0, 2);
    twoCycle.mem.put(twoCycle.node(0, 1), pp::Node{twoCycle.node(0, 0), twoCycle.node(0, 0), 0,
                     twoCycle.kernel, DefaultBase, 0, 0});
    twoCycle.run(); CHECK(twoCycle.result.pages[0].state == pp::State::Cycle);
    PanicFixture tail; tail.chain(0, 1);
    tail.mem.put(tail.root(0), pp::RootEntry{tail.node(0, 0), tail.root(0), 0, tail.kernel});
    tail.run(); CHECK(tail.result.pages[0].state == pp::State::Malformed);
    PanicFixture held; held.chain(0, 1); held.mem.put(held.lock(0), uint8_t(1)); held.run();
    CHECK(held.result.pages[0].rootOK && held.result.pages[0].state == pp::State::Held);
    CHECK(held.result.nodes == 0);
    PanicFixture unknown; unknown.mem.put(unknown.symbols.locks, uintptr_t(0)); unknown.run();
    CHECK(unknown.result.pages[15].rootOK && unknown.result.pages[0].state == pp::State::UnknownLock);
    for (unsigned changed = 0; changed < 3; ++changed) {
        PanicFixture f; f.chain(0, 1);
        f.mem.change = changed == 0 ? f.root(0) : changed == 1 ? f.attr(0) : f.lock(0);
        if (changed == 2) f.mem.changeHit = 9;  // eight initial observations share this bitmap byte
        f.run(); CHECK(f.result.pages[0].state == pp::State::Changed);
    }
}
static void panicActivation() {
    for (unsigned mode = 0; mode < 4; ++mode) {
        PanicMem mem;
        mem.put(PanicFixture::Base, uint32_t(mode == 0 ? 0 : 1));
        if (mode == 2) mem.failAt[PanicFixture::Base] = 1;
        if (mode == 3) mem.shortAt[PanicFixture::Base] = 1;
        const auto before = mem.bytes;
        unsigned once = 0;
        CHECK(pp::claim(pp::Begin, true, once));
        mem.admission = &once;
        CHECK(pp::gate(PanicFixture::Base, mem) == (mode < 2 ? int(mode) : -1));
        CHECK(!pp::claim(pp::Begin, true, once));  // disabled/unreadable also consume admission
        CHECK(mem.bytes == before && mem.calls.size() == 1);
    }
    PanicMem invalid;
    CHECK(pp::gate(0, invalid) == -1 && invalid.calls.empty());
    CHECK(pp::gate(PanicFixture::Base + 1, invalid) == -1 && invalid.calls.empty());
    unsigned once = 0;
    CHECK(!pp::claim(1, true, once) && once == 0);
    CHECK(!pp::claim(pp::Begin, false, once) && once == 0);
    CHECK(pp::claim(pp::Begin, true, once) && once == 1);
    CHECK(!pp::claim(pp::Begin, true, once));  // nested Begin / duplicate Begin
    PanicFixture running; running.run(false);
    CHECK(running.mem.calls.empty() && !running.result.frozen && !running.result.nodes);
    CHECK(!pp::claim(pp::Begin, true, once));  // no retry after non-frozen skip
}

int main() {
    panicRootsAndBounds();
    panicChainsAndCaps();
    panicFailures();
    panicMalformedAndLocks();
    panicActivation();
    ranges();
    outsideTable();
    managedBoundary();
    unmanaged();
    nullRoots();
    kernelRoot();
    userRootWithChain();
    unreadable();
    capped();
    noLock();
    printf("PvProbe: %u checks passed\n", checks);
    return 0;
}
