#ifndef NVMTL_SURFACE_KEEP_H
#define NVMTL_SURFACE_KEEP_H
#include <stdint.h>
#include <string.h>

// Imported IOSurfaces stay bound for the surface's life (PLAN-drag 1c, #880). The texture that maps a surface's pages
// for the GPU costs a synchronous userptr wire and VM bind to make and an unbind to free; the device's surface cache
// holds it weakly, so CoreAnimation's per-frame wrappers would make a new one every frame. This table holds those
// textures strongly, keyed as the cache is, as Metal keeps an IOSurface-backed texture's mapping for the surface's
// lifetime and as an application keeps an imported VkDeviceMemory (ANV makes a new userptr BO and VM bind per Xe
// import and unbinds at the last release: anv_allocator.c:1911-2010, 2174-2230).
//
// Identity is the kernel surface, not the IOSurfaceRef. Mesa has no such table: on Linux a compositor imports a client
// dma-buf once per wl_buffer, and anv_device_import_bo finds the BO again by its GEM handle and bumps its refcount
// (refs/mesa anv_allocator.c:2029-2113), while the application owns the VkDeviceMemory. On macOS CoreAnimation makes a
// new IOSurfaceRef wrapper for one live surface again and again (IOSurfaceLookup of a live ID returns a wrapper
// distinct from the creator's, seen on the development Mac) and expects Metal to keep the mapping for the surface's
// life, so the plugin holds the import and finds it again by surface ID.
//
// Lifetime: an entry's object is a texture that CFRetains the wrapper of the import that made it (its owner) and lets
// go of it only after its pages are unbound (nvmtl_surface_host_unbind). Any one wrapper keeps the kernel surface: on
// the development Mac a surface stayed alive through a second wrapper after the first was released, and its ID went
// back to the allocator, to be handed to a new surface, only after the last wrapper was released. So while an entry is
// kept, and until its unbind, its surface ID names the same allocation, and a hit by ID through any later wrapper is
// the same pages.
//
// An entry is given up when
//   - its surface's owner let it go ("orphaned": the owner's retain count is the table's own, each kept texture
//     retaining it once) and the entry was also not used for NVMTL_SURFACE_KEEP_ORPHAN_NS, or the orphaned entries'
//     bytes run over NVMTL_SURFACE_KEEP_ORPHAN_BYTES (least recently used first). An orphan is often still in use: the
//     owner is the first wrapper only, and a client's swap chain or a decoder's pool presents the same surface through
//     later wrappers, whose hits keep the entry's use time fresh. Dropping it at once re-imported such a surface (a
//     userptr wire and VM bind, O(pages)) about once a second;
//   - its surface is volatile (purgeable) and the entry is cold, so the system can reclaim the pages - "volatile";
//   - it was not used for NVMTL_SURFACE_KEEP_IDLE_NS, a backstop for a surface whose release the count cannot show;
//   - the table is over NVMTL_SURFACE_KEEP_BYTES or out of slots: cold entries, least recently used first, down to 7/8
//     of the budget in one batch - "evicted". Over the budget, cold orphans go before cold held entries.
// An entry used within NVMTL_SURFACE_KEEP_HOT_NS is never given up for room: with every entry hot a put that needs a
// slot is refused (not kept), and the bytes may run over the budget ("over").
// A surface that really died stays bound up to NVMTL_SURFACE_KEEP_ORPHAN_NS longer, at most
// NVMTL_SURFACE_KEEP_ORPHAN_BYTES of such surfaces at a sweep.
// #880 (was SB-1: 64 entries for 8 s): Stage Manager and Mission Control touched more than 64 keys within 8 s and
// every import evicted (WindowServer: 109,627 evictions of 111,716 imports, 79 % of imports re-imports of a given-up
// key, imports 80-91 % of encode time). Bound: the bytes the table keeps bound (each a wired userptr range in the
// xe VM's PPGTT; the 48-bit PPGTT and the GGTT, which userptr does not use, are not the limit). 1.5 GiB is the
// old table's worst case (64 x 22.6 MB full-panel surfaces) and holds the measured working set (204 IOSurface IDs in
// 90 s of WindowServer at 2.96 MB per import: 600 MB) twice over. Slots: 1024, five times that working set.
#define NVMTL_SURFACE_KEEP_N 1024u
#define NVMTL_SURFACE_KEEP_BYTES (1536ull << 20)
#define NVMTL_SURFACE_KEEP_HOT_NS 250000000ull       // 30 frames at 120 Hz: the current and previous frames and more
#define NVMTL_SURFACE_KEEP_IDLE_NS 60000000000ull    // backstop
#define NVMTL_SURFACE_KEEP_SWEEP_NS 1000000000ull    // orphan / volatile / idle sweep interval
// An orphan's grace: far longer than a swap chain or decoder pool takes to present a surface again (a few frames), far
// shorter than the idle backstop, so a dead surface's pages go soon.
#define NVMTL_SURFACE_KEEP_ORPHAN_NS 10000000000ull
// Orphans kept within their grace: one sixth of the budget, eleven 22.6 MB full-panel surfaces.
#define NVMTL_SURFACE_KEEP_ORPHAN_BYTES (256ull << 20)
// Keys the table gave up, with the reason, so a later import of the same key counts as import_again by that reason.
#define NVMTL_SURFACE_GONE_N 256u
enum { NVMTL_SURFACE_GONE_EVICTED = 1, NVMTL_SURFACE_GONE_ORPHANED, NVMTL_SURFACE_GONE_VOLATILE, NVMTL_SURFACE_GONE_IDLE,
       NVMTL_SURFACE_GONE_WHY_N };

typedef struct {
    uint32_t surface, plane, width, height;
    uint64_t format, options;
} nvmtl_surface_key;
// orphan: the owner held no reference but the table's at the last sweep (nvmtl_surface_keep_sweep writes it; a put
// keeps a new entry unmarked until then).
typedef struct { nvmtl_surface_key key; void *object, *owner; uint64_t used_ns, bytes; unsigned char orphan; } nvmtl_surface_kept;
typedef struct {
    nvmtl_surface_kept entry[NVMTL_SURFACE_KEEP_N];   // unordered; [0, count) used
    uint32_t id[NVMTL_SURFACE_KEEP_N];                // entry[i].key.surface, scanned by a lookup
    unsigned count, count_max;
    uint64_t budget, bytes, bytes_max;                 // budget 0: NVMTL_SURFACE_KEEP_BYTES
    // Ring of given-up keys and their NVMTL_SURFACE_GONE_* reasons.
    nvmtl_surface_key gone[NVMTL_SURFACE_GONE_N]; unsigned char gone_why[NVMTL_SURFACE_GONE_N]; unsigned gone_at, gone_n;
    // #428 / #880: entries given up for room, by their owner's release (orphan_over: those of them taken for the orphan
    // byte cap), for a volatile surface, for idleness; replaced under their key; puts refused for want of a cold slot;
    // puts that left the bytes over the budget; puts of a key given up before, by the reason it was given up.
    unsigned long long evicted, orphaned, orphan_over, volatiles, idle, replaced, refused, over, again[NVMTL_SURFACE_GONE_WHY_N];
} nvmtl_surface_keep;

static inline int nvmtl_surface_key_equal(const nvmtl_surface_key *a, const nvmtl_surface_key *b) {
    return a->surface == b->surface && a->plane == b->plane && a->width == b->width && a->height == b->height &&
           a->format == b->format && a->options == b->options;
}
static inline uint64_t nvmtl_surface_keep_budget(const nvmtl_surface_keep *k) {
    return k->budget ? k->budget : NVMTL_SURFACE_KEEP_BYTES;
}
static inline int nvmtl_surface_keep_find(const nvmtl_surface_keep *k, const nvmtl_surface_key *key) {
    for (unsigned i = 0; i < k->count; ++i)
        if (k->id[i] == key->surface && nvmtl_surface_key_equal(&k->entry[i].key, key)) return (int)i;
    return -1;
}
static inline void nvmtl_surface_keep_gone(nvmtl_surface_keep *k, const nvmtl_surface_key *key, unsigned char why) {
    k->gone[k->gone_at] = *key; k->gone_why[k->gone_at] = why;
    k->gone_at = (k->gone_at + 1) % NVMTL_SURFACE_GONE_N;
    if (k->gone_n < NVMTL_SURFACE_GONE_N) k->gone_n++;
}
// The NVMTL_SURFACE_GONE_* reason of the newest give-up of `key` within the last NVMTL_SURFACE_GONE_N, or 0.
// An orphan's key stays in the ring although its surface may have died: a new surface that gets the dead one's ID
// and the same size and format counts as again by orphan as well; the count cannot tell the two apart.
static inline int nvmtl_surface_keep_was_gone(const nvmtl_surface_keep *k, const nvmtl_surface_key *key) {
    for (unsigned n = 1; n <= k->gone_n; ++n) {
        const unsigned i = (k->gone_at + NVMTL_SURFACE_GONE_N - n) % NVMTL_SURFACE_GONE_N;
        if (nvmtl_surface_key_equal(&k->gone[i], key)) return k->gone_why[i];
    }
    return 0;
}
// Removes entry `at` (the last one moves into its place), puts its key into the ring of given-up keys with `why`, and
// returns its object.
static inline void *nvmtl_surface_keep_take(nvmtl_surface_keep *k, unsigned at, unsigned char why) {
    void *o = k->entry[at].object;
    nvmtl_surface_keep_gone(k, &k->entry[at].key, why);
    k->bytes -= k->entry[at].bytes;
    --k->count;
    k->entry[at] = k->entry[k->count]; k->id[at] = k->id[k->count];
    return o;
}
static inline int nvmtl_surface_keep_hot(const nvmtl_surface_kept *e, uint64_t now_ns) {
    return e->used_ns > now_ns || now_ns - e->used_ns < NVMTL_SURFACE_KEEP_HOT_NS;
}
// The least recently used cold entry, or -1. With orphans_first, the least recently used cold orphan when there is one.
static inline int nvmtl_surface_keep_coldest(const nvmtl_surface_keep *k, uint64_t now_ns, int orphans_first) {
    int at = -1;
    for (unsigned i = 0; i < k->count; ++i) {
        if (nvmtl_surface_keep_hot(&k->entry[i], now_ns)) continue;
        const int o = orphans_first && k->entry[i].orphan, oa = at >= 0 && orphans_first && k->entry[at].orphan;
        if (at < 0 || o > oa || (o == oa && k->entry[i].used_ns < k->entry[at].used_ns)) at = (int)i;
    }
    return at;
}
// The orphaned entries (as marked at the last sweep) and their bytes.
static inline unsigned nvmtl_surface_keep_orphans(const nvmtl_surface_keep *k, uint64_t *bytes) {
    unsigned n = 0; uint64_t b = 0;
    for (unsigned i = 0; i < k->count; ++i)
        if (k->entry[i].orphan) { n++; b += k->entry[i].bytes; }
    *bytes = b;
    return n;
}
// A use of a kept entry: restarts its age. Returns its object, or NULL when not kept.
static inline void *nvmtl_surface_keep_touch(nvmtl_surface_keep *k, const nvmtl_surface_key *key, uint64_t now_ns) {
    const int i = nvmtl_surface_keep_find(k, key);
    if (i < 0) return NULL;
    k->entry[i].used_ns = now_ns;
    return k->entry[i].object;
}
// Keeps `object` (over `owner`, the surface it retains; `bytes` bound) under `key`. Writes the objects the table gives
// up to out (room for NVMTL_SURFACE_KEEP_N + 1) and returns how many: the one kept under the same key, cold entries
// given up for room, or `object` itself when every slot is hot (refused). *again (when not NULL): the
// NVMTL_SURFACE_GONE_* reason when the key was not kept but the table gave it up before, else 0; k->again counts it.
static inline unsigned nvmtl_surface_keep_put(nvmtl_surface_keep *k, const nvmtl_surface_key *key, void *object,
                                              void *owner, uint64_t bytes, uint64_t now_ns, int *again, void **out) {
    unsigned n = 0;
    int at = nvmtl_surface_keep_find(k, key);
    const int why = at < 0 ? nvmtl_surface_keep_was_gone(k, key) : 0;
    if (why) k->again[why]++;
    if (again) *again = why;
    if (at >= 0) {
        if (k->entry[at].object == object) { k->entry[at].used_ns = now_ns; return 0; }
        out[n++] = k->entry[at].object; k->replaced++;
        k->bytes -= k->entry[at].bytes;
    } else {
        if (k->count == NVMTL_SURFACE_KEEP_N) {
            const int c = nvmtl_surface_keep_coldest(k, now_ns, 0);
            if (c < 0) { k->refused++; out[n++] = object; return n; }
            out[n++] = nvmtl_surface_keep_take(k, (unsigned)c, NVMTL_SURFACE_GONE_EVICTED); k->evicted++;
        }
        at = (int)k->count++;
    }
    k->entry[at] = (nvmtl_surface_kept){ *key, object, owner, now_ns, bytes, 0 };
    k->id[at] = key->surface;
    k->bytes += bytes;
    const uint64_t budget = nvmtl_surface_keep_budget(k);
    if (k->bytes > budget) {   // one batch down to 7/8 of the budget, cold entries only, cold orphans first
        const uint64_t low = budget - budget / 8;
        int c;
        while (k->bytes > low && (c = nvmtl_surface_keep_coldest(k, now_ns, 1)) >= 0) {
            out[n++] = nvmtl_surface_keep_take(k, (unsigned)c, NVMTL_SURFACE_GONE_EVICTED); k->evicted++;
        }
        if (k->bytes > budget) k->over++;
    }
    if (k->count > k->count_max) k->count_max = k->count;
    if (k->bytes > k->bytes_max) k->bytes_max = k->bytes;
    return n;
}
// The sweep, in three steps:
//   1. marks the orphans: entries whose owner let go (refs(owner) is no more than the table's entries over it), all
//      decided before any entry goes;
//   2. gives up orphans unused for NVMTL_SURFACE_KEEP_ORPHAN_NS and entries idle for NVMTL_SURFACE_KEEP_IDLE_NS, and
//      lists the keys of cold entries still kept in cold (room for NVMTL_SURFACE_KEEP_N; *ncold), so the caller can
//      ask, outside the table's lock, which are volatile;
//   3. while the orphans left are over NVMTL_SURFACE_KEEP_ORPHAN_BYTES, gives up the least recently used of them, hot
//      or not (a key listed cold in step 2 may be gone after it; the caller's lookups find nothing then).
// Writes the given-up objects to out (room for NVMTL_SURFACE_KEEP_N) and returns how many; orphan_drop[i] (when not
// NULL, zeroed by the caller) is 1 for each orphan among them. Entries over one owner each go by their own use time.
static inline unsigned nvmtl_surface_keep_sweep(nvmtl_surface_keep *k, uint64_t now_ns,
                                                unsigned long (*refs)(void *owner), void **out,
                                                nvmtl_surface_key *cold, unsigned *ncold, unsigned char *orphan_drop) {
    unsigned n = 0, nc = 0;
    for (unsigned i = 0; i < k->count; ++i) {   // 1. marks
        nvmtl_surface_kept *e = &k->entry[i];
        e->orphan = 0;
        if (!refs || !e->owner) continue;
        const unsigned long r = refs(e->owner);
        unsigned long ours = 0;   // entries over the same owner; the scan stops once it has found r
        for (unsigned j = 0; j < k->count && ours < r; ++j)
            ours += k->id[j] == e->key.surface && k->entry[j].owner == e->owner;
        e->orphan = r <= ours;
    }
    for (unsigned i = k->count; i-- > 0;) {   // 2. backwards: the entry a removal moves into i was already visited
        const nvmtl_surface_kept *e = &k->entry[i];
        const uint64_t unused = now_ns > e->used_ns ? now_ns - e->used_ns : 0;   // a use stamped after now_ns: 0
        if (e->orphan && unused >= NVMTL_SURFACE_KEEP_ORPHAN_NS) {
            if (orphan_drop) orphan_drop[n] = 1;
            out[n++] = nvmtl_surface_keep_take(k, i, NVMTL_SURFACE_GONE_ORPHANED); k->orphaned++;
            continue;
        }
        if (unused >= NVMTL_SURFACE_KEEP_IDLE_NS) {
            out[n++] = nvmtl_surface_keep_take(k, i, NVMTL_SURFACE_GONE_IDLE); k->idle++; continue; }
        if (cold && !nvmtl_surface_keep_hot(e, now_ns) && unused >= NVMTL_SURFACE_KEEP_SWEEP_NS) cold[nc++] = e->key;
    }
    uint64_t orphan_bytes;   // 3. the orphan byte cap
    nvmtl_surface_keep_orphans(k, &orphan_bytes);
    while (orphan_bytes > NVMTL_SURFACE_KEEP_ORPHAN_BYTES) {
        int at = -1;
        for (unsigned i = 0; i < k->count; ++i)
            if (k->entry[i].orphan && (at < 0 || k->entry[i].used_ns < k->entry[at].used_ns)) at = (int)i;
        orphan_bytes -= k->entry[at].bytes;
        if (orphan_drop) orphan_drop[n] = 1;
        out[n++] = nvmtl_surface_keep_take(k, (unsigned)at, NVMTL_SURFACE_GONE_ORPHANED); k->orphaned++; k->orphan_over++;
    }
    if (ncold) *ncold = nc;
    return n;
}
// Gives up the entry under `key` when it is still kept and cold (a volatile surface); returns its object or NULL.
static inline void *nvmtl_surface_keep_drop_cold(nvmtl_surface_keep *k, const nvmtl_surface_key *key, uint64_t now_ns) {
    const int i = nvmtl_surface_keep_find(k, key);
    if (i < 0 || nvmtl_surface_keep_hot(&k->entry[i], now_ns)) return NULL;
    k->volatiles++;
    return nvmtl_surface_keep_take(k, (unsigned)i, NVMTL_SURFACE_GONE_VOLATILE);
}
// Key of the pending-surface-write map (NVMTLEventSync.m): surface ID and plane in one integer, 48 bits so the NSNumber
// that boxes it is a tagged pointer (it was a stringWithFormat: string per lookup). IOSurface planes are few; the
// plane keeps 16 bits.
static inline uint64_t nvmtl_surface_writer_key_of(uint32_t surface, uint64_t plane) {
    return ((uint64_t)surface << 16) | (plane & 0xffffu);
}
#endif
