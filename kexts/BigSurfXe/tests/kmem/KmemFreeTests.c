// SPDX-License-Identifier: MIT
/*
 * #676: kmem_free on NullMoth's page pool (shim/nullmoth/bsdcompat/src/nmx_page.c) with the actual allocator text:
 * the registry, the backings, nmx_phys_to_page and the kmem functions, compiled between the doubles below
 * (tools/tests/test_xe_kmem_free.py pastes them in at ACTUAL_SHIM_SOURCES). xnu's side is a table of wired blocks:
 * an address has a physical page while its block lives and none after the block went back.
 * #702 E-NMX-RUNCACHE: a freed two-page run (kmalloc of 4097..8192 bytes) is kept for the next one; the refusal
 * cases use three-page runs, which always go back to xnu.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE 4096UL
#define PAGE_MASK (PAGE_SIZE - 1)
#define atop(x) ((unsigned long)(x) >> PAGE_SHIFT)
#define round_page(x) (((uintptr_t)(x) + PAGE_MASK) & ~PAGE_MASK)
#define trunc_page(x) ((uintptr_t)(x) & ~PAGE_MASK)
#define CHUNK_PAGES 512
#define REG_BUCKET_BITS 18
#define REG_BUCKETS (1u << REG_BUCKET_BITS)
#define BUS_SPACE_MAXADDR 0xffffffffffffffffULL
#define VPO_UNMANAGED 0x04
#define VM_MEMATTR_WRITE_BACK 6
#define VM_MEMATTR_DEFAULT VM_MEMATTR_WRITE_BACK
#define PG_FICTITIOUS 0x1
#define VM_ALLOC_WIRED 0x20
#define VM_ALLOC_ZERO 0x40
#define M_WAITOK 0x2
#define M_ZERO 0x100
#define M_NMXPAGE 0
#define FALSE 0

typedef unsigned int u_int;
typedef unsigned long u_long;
typedef uint64_t vm_paddr_t;
typedef size_t vm_size_t;
typedef int vm_memattr_t;
typedef int boolean_t;
typedef int lck_spin_t;

struct pin_ref;
struct vm_page {
    vm_paddr_t phys_addr;
    void *nmx_kva, *nmx_alloc, *object;
    struct pin_ref *nmx_pins;
    u_int ref_count, flags, oflags, nmx_ext_refs, nmx_gpu_refs, nmx_own_flags;
    struct { int pat_mode; } md;
    struct { struct { struct { void *sle_next; } ss; } s; } plinks;
};
typedef struct vm_page *vm_page_t;

static int irq_on = 1, locked;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { int was = irq_on; irq_on = enable; return was; }
static void lck_spin_lock(lck_spin_t *l) { assert(!locked); locked = 1; (void)l; }
static void lck_spin_unlock(lck_spin_t *l) { assert(locked); locked = 0; (void)l; }
#ifdef EDITED
/* E-NMX-REGTABLE: the registry's stripe locks and pool lock are separate locks; no path here nests them */
static void *nmx_lck_grp;
#define LCK_ATTR_NULL NULL
static lck_spin_t *lck_spin_alloc_init(void *grp, void *attr) { (void)grp; (void)attr; return calloc(1, sizeof(lck_spin_t)); }
#endif

static void *t_malloc(size_t n, int flags)
{
    void *p = malloc(n);
    assert(p != NULL);
    if (flags & M_ZERO)
        memset(p, 0, n);
    return p;
}
#define malloc(n, t, f) t_malloc(n, f)
#define free(p, t) (free)(p)

/* xnu: wired blocks, each with a made-up physical run; freed blocks lose their translation */
enum { BLOCKS = 160 };
static struct block { void *kva; size_t size; uint64_t pa; int live; } blocks[BLOCKS];
static int nblocks, blocks_freed;
static uint64_t foreign_va, foreign_pa;   /* a kernel address that belongs to somebody else */

static void *nmx_xnu_mem_alloc(size_t size, int contiguous, uint64_t max_phys, size_t align, void **handle)
{
    (void)contiguous; (void)max_phys; (void)align;
    assert(nblocks < BLOCKS);
    struct block *b = &blocks[nblocks];
    b->kva = aligned_alloc(PAGE_SIZE, size);
    b->size = size;
    b->pa = 0x140000000ULL + (uint64_t)nblocks * 0x1000000ULL;
    b->live = 1;
    nblocks++;
    *handle = b;
    return b->kva;
}

static void nmx_xnu_mem_free(void *handle)
{
    struct block *b = handle;
    assert(b >= blocks && b < blocks + BLOCKS && b->live);   /* a wild handle would be a second release */
    b->live = 0;
    blocks_freed++;
}

static uint64_t nmx_xnu_kva_to_phys(const void *va)
{
    uintptr_t a = (uintptr_t)va;
    for (int i = 0; i < nblocks; i++)
        if (blocks[i].live && a >= (uintptr_t)blocks[i].kva && a < (uintptr_t)blocks[i].kva + blocks[i].size)
            return blocks[i].pa + (a - (uintptr_t)blocks[i].kva);
    if (foreign_va != 0 && trunc_page(a) == foreign_va)
        return foreign_pa + (a & PAGE_MASK);
    return 0;
}

#ifdef EDITED
/* E-NMX-OWN's page accounting (tools/tests/test_xe_own.py covers it): no page has a GPU entry here */
void nmx_own_pooled(struct vm_page *m) { (void)m; }
int nmx_own_unpool(struct vm_page *m) { (void)m; return 0; }
void nmx_own_freed(struct vm_page *m, int chunk) { (void)m; (void)chunk; }
int nmx_own_leave(struct vm_page *m, void *caller) { (void)m; (void)caller; return 0; }
/* E-BO-WAIT-POOL: the pool-grow span of debug.bigsurfxe_waits */
unsigned long long bsxe_wt_now(void) { return 0; }
void bsxe_wt_pool_grow(unsigned long long t0) { (void)t0; }
/* E-NMX-VMAP-CHECK's kind lookup (nmx_xnu_map_pages, not reached here) */
int nmx_own_kind(uint64_t pa) { (void)pa; return 1; }
/* E-NMX-BUDDY: the pool's refill worker is never started here */
#include "../pool_thread_double.h"
/* E-NMX-BUDDY's release of chunks to xnu and its tick (test_xe_own.py's bound-* cases cover them), not run here */
static int own_page_idle_locked(struct vm_page *m) { (void)m; return 0; }
uint64_t nmx_free_pages(void) { return 0; }
void nmx_eventhandler_invoke(const char *name, int how) { (void)name; (void)how; }
#endif

// ACTUAL_SHIM_SOURCES

static void setup(void)
{
#ifdef EDITED
    assert(reg_init(0x1000000) == 0);   /* E-NMX-REGTABLE: the table covers 64 GiB, every block here */
    assert(pool_init(0x1000000) == 0);   /* E-NMX-BUDDY: a pool slot for every 2 MiB of it */
#else
    static lck_spin_t lock;
    pg_lock = &lock;
    reg_table = t_malloc(sizeof(*reg_table) * REG_BUCKETS, M_ZERO);
#endif
}

#ifdef EDITED
#define REFUSED(n) assert(nmx_stale_class[0] == (n))
/* E-NMX-BUDDY: free pool pages are the pages of the free blocks of every order */
static size_t pool_free_pages(void)
{
    size_t n = 0;
    for (unsigned k = 0; k < POOL_ORDERS; k++)
        n += (size_t)pool_free_blocks[k] << k;
    return n;
}
#define FREE_PAGES() pool_free_pages()
#else
#define REFUSED(n) (void)0
#define FREE_PAGES() free_count
#endif

/* a block above two pages is a run: freed once, it goes back to xnu whole */
static void run_free(void)
{
    void *p = kmem_malloc(3 * PAGE_SIZE, 0);
    assert(p != NULL && pages_live == 3);
    kmem_free(p, 3 * PAGE_SIZE);
    assert(pages_live == 0 && blocks_freed == 1);
    REFUSED(0);
}

/* one page with no address limit is a chunk page: it returns to the pool */
static void chunk_free(void)
{
    void *p = kmem_malloc(PAGE_SIZE, 0);
    assert(p != NULL && pages_live == 1 && FREE_PAGES() == CHUNK_PAGES - 1);
    kmem_free(p, PAGE_SIZE);
    assert(pages_live == 0 && FREE_PAGES() == CHUNK_PAGES && blocks_freed == 0);
    REFUSED(0);
}

/* the same block freed twice: its address has no translation left */
static void double_free(void)
{
    void *p = kmem_malloc(3 * PAGE_SIZE, 0);
    void *q = kmem_malloc(3 * PAGE_SIZE, 0);
    kmem_free(p, 3 * PAGE_SIZE);
    kmem_free(p, 3 * PAGE_SIZE);
    assert(pages_live == 3 && blocks_freed == 1);
    REFUSED(1);
#ifdef EDITED
    assert(nmx_stale_class[1] == (uint64_t)(uintptr_t)p && nmx_stale_class[2] == 3 * PAGE_SIZE);
#endif
    kmem_free(q, 3 * PAGE_SIZE);
    assert(pages_live == 0 && blocks_freed == 2);
}

/* an address the pool never allocated (its page is somebody else's) */
static void foreign_free(void)
{
    static char other[3 * 4096];
    foreign_va = round_page(other);
    foreign_pa = 0x7da5fb000ULL;
    kmem_free((void *)foreign_va, 2 * PAGE_SIZE);
    assert(pages_live == 0 && blocks_freed == 0);
    REFUSED(1);
}

/* more pages than the block has from that address */
static void overlong_free(void)
{
    void *p = kmem_malloc(3 * PAGE_SIZE, 0);
    kmem_free(p, 4 * PAGE_SIZE);
    assert(blocks_freed == 0 && pages_live == 3);
    REFUSED(1);
    kmem_free(p, 3 * PAGE_SIZE);
    assert(blocks_freed == 1 && pages_live == 0);
}

/* #702: the flip's pattern, the new CRTC state (a kmemdup of 5560 bytes) made before the old one goes: a hundred
 * flips take two runs from xnu and return none; the pristine pool makes and frees one per flip */
static void flip_cycle(void)
{
    void *prev = kmem_malloc(5560, 0);
    for (int i = 0; i < 100; i++) {
        void *next = kmem_malloc(5560, 0);
        assert(next != NULL && next != prev);
        kmem_free(prev, 5560);
        prev = next;
    }
    assert(pages_live == 2);
#ifdef EDITED
    assert(nblocks == 2 && blocks_freed == 0 && nmx_run_cache_stats[0] == 99 && nmx_run_cache_stats[1] == 2);
#else
    assert(nblocks == 101 && blocks_freed == 100);
#endif
    kmem_free(prev, 5560);
    assert(pages_live == 0);
}

#ifdef EDITED
/* at most NMX_RUN_CACHE_MAX runs are kept; the rest go back, and the kept ones go at unload */
static void run_bound(void)
{
    void *p[20];
    for (int i = 0; i < 20; i++)
        p[i] = kmem_malloc(2 * PAGE_SIZE, 0);
    for (int i = 0; i < 20; i++)
        kmem_free(p[i], 2 * PAGE_SIZE);
    assert(pages_live == 0 && blocks_freed == 4 && run_cache_n == NMX_RUN_CACHE_MAX && nmx_run_cache_stats[2] == 4);
    for (int i = 0; i < 20; i++)
        p[i] = kmem_malloc(2 * PAGE_SIZE, 0);
    assert(nblocks == 24 && nmx_run_cache_stats[0] == 16 && run_cache_n == 0);
    for (int i = 0; i < 20; i++)
        kmem_free(p[i], 2 * PAGE_SIZE);
    run_cache_drain();
    assert(run_cache_n == 0 && run_cache == NULL && blocks_freed == 24 && pages_live == 0);
}

/* a run with an address limit, an alignment above a page or a boundary is placed for its caller: never kept */
static void run_placed(void)
{
    void *a = kmem_alloc_contig(2 * PAGE_SIZE, 0, 0, 0xffffffffULL, PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
    void *b = kmem_alloc_contig(2 * PAGE_SIZE, 0, 0, ~(vm_paddr_t)0, 2 * PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
    void *c = kmem_alloc_contig(2 * PAGE_SIZE, 0, 0, ~(vm_paddr_t)0, PAGE_SIZE, 1ULL << 20, VM_MEMATTR_DEFAULT);
    kmem_free(a, 2 * PAGE_SIZE);
    kmem_free(b, 2 * PAGE_SIZE);
    kmem_free(c, 2 * PAGE_SIZE);
    assert(blocks_freed == 3 && run_cache_n == 0 && pages_live == 0);
}

/* a kept run comes back zeroed when asked (kzalloc), wired once */
static void run_reuse(void)
{
    unsigned char *p = kmem_malloc(2 * PAGE_SIZE, 0);
    memset(p, 0xab, 2 * PAGE_SIZE);
    kmem_free(p, 2 * PAGE_SIZE);
    unsigned char *q = kmem_malloc(2 * PAGE_SIZE, M_ZERO);
    assert(q == p && pages_live == 2 && nblocks == 1);
    for (size_t i = 0; i < 2 * PAGE_SIZE; i++)
        assert(q[i] == 0);
    struct vm_page *m = nmx_phys_to_page(nmx_xnu_kva_to_phys(q));
    assert(m != NULL && m->ref_count == 1 && m[1].ref_count == 1 && ((struct backing *)m->nmx_alloc)->live == 2);
    kmem_free(q, 2 * PAGE_SIZE);
    assert(pages_live == 0 && run_cache_n == 1 && blocks_freed == 0);
    REFUSED(0);
}
#endif

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        { "run-free", run_free }, { "chunk-free", chunk_free }, { "double-free", double_free },
        { "foreign-free", foreign_free }, { "overlong-free", overlong_free }, { "flip-cycle", flip_cycle },
#ifdef EDITED
        { "run-bound", run_bound }, { "run-placed", run_placed }, { "run-reuse", run_reuse },
#endif
    };
    assert(argc == 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (strcmp(argv[1], cases[i].name) != 0)
            continue;
        setup();
        cases[i].fn();
        assert(!locked && irq_on);
        printf("kmem free %s PASS\n", argv[1]);
        return 0;
    }
    return 2;
}
