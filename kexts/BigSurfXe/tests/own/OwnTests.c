// SPDX-License-Identifier: MIT
/*
 * #676 ownership instruments with the actual sources: nmx_page.c's registry, allocation, user pins and the E-NMX-OWN
 * block (fork edits applied; tools/tests/test_xe_own.py pastes them in at ACTUAL_SHIM_SOURCES), linked with
 * glue/xe/bsxe_own.c compiled against tests/own/stubs. xe_vm_populate_pgtable is pasted twice at ACTUAL_POPULATE,
 * edited and pristine. xnu's side is a table of wired blocks with made-up physical runs and a user range whose
 * pages are not the pool's.
 * Usage: test <case>
 */
#include "own_xe_env.h"
#include "../../stall_double.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>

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
#define M_NOWAIT 0x1
#define M_WAITOK 0x2
#define M_ZERO 0x100
#define M_NMXPAGE 0
#define FALSE 0
#define bzero(p, n) memset((p), 0, (n))

typedef unsigned int u_int;
typedef unsigned long u_long;
typedef uint64_t vm_paddr_t;
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef int vm_memattr_t;
typedef int boolean_t;
typedef struct { pthread_mutex_t mu; } lck_spin_t;

struct pin_ref;
struct vm_page {
    vm_paddr_t phys_addr;
    void *nmx_kva, *nmx_alloc, *object;
    struct pin_ref *nmx_pins;
    u_int ref_count, flags, oflags;
    struct { int pat_mode; } md;
    struct { struct { struct { void *sle_next; } ss; } s; } plinks;
    volatile u_int nmx_gpu_refs, nmx_ggtt_refs, nmx_ext_refs, nmx_own_flags;
    u_int nmx_unmap_seq[2];
};
typedef struct vm_page *vm_page_t;

/* xnu spin locks, each a mutex. The registry's rules are asserted per thread: interrupts are off while a lock is
 * held, a thread holds at most one stripe lock, and pg_lock (the pool lock) is the only lock taken inside one. */
static __thread int irq_on = 1, held_stripe, held_pool;
static lck_spin_t *pg_lock;   /* nmx_page.c's own (a second tentative definition), to tell the pool lock apart */
boolean_t ml_set_interrupts_enabled(boolean_t enable) { int was = irq_on; irq_on = enable; return was; }
static void lck_spin_lock(lck_spin_t *l)
{
    assert(!irq_on && !held_pool);
    if (l != pg_lock)
        assert(!held_stripe);
    pthread_mutex_lock(&l->mu);
    *(l == pg_lock ? &held_pool : &held_stripe) = 1;
}
static void lck_spin_unlock(lck_spin_t *l)
{
    int *held = l == pg_lock ? &held_pool : &held_stripe;
    assert(*held);
    *held = 0;
    pthread_mutex_unlock(&l->mu);
}
static void *nmx_lck_grp;
#define LCK_ATTR_NULL NULL
static lck_spin_t *lck_spin_alloc_init(void *grp, void *attr)
{
    (void)grp; (void)attr;
    lck_spin_t *l = calloc(1, sizeof(*l));
    pthread_mutex_init(&l->mu, NULL);
    return l;
}

static int fail_nowait;
static void *t_malloc(size_t n, int flags)
{
    if ((flags & M_NOWAIT) && fail_nowait)
        return NULL;
    void *p = (malloc)(n);
    assert(p != NULL);
    if (flags & M_ZERO)
        memset(p, 0, n);
    return p;
}
#define malloc(n, t, f) t_malloc(n, f)
#define free(p, t) (free)(p)

/* xnu: wired blocks, each with a made-up physical run in its own 16 MiB window. E-NMX-BUDDY: a block can instead
 * take the window xnu_next_pa and the page order xnu_next_perm (page i of the block is physical page
 * xnu_next_perm[i] of the window), as a plain chunk of fragmented memory is; xnu_refuse_contig refuses contiguous
 * requests, as xnu does when no free run is left; xnu_plain_perm, when set, is the order of every plain block that
 * xnu_next_perm does not give. Every request is counted, contiguous ones also apart. */
#define USER_PA 0x7f0100000ULL
#define USER_KVA 0x7f0100000000ULL
#define WINDOW_PA(n) (0x140000000ULL + (uint64_t)(n) * 0x1000000ULL)
enum { BLOCKS = 192 };   /* the release cases need more than POOL_RELEASE whole chunks */
static struct block { void *kva; size_t size; uint64_t pa; int live; const uint16_t *perm; } blocks[BLOCKS];
static int nblocks;
static int xnu_requests, xnu_contig_requests, xnu_refuse_contig;
static uint64_t xnu_next_pa;
static const uint16_t *xnu_next_perm, *xnu_plain_perm;

static void *nmx_xnu_mem_alloc(size_t size, int contiguous, uint64_t max_phys, size_t align, void **handle)
{
    (void)max_phys; (void)align;
    xnu_requests++;
    xnu_contig_requests += contiguous != 0;
    if (contiguous && xnu_refuse_contig)
        return NULL;
    assert(nblocks < BLOCKS);
    struct block *b = &blocks[nblocks];
    b->kva = aligned_alloc(PAGE_SIZE, size);
    b->size = size;
    b->pa = xnu_next_pa != 0 ? xnu_next_pa : WINDOW_PA(nblocks);
    b->perm = xnu_next_perm != NULL ? xnu_next_perm : contiguous ? NULL : xnu_plain_perm;
    b->live = 1;
    xnu_next_pa = 0;
    xnu_next_perm = NULL;
    nblocks++;
    *handle = b;
    return b->kva;
}

static int xnu_frees;
static void nmx_xnu_mem_free(void *handle)
{
    struct block *b = handle;
    assert(b >= blocks && b < blocks + BLOCKS && b->live);
    b->live = 0;
    xnu_frees++;
}

static uint64_t nmx_xnu_kva_to_phys(const void *va)
{
    uintptr_t a = (uintptr_t)va;
    if (a >= USER_KVA && a < USER_KVA + PAGE_SIZE)
        return USER_PA + (a - USER_KVA);
    for (int i = 0; i < nblocks; i++)
        if (blocks[i].live && a >= (uintptr_t)blocks[i].kva && a < (uintptr_t)blocks[i].kva + blocks[i].size) {
            uintptr_t off = a - (uintptr_t)blocks[i].kva;
            if (blocks[i].perm != NULL)
                return blocks[i].pa + (uint64_t)blocks[i].perm[off >> PAGE_SHIFT] * PAGE_SIZE + (off & PAGE_MASK);
            return blocks[i].pa + off;
        }
    return 0;
}

/* a process's pages: physical addresses outside every block */
static int user_wired, user_unwired;   /* updated atomically: case_threads wires from two threads */
static uint64_t user_alias_pa;
static int nmx_xnu_user_wire(void *mm, uint64_t uaddr, size_t npages, int write, uint64_t *phys, void **handle)
{
    (void)mm; (void)write;
    for (size_t i = 0; i < npages; i++)
        phys[i] = (user_alias_pa != 0 ? user_alias_pa : USER_PA + uaddr) + i * PAGE_SIZE;
    __atomic_fetch_add(&user_wired, 1, __ATOMIC_RELAXED);
    *handle = &user_wired;
    return 0;
}
static void nmx_xnu_user_unwire(void *handle) { assert(handle == &user_wired); __atomic_fetch_add(&user_unwired, 1, __ATOMIC_RELAXED); }

/* boot argument bigsurf-xe-own: 1 in every case that exercises the checks, 0 in case_default_off */
static int own_arg = 1;
int bsxe_own_requested(void) { return own_arg; }
static int iommu_on;
static int nmx_xnu_iommu_active(void) { return iommu_on; }
static int cache_flushes;
void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva) { (void)sva; (void)eva; cache_flushes++; }
/* E-NMX-OWN-NT: the non-temporal fill, counted in qwords; E-BO-WAIT-POOL: the pool-grow span */
static size_t nt_qwords;
void nmx_page_fill_nt(uint64_t *p, uint64_t v, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = v;
    nt_qwords += n;
}
static int pool_grows;
unsigned long long bsxe_wt_now(void) { return 0; }
void bsxe_wt_pool_grow(unsigned long long t0) { (void)t0; pool_grows++; }
vm_page_t nmx_phys_to_page(vm_paddr_t pa);

void vm_page_unwire(vm_page_t m, uint8_t queue);
/* E-NMX-BUDDY: the pool's refill worker is never started; the cases run its pass, pool_refill, themselves */
#include "../../pool_thread_double.h"
/* E-NMX-BUDDY release: xnu's free page count (sysctl vm.page_free_count) as the tick reads it, and the vm_lowmem
 * handlers (LinuxKPI's shrinkers), counted */
static uint64_t xnu_free_pages = 4000000;
uint64_t nmx_free_pages(void) { return xnu_free_pages; }
static int lowmem_calls;
void nmx_eventhandler_invoke(const char *name, int how)
{
    assert(strcmp(name, "vm_lowmem") == 0 && how == 0);
    lowmem_calls++;
}

// ACTUAL_SHIM_SOURCES

/* LinuxKPI's alloc_pages (override/src/linux_page.c, edits applied), as TTM's pool reaches the page allocator */
typedef unsigned int gfp_t;   /* GFP_KERNEL is own_xe_env.h's 0 */
#define __GFP_NORETRY (1U << 25)
#define GFP_DMA32 (1U << 24)
#define BUS_SPACE_MAXADDR_32BIT 0xffffffffULL
#define page vm_page
// ACTUAL_LINUX_ALLOC_PAGES
#undef page

#include "bsxe_own_core.h"

/* ---- xe's side: one device, GT0 with its CT up, GT1 with it down ---- */
struct work_struct *own_test_queued;
void (*own_after_read)(const volatile void *);
static struct xe_device dev = { .gt_count = 2, .gt = { [0] = { .uc.guc.ct.enabled = 1 } } };
struct xe_device *bsxe_xe_device(void) { return &dev; }

void bsxe_own_tlb_acked(void);
u64 bsxe_own_encode(u64 addr, int table);
void bsxe_pt_shadow_new(struct xe_vm *vm, struct xe_pt *pt);
void bsxe_pt_shadow_free(struct xe_pt *pt);
u64 bsxe_pt_write(struct xe_pt *pt, unsigned int idx, u64 val, struct xe_pt *old_child);
void bsxe_pt_inherit(struct xe_pt *child, const struct xe_pt *parent);
void bsxe_pt_retire(struct xe_pt *pt, int closed);
u64 bsxe_ggtt_write(struct xe_ggtt *ggtt, u64 addr, u64 pte);

/* bind jobs: what xe_vm_populate_pgtable is given */
struct xe_tile { int unused; };
struct iosys_map { void *vaddr; };
struct xe_migrate_pt_update { int unused; };
struct xe_pt_entry { struct xe_pt *pt; u64 pte; };
struct xe_vm_pgtable_update { struct xe_bo *pt_bo; u32 ofs; u32 qwords; struct xe_pt *pt; struct xe_pt_entry *pt_entries; u32 flags; };
#define tile_to_xe(t) ((void)(t), &dev)
#define xe_map_wr(xe, map, off, type, val) ((void)(xe), *(type *)((char *)(map)->vaddr + (off)) = (val))
// ACTUAL_POPULATE

#define PRESENT 1ULL
#define PS (1ULL << 7)
#define DM (1ULL << 11)
#define GGTT_DM (1ULL << 1)
#define FOREIGN_PA 0x7f0004000ULL
/* the registry's table covers 64 GiB of physical space here (nmx_page_init: hw.memsize + 4 GiB on the device) */
#define TABLE_BOUND 0x1000000ULL
#define TABLE_PA 0x100000000ULL    /* a page in the table no block covers */
#define ABOVE_PA 0x2000000000ULL   /* a page above the table, as a BAR page is */
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static struct xe_bo pt_bo = { .xe = &dev, .addr = 0x150000000ULL };
static struct xe_vm client_vm = { .flags = 0 };

static struct xe_pt *new_pt(unsigned int level)
{
    struct xe_pt *pt = calloc(1, sizeof(*pt));
    pt->bo = &pt_bo;
    pt->level = level;
    bsxe_pt_shadow_new(&client_vm, pt);
    CHECK(pt->bsxe_shadow != NULL);
    return pt;
}

static vm_page_t pool_page(void)
{
    vm_page_t m = vm_page_alloc_noobj(VM_ALLOC_WIRED);
    CHECK(m != NULL && nmx_own_kind(m->phys_addr) == 1);
    return m;
}

static int stat(int i) { return (int)nmx_own_stats[i]; }
static int quiet(void)
{
    return stat(NMX_OWN_FOREIGN) == 0 && stat(NMX_OWN_MAPPED) == 0 && stat(NMX_OWN_EARLY) == 0 &&
        stat(NMX_OWN_POISON) == 0 && stat(NMX_OWN_UNDERFLOW) == 0 && stat(NMX_OWN_LEAKED_NOW) == 0;
}

/* the drain work the acknowledgement queued, as the system work queue runs it */
static void run_work(void)
{
    struct work_struct *w = own_test_queued;
    CHECK(w != NULL && w->pending);
    own_test_queued = NULL;
    w->pending = 0;
    w->fn(w);
}

static void tlb_issue(void) { dev.gt[0].tlb_invalidation.seqno++; }
static void tlb_ack(void) { dev.gt[0].tlb_invalidation.seqno_recv = dev.gt[0].tlb_invalidation.seqno - 1; bsxe_own_tlb_acked(); }

/* bind, unbind with its invalidation acknowledged, free: nothing counted */
static void case_bind_unbind(void)
{
    vm_page_t m = pool_page();
    struct xe_pt *pt = new_pt(0);
    u64 v = m->phys_addr | PRESENT | 0x40;
    CHECK(bsxe_pt_write(pt, 3, v, NULL) == v && m->nmx_gpu_refs == 1);
    CHECK(bsxe_pt_write(pt, 3, v, NULL) == v && m->nmx_gpu_refs == 1);   /* rewritten unchanged */
    CHECK(bsxe_pt_write(pt, 3, 0, NULL) == 0 && m->nmx_gpu_refs == 0);
    tlb_issue();
    tlb_ack();
    vm_page_free(m);
    CHECK(m->nmx_own_flags == (NMX_OWN_POOLED | NMX_OWN_POISONED) && nmx_own_kind(m->phys_addr) == -2);
    CHECK(own_test_queued == NULL && quiet());
    /* the freed page comes back from the pool with its pattern intact */
    CHECK(pool_page() == m && quiet());
    bsxe_pt_retire(pt, 0);
    bsxe_pt_shadow_free(pt);
}

/* entries naming no record, a freed pool page, an unpinned record, device memory: each goes to the quarantine page */
static void case_foreign(void)
{
    struct xe_pt *pt = new_pt(0);
    u64 v = bsxe_pt_write(pt, 0, FOREIGN_PA | PRESENT | 0x40, NULL);
    CHECK((v & ~BSXE_OWN_ADDR) == (PRESENT | 0x40) && (v & BSXE_OWN_ADDR) != FOREIGN_PA);
    CHECK(nmx_own_kind(v & BSXE_OWN_ADDR) == 1 && pt->bsxe_shadow[0] == 0);
    CHECK(stat(NMX_OWN_FOREIGN) == 1 && nmx_own_stats[NMX_OWN_FOREIGN_PA] == FOREIGN_PA);
    CHECK(nmx_own_stats[NMX_OWN_FOREIGN_WHAT] == (1u << 8 | BSXE_OWN_PPGTT));

    vm_page_t d = pool_page(), m = pool_page();
    vm_page_free(m);
    CHECK((bsxe_pt_write(pt, 1, m->phys_addr | PRESENT, NULL) & BSXE_OWN_ADDR) != m->phys_addr);
    CHECK(stat(NMX_OWN_FOREIGN) == 2 && m->nmx_gpu_refs == 0);

    vm_page_t r = nmx_phys_to_page(0x7f0200000ULL);   /* virt_to_page of memory nobody pinned */
    CHECK(r != NULL && nmx_own_kind(r->phys_addr) == -3);
    CHECK((bsxe_pt_write(pt, 2, r->phys_addr | PRESENT, NULL) & BSXE_OWN_ADDR) != r->phys_addr);

    CHECK(bsxe_pt_write(pt, 4, d->phys_addr | PRESENT | DM, NULL) == ((v & BSXE_OWN_ADDR) | PRESENT));
    CHECK(stat(NMX_OWN_FOREIGN) == 4 && d->nmx_gpu_refs == 0);

    /* a 2 MiB leaf over a run whose last page is not the driver's is dropped */
    struct xe_pt *pd = new_pt(1);
    vm_page_t run = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 512, 0, BUS_SPACE_MAXADDR, 2 << 20, 0, 6);
    CHECK(run != NULL && (run->phys_addr & ((2 << 20) - 1)) == 0);
    run[511].nmx_own_flags = NMX_OWN_LEAKED;
    CHECK(bsxe_pt_write(pd, 0, run->phys_addr | PRESENT | PS, NULL) == 0 && run[0].nmx_gpu_refs == 0);
    CHECK(stat(NMX_OWN_FOREIGN) == 5);
    run[511].nmx_own_flags = 0;
    CHECK(bsxe_pt_write(pd, 0, run->phys_addr | PRESENT | PS, NULL) == (run->phys_addr | PRESENT | PS));
    CHECK(run[0].nmx_gpu_refs == 1 && run[511].nmx_gpu_refs == 1);

    /* the migrate VM's own entries are checked where they are encoded */
    CHECK(bsxe_own_encode(FOREIGN_PA + PAGE_SIZE, 1) != FOREIGN_PA + PAGE_SIZE && stat(NMX_OWN_FOREIGN) == 6);
    CHECK(nmx_own_stats[NMX_OWN_FOREIGN_PA] == FOREIGN_PA);   /* the first one is kept */
    CHECK(bsxe_own_encode(d->phys_addr, 0) == d->phys_addr && stat(NMX_OWN_FOREIGN) == 6);
}

/* a pool page and a user page released while a PPGTT entry names them are held until it goes and that is acknowledged */
static void case_leave_mapped(void)
{
    struct xe_pt *pt = new_pt(0);
    vm_page_t m = pool_page();
    tlb_ack();
    bsxe_pt_write(pt, 0, m->phys_addr | PRESENT, NULL);
    vm_page_free(m);
    CHECK(stat(NMX_OWN_MAPPED) == 1 && nmx_own_stats[NMX_OWN_MAPPED_PA] == m->phys_addr);
    CHECK(nmx_own_stats[NMX_OWN_MAPPED_WHAT] == (1ULL << 32 | 1));
    CHECK(stat(NMX_OWN_HELD_NOW) == 1 && stat(NMX_OWN_LEAKED_NOW) == 0 && nmx_own_kind(m->phys_addr) == -2);
    CHECK(own_test_queued == NULL && pool_page() != m);
    bsxe_pt_write(pt, 0, 0, NULL);   /* the unbind: its last entry goes, the hold is offered to the drain */
    tlb_issue();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 1 && pool_page() != m);   /* the invalidation is not acknowledged yet */
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && m->nmx_own_flags == (NMX_OWN_POOLED | NMX_OWN_POISONED) && pool_page() == m);

    vm_page_t up[2];
    CHECK(nmx_user_pages_pin(NULL, 0, 2, 1, up) == 2 && nmx_own_kind(up[0]->phys_addr) == 3);
    bsxe_pt_write(pt, 1, up[0]->phys_addr | PRESENT, NULL);
    uint64_t up_pa = up[0]->phys_addr, other_pa = up[1]->phys_addr;
    vm_page_unwire_noq(up[1]);
    CHECK(nmx_own_kind(other_pa) == -1);
    vm_page_unwire_noq(up[0]);   /* the last pin goes while the entry names the page */
    CHECK(stat(NMX_OWN_MAPPED) == 2 && user_unwired == 0 && stat(NMX_OWN_HELD_NOW) == 1);
    bsxe_pt_write(pt, 1, 0, NULL);
    run_work();
    tlb_issue();
    tlb_ack();
    run_work();
    CHECK(user_unwired == 1 && stat(NMX_OWN_HELD_NOW) == 0 && stat(NMX_OWN_LEAKED_NOW) == 0);
    CHECK(nmx_own_kind(up_pa) == -1);
    CHECK(stat(NMX_OWN_FOREIGN) == 0 && stat(NMX_OWN_GGTT_LEAVE) == 0);
}

/*
 * 6.14's order for a GGTT-bound BO: ttm_bo_release frees the pages (ttm_bo.c:311) before xe_ttm_bo_destroy removes the
 * node (xe_bo.c:1218). TTM frees rather than pools such a page; it is held until the node's entries are cleared and
 * counts page-leave-ggtt. A page a PPGTT entry names as well counts page-leave-mapped.
 */
static void case_leave_ggtt(void)
{
    vm_page_t s = pool_page(), m = pool_page();
    struct xe_bo sbo = { .xe = &dev, .addr = s->phys_addr };
    struct xe_ggtt ggtt = { .scratch = &sbo };
    u64 scratch = s->phys_addr | PRESENT;
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, m->phys_addr | PRESENT) == (m->phys_addr | PRESENT));
    CHECK(m->nmx_gpu_refs == 1 && m->nmx_ggtt_refs == 1);
    CHECK(nmx_own_ttm_give(m, 1) == 1);
    vm_page_free(m);
    CHECK(stat(NMX_OWN_GGTT_LEAVE) == 1 && stat(NMX_OWN_HELD_NOW) == 1 && quiet());
    CHECK(nmx_own_kind(m->phys_addr) == -2 && own_test_queued == NULL && pool_page() != m);
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, scratch) == scratch && m->nmx_gpu_refs == 0 && m->nmx_ggtt_refs == 0);
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && pool_page() == m && nmx_own_ttm_give(m, 1) == 0 && quiet());

    struct xe_pt *pt = new_pt(0);
    bsxe_ggtt_write(&ggtt, 0x3000, m->phys_addr | PRESENT);
    bsxe_pt_write(pt, 0, m->phys_addr | PRESENT, NULL);
    vm_page_free(m);
    CHECK(stat(NMX_OWN_MAPPED) == 1 && nmx_own_stats[NMX_OWN_MAPPED_WHAT] == (1ULL << 32 | 2));
    CHECK(stat(NMX_OWN_GGTT_LEAVE) == 1 && stat(NMX_OWN_HELD_NOW) == 1);
}

/* pages whose last unmapping is not yet covered by an acknowledged invalidation wait for it */
static void case_leave_before_tlb(void)
{
    struct xe_pt *pt = new_pt(0);
    vm_page_t m = pool_page(), up[1];
    CHECK(nmx_user_pages_pin(NULL, 0x10000, 1, 1, up) == 1);
    bsxe_pt_write(pt, 0, m->phys_addr | PRESENT, NULL);
    bsxe_pt_write(pt, 1, up[0]->phys_addr | PRESENT, NULL);
    tlb_ack();   /* everything sent so far is acknowledged */
    bsxe_pt_write(pt, 0, 0, NULL);
    bsxe_pt_write(pt, 1, 0, NULL);
    tlb_issue();   /* the invalidation covering the unmapping, not yet acknowledged */
    vm_page_free(m);
    vm_page_unwire_noq(up[0]);
    CHECK(stat(NMX_OWN_EARLY) == 2 && nmx_own_stats[NMX_OWN_EARLY_PA] == m->phys_addr);
    CHECK(stat(NMX_OWN_HELD_NOW) == 2 && nmx_own_kind(m->phys_addr) == -2 && user_unwired == 0);
    CHECK(own_test_queued == NULL && pool_page() != m);
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && user_unwired == 1);
    CHECK(m->nmx_own_flags == (NMX_OWN_POOLED | NMX_OWN_POISONED) && pool_page() == m);
    CHECK(stat(NMX_OWN_MAPPED) == 0 && stat(NMX_OWN_FOREIGN) == 0 && stat(NMX_OWN_LEAKED_NOW) == 0);

    /* no memory for the hold: the page is leaked rather than freed early */
    bsxe_pt_write(pt, 2, m->phys_addr | PRESENT, NULL);
    bsxe_pt_write(pt, 2, 0, NULL);
    tlb_issue();
    fail_nowait = 1;
    vm_page_free(m);
    CHECK(stat(NMX_OWN_LEAKED_NOW) == 1 && (m->nmx_own_flags & NMX_OWN_LEAKED));
}

/* a page table's entries go with it: when it is freed, on the invalidation that covered its unlinking */
static void case_table_retire(void)
{
    struct xe_pt *pd = new_pt(1), *child = new_pt(0);
    vm_page_t table = pool_page(), m = pool_page();
    bsxe_pt_write(pd, 5, table->phys_addr | PRESENT, NULL);
    bsxe_pt_write(child, 0, m->phys_addr | PRESENT, NULL);
    CHECK(table->nmx_gpu_refs == 1 && m->nmx_gpu_refs == 1);
    tlb_ack();
    bsxe_pt_write(pd, 5, 0, child);   /* the unbind's directory clear names the table it unlinks */
    CHECK(child->bsxe_seq_set && child->bsxe_seq[0] == (u32)dev.gt[0].tlb_invalidation.seqno && child->bsxe_seq[1] == 0);
    tlb_issue();
    struct xe_pt *grand = new_pt(0);
    bsxe_pt_inherit(grand, child);
    CHECK(grand->bsxe_seq_set && grand->bsxe_seq[0] == child->bsxe_seq[0]);
    bsxe_pt_retire(child, 0);
    CHECK(m->nmx_gpu_refs == 0 && child->bsxe_shadow[0] == 0);
    vm_page_free(m);
    vm_page_free(table);
    CHECK(stat(NMX_OWN_EARLY) == 2 && stat(NMX_OWN_HELD_NOW) == 2);
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && stat(NMX_OWN_FOREIGN) == 0 && stat(NMX_OWN_MAPPED) == 0);
    CHECK(stat(NMX_OWN_LEAKED_NOW) == 0 && stat(NMX_OWN_UNDERFLOW) == 0);
}

/* a VM closing: its entries go without an invalidation (6.14), which is counted when the page leaves */
static void case_vm_closed(void)
{
    struct xe_pt *pt = new_pt(0);
    vm_page_t m = pool_page();
    tlb_ack();
    bsxe_pt_write(pt, 0, m->phys_addr | PRESENT, NULL);
    bsxe_pt_retire(pt, 1);
    CHECK(m->nmx_gpu_refs == 0 && (m->nmx_own_flags & NMX_OWN_CLOSED));
    vm_page_free(m);
    CHECK(stat(NMX_OWN_CLOSED_LEAVE) == 1 && nmx_own_stats[NMX_OWN_CLOSED_PA] == m->phys_addr);
    CHECK(m->nmx_own_flags == (NMX_OWN_POOLED | NMX_OWN_POISONED) && stat(NMX_OWN_HELD_NOW) == 0 && quiet());
}

/* a write into a page on the free list: found when the page is handed out again, which it then is not */
static void case_pool_poison(void)
{
    vm_page_t m = pool_page();
    int flushes = cache_flushes;
    size_t qwords = nt_qwords;
    vm_page_free(m);
    /* the budget of a freed pool page (#880): one page of non-temporal stores, no clflush pass */
    CHECK(cache_flushes == flushes && nt_qwords == qwords + PAGE_SIZE / sizeof(uint64_t));
    CHECK(pool_grows >= 1);   /* the page came from a chunk xnu gave, timed once per chunk */
    ((uint8_t *)m->nmx_kva)[0x88] = 0x5a;
    vm_page_t n = pool_page();
    CHECK(n != m && stat(NMX_OWN_POISON) == 1 && stat(NMX_OWN_LEAKED_NOW) == 1);
    CHECK(nmx_own_stats[NMX_OWN_POISON_PFN] == m->phys_addr >> PAGE_SHIFT && nmx_own_stats[NMX_OWN_POISON_OFF] == 0x80);
    CHECK(((uint8_t *)&nmx_own_stats[NMX_OWN_POISON_B0])[8] == 0x5a && nmx_own_kind(m->phys_addr) == -2);
}

/* the GGTT: scratch entries are not looked up; a foreign entry goes to the quarantine page */
static void case_ggtt(void)
{
    vm_page_t s = pool_page(), m = pool_page();
    struct xe_bo sbo = { .xe = &dev, .addr = s->phys_addr };
    struct xe_ggtt ggtt = { .scratch = &sbo };
    u64 scratch = s->phys_addr | PRESENT;
    for (u64 a = 0; a < (1u << 20); a += XE_PAGE_SIZE)
        CHECK(bsxe_ggtt_write(&ggtt, a, scratch) == scratch);
    CHECK(s->nmx_gpu_refs == 0 && quiet());
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, m->phys_addr | PRESENT) == (m->phys_addr | PRESENT) && m->nmx_gpu_refs == 1);
    u64 v = bsxe_ggtt_write(&ggtt, 0x4000, FOREIGN_PA | PRESENT);
    CHECK((v & BSXE_OWN_ADDR) != FOREIGN_PA && nmx_own_stats[NMX_OWN_FOREIGN_WHAT] == (1u << 8 | BSXE_OWN_GGTT));
    CHECK(bsxe_ggtt_write(&ggtt, 0x5000, m->phys_addr | PRESENT | GGTT_DM) != (m->phys_addr | PRESENT | GGTT_DM));
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, scratch) == scratch && m->nmx_gpu_refs == 0 && stat(NMX_OWN_FOREIGN) == 2);
}

/* scanout and KMS pages of another owner: the driver's while pinned for the GPU */
static void case_ext(void)
{
    struct xe_pt *pt = new_pt(0);
    nmx_own_ext(0x7f0300000ULL, 2 * PAGE_SIZE, 1);
    CHECK(nmx_own_kind(0x7f0301000ULL) == 4);
    bsxe_pt_write(pt, 0, 0x7f0301000ULL | PRESENT, NULL);
    nmx_own_ext(0x7f0300000ULL, 2 * PAGE_SIZE, 0);
    CHECK(stat(NMX_OWN_MAPPED) == 1 && nmx_own_stats[NMX_OWN_MAPPED_WHAT] == (4ULL << 32 | 1));
    CHECK(nmx_own_kind(0x7f0300000ULL) == -1 && stat(NMX_OWN_FOREIGN) == 0);

    /* an imported framebuffer: its dma-buf goes before its BO's GGTT node (xe_bo.c:1211-1218) */
    vm_page_t s = pool_page();
    struct xe_bo sbo = { .xe = &dev, .addr = s->phys_addr };
    struct xe_ggtt ggtt = { .scratch = &sbo };
    nmx_own_ext(0x7f0310000ULL, PAGE_SIZE, 1);
    bsxe_ggtt_write(&ggtt, 0x3000, 0x7f0310000ULL | PRESENT);
    nmx_own_ext(0x7f0310000ULL, PAGE_SIZE, 0);
    CHECK(stat(NMX_OWN_MAPPED) == 1 && stat(NMX_OWN_GGTT_LEAVE) == 1);
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, s->phys_addr | PRESENT) == (s->phys_addr | PRESENT));
    CHECK(stat(NMX_OWN_UNDERFLOW) == 0 && stat(NMX_OWN_FOREIGN) == 0);
    CHECK(nmx_own_kind(0x7f0310000ULL) == -1);

    /* WindowServer's surface: its VM binds it as a userptr while a framebuffer shows it. The framebuffer goes first
     * (a flip or mode switch); the pin still wires the page, so nothing leaves until the pin itself goes. */
    vm_page_t up[1];
    CHECK(nmx_user_pages_pin(NULL, 0x20000, 1, 1, up) == 1);
    nmx_own_ext(up[0]->phys_addr, PAGE_SIZE, 1);
    bsxe_pt_write(pt, 2, up[0]->phys_addr | PRESENT, NULL);
    nmx_own_ext(up[0]->phys_addr, PAGE_SIZE, 0);
    CHECK(stat(NMX_OWN_MAPPED) == 1 && stat(NMX_OWN_GGTT_LEAVE) == 1 && nmx_own_kind(up[0]->phys_addr) == 3);
    vm_page_unwire_noq(up[0]);   /* the pin goes while the entry names the page: held */
    CHECK(stat(NMX_OWN_MAPPED) == 2 && stat(NMX_OWN_HELD_NOW) == 1 && user_unwired == 0);

    /* the reverse order: the pin is held when the framebuffer goes; the hold already covers the page */
    vm_page_t vp[1];
    CHECK(nmx_user_pages_pin(NULL, 0x30000, 1, 1, vp) == 1);
    nmx_own_ext(vp[0]->phys_addr, PAGE_SIZE, 1);
    bsxe_pt_write(pt, 3, vp[0]->phys_addr | PRESENT, NULL);
    vm_page_unwire_noq(vp[0]);
    CHECK(stat(NMX_OWN_MAPPED) == 3 && stat(NMX_OWN_HELD_NOW) == 2);
    nmx_own_ext(vp[0]->phys_addr, PAGE_SIZE, 0);
    CHECK(stat(NMX_OWN_MAPPED) == 3);
    bsxe_pt_write(pt, 2, 0, NULL);
    bsxe_pt_write(pt, 3, 0, NULL);
    tlb_issue();
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && user_unwired == 2 && stat(NMX_OWN_UNDERFLOW) == 0);
}

/* #676 E-NMX-VMAP-CHECK: nmx_xnu_map_pages (kernel vmap by physical address) maps only pages the driver holds */
static void case_vmap_foreign(void)
{
    char caller;
    vm_page_t c = pool_page();
    vm_page_t run = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 4, 0, BUS_SPACE_MAXADDR, PAGE_SIZE, 0, 6);
    CHECK(run != NULL && nmx_own_kind(run[1].phys_addr) == 2);
    vm_page_t up[1];
    CHECK(nmx_user_pages_pin(NULL, 0x40000, 1, 1, up) == 1 && nmx_own_kind(up[0]->phys_addr) == 3);
    nmx_own_ext(0x7f0400000ULL, PAGE_SIZE, 1);
    CHECK(nmx_own_kind(0x7f0400000ULL) == 4);
    const uint64_t held[4] = { c->phys_addr, run[1].phys_addr, up[0]->phys_addr, 0x7f0400000ULL };
    CHECK(nmx_own_vmap_check(held, 4, &caller) == 0 && nmx_vmap_foreign[0] == 0);

    /* one array: an address with no record, then a fictitious record nobody pins; refused once, the first kept */
    vm_page_t r = nmx_phys_to_page(0x7f0500000ULL);
    CHECK(r != NULL && nmx_own_kind(r->phys_addr) == -3 && nmx_own_kind(FOREIGN_PA) == -1);
    const uint64_t bad[3] = { c->phys_addr, FOREIGN_PA, r->phys_addr };
    CHECK(nmx_own_vmap_check(bad, 3, &caller) == -1);
    CHECK(nmx_vmap_foreign[0] == 1 && nmx_vmap_foreign[1] == FOREIGN_PA && (int64_t)nmx_vmap_foreign[2] == -1);
    CHECK(nmx_vmap_foreign[3] == (uint64_t)(uintptr_t)&caller);
    const uint64_t fict[1] = { r->phys_addr };
    CHECK(nmx_own_vmap_check(fict, 1, NULL) == -1 && nmx_vmap_foreign[0] == 2 && nmx_vmap_foreign[1] == FOREIGN_PA);

    /* a freed pool page (-2) is refused; the held pages still map */
    vm_page_t f = pool_page();
    vm_page_free(f);
    const uint64_t freed[1] = { f->phys_addr };
    CHECK(nmx_own_vmap_check(freed, 1, NULL) == -1 && nmx_vmap_foreign[0] == 3);
    CHECK(nmx_own_vmap_check(held, 4, &caller) == 0 && nmx_vmap_foreign[0] == 3);
}

/* Lookups and scanout each keep shared metadata while their own holds last. */
static void case_pin_lifetime(void)
{
    vm_page_t p[1];
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, p) == 1);
    vm_page_wire(p[0]);  /* get_page outlives the pin holder */
    vm_page_unwire_noq(p[0]);
    CHECK(nmx_own_kind(USER_PA) == 3 && user_unwired == 0);
    vm_page_unwire_noq(p[0]);
    CHECK(nmx_own_kind(USER_PA) == -1 && user_unwired == 1);

    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, p) == 1);
    nmx_own_ext(USER_PA, PAGE_SIZE, 1);
    vm_page_unwire_noq(p[0]);
    CHECK(nmx_own_kind(USER_PA) == 4 && user_unwired == 2);
    nmx_own_ext(USER_PA, PAGE_SIZE, 0);
    CHECK(nmx_own_kind(USER_PA) == -1);

    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, p) == 1);
    vm_page_t borrowed = nmx_phys_to_page(USER_PA + 7);
    CHECK(borrowed == p[0] && nmx_own_kind(USER_PA) == 3);
    vm_page_unwire_noq(p[0]);
    CHECK(nmx_own_kind(USER_PA) == -3 && user_unwired == 3);
    CHECK(nmx_kva_to_page((const void *)(USER_KVA + 7)) == borrowed);
    CHECK(borrowed->nmx_kva == (void *)USER_KVA && borrowed->ref_count == 1);
}

/* A new pin can arrive while the old descriptor is waiting for the GPU. */
static void case_pin_repin(void)
{
    vm_page_t a[1], b[1];
    struct xe_pt *pt = new_pt(0);
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, a) == 1);
    bsxe_pt_write(pt, 0, USER_PA | PRESENT, NULL);
    vm_page_unwire_noq(a[0]);
    CHECK(stat(NMX_OWN_HELD_NOW) == 1 && user_unwired == 0);
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, b) == 1 && a[0] == b[0]);
    bsxe_pt_write(pt, 0, 0, NULL);
    tlb_issue();
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && user_unwired == 1 && nmx_own_kind(USER_PA) == 3);
    vm_page_unwire_noq(b[0]);
    CHECK(nmx_own_kind(USER_PA) == -1 && user_unwired == 2);

    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, a) == 1);
    bsxe_pt_write(pt, 0, USER_PA | PRESENT, NULL);
    vm_page_unwire_noq(a[0]);
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, b) == 1 && a[0] == b[0]);
    vm_page_unwire_noq(b[0]);
    CHECK(stat(NMX_OWN_HELD_NOW) == 1 && user_unwired == 3 && nmx_own_kind(USER_PA) == -2);
    bsxe_pt_write(pt, 0, 0, NULL);
    tlb_issue();
    tlb_ack();
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && user_unwired == 4 && nmx_own_kind(USER_PA) == -1);
}

static void ack_after_seqno_read(const volatile void *address)
{
    if (address == &dev.gt[0].tlb_invalidation.seqno_recv) {
        own_after_read = NULL;
        tlb_ack();
        CHECK(own_test_queued == NULL);
    }
}

/* An acknowledgement may arrive after the last pin reads the old sequence. */
static void case_pin_ack_race(void)
{
    vm_page_t p[1];
    struct xe_pt *pt = new_pt(0);
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, p) == 1);
    bsxe_pt_write(pt, 0, USER_PA | PRESENT, NULL);
    bsxe_pt_write(pt, 0, 0, NULL);
    tlb_issue();
    own_after_read = ack_after_seqno_read;
    vm_page_unwire_noq(p[0]);
    CHECK(own_after_read == NULL && stat(NMX_OWN_HELD_NOW) == 1 && user_unwired == 0);
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && user_unwired == 1 && nmx_own_kind(USER_PA) == -1);
}

/* Aliases of pool/run memory use the owned record and its existing lifetime. */
static void case_managed_pin(void)
{
    vm_page_t owned[] = { pool_page(), vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 1, 0, BUS_SPACE_MAXADDR - 1,
                                                                 PAGE_SIZE, 0, VM_MEMATTR_DEFAULT) };
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
        vm_page_t p[1];
        CHECK(owned[i] != NULL);
        user_alias_pa = owned[i]->phys_addr;
        CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, p) == 1 && p[0] == owned[i]);
        vm_page_wire(owned[i]);
        CHECK(owned[i]->ref_count == 3 && nmx_own_kind(user_alias_pa) == (int)i + 1);
        CHECK(!vm_page_unwire_noq(owned[i]) && !vm_page_unwire_noq(p[0]));
        CHECK(owned[i]->ref_count == 1 && user_unwired == (int)i + 1);
        vm_page_unwire(owned[i], 0);
        CHECK(nmx_own_kind(user_alias_pa) == (i == 0 ? -2 : -1));
    }
}

/* with an IOMMU, device addresses are not physical: nothing is checked */
static void case_iommu(void)
{
    iommu_on = 1;
    struct xe_pt *pt = new_pt(0);
    CHECK(bsxe_pt_write(pt, 0, FOREIGN_PA | PRESENT, NULL) == (FOREIGN_PA | PRESENT) && quiet());
}

/* an everyday boot (no bigsurf-xe-own): no quarantine, no pattern on a free page and no read of it on reuse; a page
 * released while a GGTT or PPGTT entry still names it (a released framebuffer's pages do) is not handed out again
 * until the entry is gone */
static void case_default_off(void)
{
    own_arg = 0;
    struct xe_pt *pt = new_pt(0);
    vm_page_t s = pool_page(), g = pool_page(), p = pool_page(), f = pool_page();
    struct xe_bo sbo = { .xe = &dev, .addr = s->phys_addr };
    struct xe_ggtt ggtt = { .scratch = &sbo };
    u64 scratch = s->phys_addr | PRESENT;
    tlb_ack();
    CHECK(bsxe_pt_write(pt, 0, FOREIGN_PA | PRESENT, NULL) == (FOREIGN_PA | PRESENT) && quiet());

    size_t qwords = nt_qwords;
    vm_page_free(f);                      /* named by nothing: free at once, without the pattern */
    CHECK(nt_qwords == qwords && stat(NMX_OWN_HELD_NOW) == 0);
    ((uint8_t *)f->nmx_kva)[0x88] = 0x5a;
    CHECK(pool_page() == f && stat(NMX_OWN_POISON) == 0);   /* handed out again without a read of its 4 KiB */

    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, g->phys_addr | PRESENT) == (g->phys_addr | PRESENT));
    CHECK(g->nmx_gpu_refs == 1 && g->nmx_ggtt_refs == 1);
    vm_page_free(g);                      /* the framebuffer is released, its GGTT entry stays */
    CHECK(stat(NMX_OWN_GGTT_LEAVE) == 1 && stat(NMX_OWN_HELD_NOW) == 1);
    CHECK(pool_page() != g && pool_page() != g);
    CHECK(bsxe_ggtt_write(&ggtt, 0x3000, scratch) == scratch && g->nmx_gpu_refs == 0);
    run_work();
    CHECK(stat(NMX_OWN_HELD_NOW) == 0 && pool_page() == g);

    CHECK(bsxe_pt_write(pt, 1, p->phys_addr | PRESENT, NULL) == (p->phys_addr | PRESENT) && p->nmx_gpu_refs == 1);
    vm_page_free(p);                      /* still named by PPGTT entry 1 */
    CHECK(stat(NMX_OWN_HELD_NOW) == 1 && pool_page() != p);
    CHECK(nt_qwords == qwords);
}

/* a 511-entry update by the GPU path: write_pgtable fills entries 0..509, then 510 */
static void case_populate_chunk(void)
{
    struct xe_pt *pt = new_pt(0);
    static u64 table[512], data[512];
    struct xe_pt_entry ptes[511];
    vm_page_t m[511];
    struct iosys_map map = { .vaddr = table };
    struct xe_vm_pgtable_update up = { .ofs = 1, .qwords = 511, .pt = pt, .pt_entries = ptes };
    for (int i = 0; i < 511; i++) {
        m[i] = pool_page();
        ptes[i].pt = NULL;
        ptes[i].pte = m[i]->phys_addr | PRESENT;
    }
    xe_vm_populate_pgtable(NULL, NULL, &map, NULL, 1, 510, &up);
    xe_vm_populate_pgtable(NULL, NULL, &map, NULL, 511, 1, &up);
    for (int i = 0; i < 511; i++)
        CHECK(table[1 + i] == ptes[i].pte && m[i]->nmx_gpu_refs == 1);
    xe_vm_populate_pgtable(NULL, NULL, NULL, data, 511, 1, &up);   /* CPU-built batch */
    CHECK(data[0] == ptes[510].pte && quiet());

    struct xe_vm_pgtable_update pristine_up = up;
    memset(table, 0, sizeof(table));
    pristine_populate_pgtable(NULL, NULL, &map, NULL, 511, 1, &pristine_up);
    CHECK(table[511] == ptes[0].pte);   /* the defect: entry 511 named the first page */
}

/* ---- the page registry: the table below TABLE_BOUND, the hash above it (BAR pages), stripe locks ---- */
static vm_page_t find(uint64_t pa)
{
    unsigned s = reg_lock(pa >> PAGE_SHIFT);
    vm_page_t m = reg_find_locked(pa >> PAGE_SHIFT);
    reg_unlock(s);
    return m;
}

static uint64_t reg_count(int i)
{
    uint64_t c[5];
    nmx_reg_counts(c);
    return c[i];
}

/* lookups find the record that owns each kind of page: a chunk page, a run page, a fictitious record in the table
 * (kmalloc memory reached by address) and one above the bound (a BAR page), with hash steps only for the last */
static void case_reg_lookup(void)
{
    vm_page_t c = pool_page();
    vm_page_t r = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 3, 0, BUS_SPACE_MAXADDR, PAGE_SIZE, 0,
                                             VM_MEMATTR_DEFAULT);
    CHECK(r != NULL && ((struct backing *)r->nmx_alloc)->kind == BK_RUN);
    uint64_t steps = reg_count(1), lookups = reg_count(0);
    CHECK(find(c->phys_addr) == c && find(r[2].phys_addr) == &r[2] && find(r->phys_addr + 3 * PAGE_SIZE) == NULL);
    CHECK(nmx_own_kind(c->phys_addr) == 1 && nmx_own_kind(r[1].phys_addr) == 2);
    vm_page_t f = nmx_phys_to_page(TABLE_PA);
    CHECK(f != NULL && (f->flags & PG_FICTITIOUS) && nmx_phys_to_page(TABLE_PA) == f && find(TABLE_PA) == f);
    CHECK(find(TABLE_PA + PAGE_SIZE) == NULL && reg_count(1) == steps && reg_count(0) > lookups);
    vm_page_t b = nmx_phys_to_page(ABOVE_PA);
    CHECK(b != NULL && b != f && nmx_phys_to_page(ABOVE_PA) == b && find(ABOVE_PA) == b);
    CHECK(find(ABOVE_PA + PAGE_SIZE) == NULL && reg_count(1) > steps);
}

/* a run's registration and release leave no slot behind; a run placed over a page that still has a borrowed
 * fictitious record shadows it, and the record is found again when the run goes */
static void case_reg_release(void)
{
    const uint64_t next_pa = 0x140000000ULL + (uint64_t)nblocks * 0x1000000ULL;   /* the next block's address */
    vm_page_t f = nmx_phys_to_page(next_pa);
    CHECK(f != NULL && (f->flags & PG_FICTITIOUS) && find(next_pa) == f);
    vm_page_t r = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 3, 0, BUS_SPACE_MAXADDR, PAGE_SIZE, 0,
                                             VM_MEMATTR_DEFAULT);
    CHECK(r != NULL && r->phys_addr == next_pa && find(next_pa) == r && find(next_pa + 2 * PAGE_SIZE) == r + 2);
    vm_page_free_contig(r, 3);   /* the run's last page: backing_release unregisters it */
    CHECK(find(next_pa) == f && find(next_pa + PAGE_SIZE) == NULL && find(next_pa + 2 * PAGE_SIZE) == NULL);
    CHECK(nmx_phys_to_page(next_pa) == f);

    vm_page_t q = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED, 3, 0, BUS_SPACE_MAXADDR, PAGE_SIZE, 0,
                                             VM_MEMATTR_DEFAULT);
    uint64_t pa = q->phys_addr;
    vm_page_free_contig(q, 3);
    CHECK(find(pa) == NULL && find(pa + PAGE_SIZE) == NULL && find(pa + 2 * PAGE_SIZE) == NULL);
}

/* a fictitious record retires from its slot when its last pin goes, in the table and above it */
static void case_reg_retire(void)
{
    vm_page_t up[2];
    user_alias_pa = TABLE_PA;
    CHECK(nmx_user_pages_pin(NULL, 0, 2, 1, up) == 2 && find(TABLE_PA) == up[0] && find(TABLE_PA + PAGE_SIZE) == up[1]);
    nmx_user_pages_unpin(up, 2);
    CHECK(find(TABLE_PA) == NULL && find(TABLE_PA + PAGE_SIZE) == NULL && user_unwired == 1);
    user_alias_pa = ABOVE_PA;
    CHECK(nmx_user_pages_pin(NULL, 0, 2, 1, up) == 2 && find(ABOVE_PA) == up[0] && find(ABOVE_PA + PAGE_SIZE) == up[1]);
    nmx_user_pages_unpin(up, 2);
    CHECK(find(ABOVE_PA) == NULL && find(ABOVE_PA + PAGE_SIZE) == NULL && user_unwired == 2 && quiet());
}

/* two pins of one 40-page range that crosses a leaf (and stripe) boundary, unpinned in batches of 16 with a pool
 * page mixed in: every count stays exact */
static void case_unpin_batch(void)
{
    enum { N = 40 };
    const uint64_t start = 0x100000ULL - 20 * PAGE_SIZE;   /* USER_PA + start is 20 pages below a 2 MiB boundary */
    vm_page_t a[N + 1], b[N];
    CHECK(reg_stripe((USER_PA + start) >> PAGE_SHIFT) != reg_stripe((USER_PA + start) / PAGE_SIZE + N - 1));
    uint64_t pinned = reg_count(3), unpinned = reg_count(4);
    CHECK(nmx_user_pages_pin(NULL, start, N, 1, a) == N && nmx_user_pages_pin(NULL, start, N, 1, b) == N);
    for (int i = 0; i < N; i++)
        CHECK(a[i] == b[i] && a[i]->ref_count == 2 && a[i]->phys_addr == USER_PA + start + (uint64_t)i * PAGE_SIZE);
    a[N] = pool_page();
    vm_page_wire(a[N]);
    nmx_user_pages_unpin(a, N + 1);
    CHECK(a[N]->ref_count == 1 && user_unwired == 1);
    for (int i = 0; i < N; i++)
        CHECK(b[i]->ref_count == 1 && b[i]->nmx_pins != NULL && find(b[i]->phys_addr) == b[i]);
    nmx_user_pages_unpin(b, N);
    for (int i = 0; i < N; i++)
        CHECK(find(USER_PA + start + (uint64_t)i * PAGE_SIZE) == NULL);
    CHECK(user_unwired == 2 && reg_count(3) - pinned == 2 * N && reg_count(4) - unpinned == 2 * N + 1 && quiet());
}

/* two threads pin, bind, unbind and unpin user ranges at once: on different stripes, then on the same pages; the
 * counts and the registry must come back to empty */
struct thread_arg { uint64_t start; int rounds; };
static void *thread_run(void *p)
{
    const struct thread_arg *arg = p;
    enum { N = 8 };
    vm_page_t pg[N];
    uint64_t bad = 0;
    for (int r = 0; r < arg->rounds; r++) {
        CHECK(nmx_user_pages_pin(NULL, arg->start, N, 1, pg) == N);
        for (int i = 0; i < N; i++)
            CHECK(nmx_own_swap(pg[i]->phys_addr, 1, 0, 0, NULL, 0, 0, &bad) == 3);
        for (int i = 0; i < N; i++)
            nmx_own_swap(0, 0, pg[i]->phys_addr, 1, NULL, 0, 0, &bad);
        nmx_user_pages_unpin(pg, N);
    }
    return NULL;
}

static void run_pair(uint64_t a, uint64_t b)
{
    struct thread_arg x = { a, 2000 }, y = { b, 2000 };
    pthread_t t[2];
    CHECK(pthread_create(&t[0], NULL, thread_run, &x) == 0 && pthread_create(&t[1], NULL, thread_run, &y) == 0);
    CHECK(pthread_join(t[0], NULL) == 0 && pthread_join(t[1], NULL) == 0);
    for (int i = 0; i < 8; i++)
        CHECK(find(USER_PA + a + (uint64_t)i * PAGE_SIZE) == NULL && find(USER_PA + b + (uint64_t)i * PAGE_SIZE) == NULL);
}

static void case_threads(void)
{
    CHECK(nmx_own_kind(USER_PA) == -1);   /* own_disabled and own_checks read their settings once, here */
    /* each range crosses a leaf boundary, so a pin batch's records lie in two stripes; a's two and b's two differ */
    const uint64_t a = 0x100000 - 4 * PAGE_SIZE, b = 0x500000 - 4 * PAGE_SIZE;
    CHECK(reg_stripe((USER_PA + a) >> PAGE_SHIFT) + 1 == reg_stripe((USER_PA + a) / PAGE_SIZE + 7));
    CHECK(reg_stripe((USER_PA + b) >> PAGE_SHIFT) == reg_stripe((USER_PA + a) / PAGE_SIZE + 7) + 1);
    run_pair(a, b);
    run_pair(a, a);
    CHECK(user_wired == user_unwired && user_wired == 8000 && quiet() && stat(NMX_OWN_HELD_NOW) == 0);
}

/* ---- E-NMX-BUDDY: the pool's blocks (pool_take_locked, pool_put_locked, pool_layout, pool_refill) ---- */
extern unsigned long long bsxe_pte_writes[3];

static uint64_t pool_free_pages(void)
{
    uint64_t n = 0;
    for (unsigned k = 0; k < POOL_ORDERS; k++)
        n += pool_free_blocks[k] << k;
    return n;
}

/* the pool's free blocks are exactly want[0..9] blocks of each order */
static int pool_is(const uint64_t want[POOL_ORDERS])
{
    for (unsigned k = 0; k < POOL_ORDERS; k++)
        if (pool_free_blocks[k] != want[k])
            return 0;
    return 1;
}

/* every chunk in the pool is one free 2 MiB block and nothing else is free */
static int pool_all_whole(void)
{
    uint64_t n = 0;
    for (struct backing *c = chunks; c != NULL; c = c->next, n++) {
        for (unsigned k = 0; k < POOL_ORDERS - 1; k++)
            if (c->free_n[k] != 0)
                return 0;
        if (c->free_n[POOL_ORDERS - 1] != 1 || c->live != 0)
            return 0;
    }
    uint64_t want[POOL_ORDERS] = { [POOL_ORDERS - 1] = n };
    return n != 0 && pool_is(want) && pages_live == 0;
}

/* a whole chunk from the refill worker's path: contiguous and 2 MiB aligned */
static struct backing *grow_whole(void)
{
    CHECK(pool_grow(POOL_REFILLS) == 0);
    CHECK(chunks->whole && page_pfn(&chunks->pages[0]) % CHUNK_PAGES == 0);
    return chunks;
}

/* m is a handed-out block of 2^k pages: consecutive physical pages aligned to the block's size, each wired once and
 * owned by the pool's chunk */
static void check_block(vm_page_t m, unsigned k)
{
    CHECK(m != NULL && page_pfn(m) % (1u << k) == 0);
    struct backing *c = m->nmx_alloc;
    CHECK(c->kind == BK_CHUNK && (m - c->pages) % (1 << k) == 0);
    for (unsigned i = 0; i < 1u << k; i++) {
        CHECK(page_pfn(&m[i]) == page_pfn(m) + i && m[i].nmx_alloc == c && m[i].ref_count == 1);
        CHECK(m[i].nmx_own_flags == 0 && nmx_own_kind(m[i].phys_addr) == 1);
    }
}

static void free_block(vm_page_t m, unsigned k)
{
    for (unsigned i = 0; i < 1u << k; i++)
        vm_page_free(&m[i]);
}

/* every free block of c is one run of physical pages aligned to its size, and its records are in address order */
static void check_free_runs(const struct backing *c)
{
    for (unsigned k = 0; k < POOL_ORDERS; k++) {
        unsigned n = 0;
        for (unsigned j = 0; j < CHUNK_PAGES >> k; j++) {
            if (!pool_block_free(c, k, j))
                continue;
            n++;
            vm_paddr_t p = page_pfn(&c->pages[j << k]);
            CHECK(p % (1u << k) == 0);
            for (unsigned i = 1; i < 1u << k; i++)
                CHECK(page_pfn(&c->pages[(j << k) + i]) == p + i);
        }
        CHECK(n == c->free_n[k]);
    }
}

/* every order: one block split from a whole chunk is its lowest pages, the split leaves one free block of each
 * order below 9 down to the one taken, freeing it merges back to the chunk; then the chunk is drained in blocks of
 * that order, in address order, the next request is refused without asking xnu, and freeing all merges again */
static void case_buddy_orders(void)
{
    struct backing *c = grow_whole();
    CHECK(pool_all_whole());
    for (unsigned k = 0; k < POOL_ORDERS; k++) {
        vm_page_t m = k == 0 ? pool_page() : nmx_page_alloc_block(k, VM_ALLOC_WIRED);
        check_block(m, k);
        CHECK(m == &c->pages[0] && c->live == 1u << k && pages_live == 1u << k);
        uint64_t want[POOL_ORDERS] = { 0 };
        for (unsigned j = k; j < POOL_ORDERS - 1; j++)
            want[j] = 1;
        CHECK(pool_is(want));
        check_free_runs(c);
        free_block(m, k);
        CHECK(pool_all_whole() && quiet());

        static vm_page_t got[CHUNK_PAGES];
        unsigned n = CHUNK_PAGES >> k;
        for (unsigned i = 0; i < n; i++) {
            got[i] = nmx_page_alloc_block(k, VM_ALLOC_WIRED);
            check_block(got[i], k);
            CHECK(got[i] == &c->pages[i << k]);
        }
        int requests = xnu_requests;
        for (unsigned j = 0; j < POOL_ORDERS; j++)
            CHECK(nmx_page_alloc_block(j, VM_ALLOC_WIRED) == NULL);
        CHECK(xnu_requests == requests && pool_free_pages() == 0 && pages_live == CHUNK_PAGES);
        for (unsigned i = n; i-- > 0;)
            free_block(got[i], k);
        CHECK(pool_all_whole() && quiet());
    }
    CHECK(nmx_page_alloc_block(POOL_ORDERS, VM_ALLOC_WIRED) == NULL);   /* above a chunk: refused */
}

/* a freed block whose buddy is partly in use stays apart, and merges once the buddy is free again */
static void case_buddy_partial(void)
{
    struct backing *c = grow_whole();
    vm_page_t a = pool_page(), b = pool_page();
    CHECK(a == &c->pages[0] && b == &c->pages[1]);
    vm_page_free(a);   /* its buddy b is in use */
    uint64_t one_each[POOL_ORDERS] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
    CHECK(pool_is(one_each) && pool_block_free(c, 0, 0));
    vm_page_t d = nmx_page_alloc_block(1, VM_ALLOC_WIRED);   /* pages 2..3, not the free page 0 and the used 1 */
    check_block(d, 1);
    CHECK(d == &c->pages[2]);
    uint64_t with_a[POOL_ORDERS] = { 1, 0, 1, 1, 1, 1, 1, 1, 1, 0 };
    CHECK(pool_is(with_a));
    vm_page_free(b);   /* 0..1 merge; their buddy 2..3 is in use */
    uint64_t pair[POOL_ORDERS] = { 0, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
    CHECK(pool_is(pair) && pool_block_free(c, 1, 0));
    vm_page_free(&d[1]);   /* half of d: 3 stays alone, its buddy 2 is in use */
    uint64_t half[POOL_ORDERS] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
    CHECK(pool_is(half) && pool_block_free(c, 0, 3));
    vm_page_free(&d[0]);
    CHECK(pool_all_whole() && quiet());
}

/* merges stay inside one chunk and inside one physical run: chunk x holds physical pages 256..767 of a window (two
 * runs of 256 that are consecutive but whose union is not 512-aligned), chunk y holds 0..255 and 768..1023, each
 * the physical buddy of one of x's runs. Neither chunk is whole; the pool keeps four 1 MiB blocks through every
 * allocation and free. */
static void case_buddy_no_cross(void)
{
    static uint16_t px[CHUNK_PAGES], py[CHUNK_PAGES];
    for (unsigned i = 0; i < CHUNK_PAGES; i++) {
        px[i] = (uint16_t)(256 + (i * 7 + 3) % CHUNK_PAGES);   /* kernel order scrambled */
        unsigned j = (i * 5 + 1) % CHUNK_PAGES;
        py[i] = (uint16_t)(j < 256 ? j : j + 512);
    }
    xnu_next_pa = WINDOW_PA(40);
    xnu_next_perm = px;
    vm_page_t m = pool_page();   /* an empty pool: the allocating thread files a plain chunk */
    struct backing *x = m->nmx_alloc;
    vm_page_free(m);
    xnu_refuse_contig = 1;
    pool_reserve_left = 1;
    xnu_next_pa = WINDOW_PA(40);
    xnu_next_perm = py;
    CHECK(pool_refill() == 1);   /* contiguous refused: the fallback chunk */
    struct backing *y = chunks;
    CHECK(x != y && !x->whole && !y->whole && x->slot >= pool_ram_slots && y->slot >= pool_ram_slots);
    CHECK(pool_stats[POOL_GROWS] == 1 && pool_stats[POOL_FALLBACKS] == 1 && pool_stats[POOL_REFILLS] == 0);
    uint64_t four[POOL_ORDERS] = { [8] = 4 };
    CHECK(pool_is(four));
    check_free_runs(x);
    check_free_runs(y);
    vm_page_t h[4];
    for (int i = 0; i < 4; i++) {
        h[i] = nmx_page_alloc_block(8, VM_ALLOC_WIRED);
        check_block(h[i], 8);
    }
    CHECK(nmx_page_alloc_block(8, VM_ALLOC_WIRED) == NULL && nmx_page_alloc_block(9, VM_ALLOC_WIRED) == NULL);
    for (int i = 0; i < 4; i++)
        free_block(h[i], 8);
    CHECK(pool_is(four) && quiet());
    vm_page_t p = pool_page();   /* single pages split one of them, lowest slot first */
    CHECK(p->nmx_alloc == x && page_pfn(p) == (WINDOW_PA(40) >> PAGE_SHIFT) + 256);
    vm_page_free(p);
    CHECK(pool_is(four) && quiet());
}

/* the refill worker's fallback: a chunk of scattered pages is filed as exactly the aligned runs it holds. The pages
 * are 3..255, 512..767, 1000..1002 of a window, in a scrambled kernel order: 3 | 4..7 | 8..15 | ... | 128..255 |
 * 512..767 | 1000..1001 | 1002. */
static void case_buddy_fallback(void)
{
    static uint16_t perm[CHUNK_PAGES];
    unsigned n = 0;
    for (unsigned p = 3; p < 256; p++)
        perm[n++] = (uint16_t)p;
    for (unsigned p = 512; p < 768; p++)
        perm[n++] = (uint16_t)p;
    for (unsigned p = 1000; p < 1003; p++)
        perm[n++] = (uint16_t)p;
    CHECK(n == CHUNK_PAGES);
    uint32_t seed = 12345;
    for (unsigned i = CHUNK_PAGES - 1; i > 0; i--) {   /* Fisher-Yates with a fixed LCG */
        seed = seed * 1103515245u + 12345u;
        unsigned j = (seed >> 8) % (i + 1);
        uint16_t t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
    }
    xnu_refuse_contig = 1;
    pool_reserve_left = POOL_RESERVE;
    xnu_next_perm = perm;
    int contig = xnu_contig_requests;
    CHECK(pool_refill() == 1);
    CHECK(xnu_contig_requests == contig + 1 && pool_reserve_left == 0);
    CHECK(pool_stats[POOL_FALLBACKS] == 1 && pool_stats[POOL_REFILLS] == 0 && pool_stats[POOL_CHUNKS] == 1);
    struct backing *c = chunks;
    uint64_t runs[POOL_ORDERS] = { 2, 1, 1, 1, 1, 1, 1, 1, 1, 0 };
    CHECK(!c->whole && pool_is(runs) && pool_free_pages() == CHUNK_PAGES);
    check_free_runs(c);
    const vm_paddr_t base = WINDOW_PA(nblocks - 1) >> PAGE_SHIFT;
    CHECK(page_pfn(&c->pages[0]) == base + 512);   /* the largest run first */
    /* all of it in blocks, largest first; each the run the layout made, no merge across runs */
    static vm_page_t got[2 * POOL_ORDERS];
    unsigned order[2 * POOL_ORDERS], g = 0;
    for (int k = POOL_ORDERS - 1; k >= 0; k--) {
        vm_page_t m;
        while ((m = nmx_page_alloc_block((unsigned)k, VM_ALLOC_WIRED)) != NULL) {
            check_block(m, (unsigned)k);
            CHECK(g < 2 * POOL_ORDERS);
            got[g] = m;
            order[g++] = (unsigned)k;
        }
    }
    CHECK(g == 10 && pool_free_pages() == 0);
    while (g-- > 0)
        free_block(got[g], order[g]);
    CHECK(pool_is(runs) && quiet());
}

/* the worker's pass takes contiguous chunks until POOL_HIGH 2 MiB blocks are free, and a take that leaves fewer
 * than POOL_LOW wakes it once until it sleeps again */
static void case_buddy_refill(void)
{
    pool_reserve_left = 2;
    CHECK(pool_refill() == 0);
    CHECK(pool_stats[POOL_REFILLS] == POOL_HIGH && pool_free_blocks[POOL_ORDERS - 1] == POOL_HIGH);
    CHECK(pool_reserve_left == 0 && xnu_contig_requests == POOL_HIGH);
    CHECK(pool_refill() == 0 && xnu_requests == POOL_HIGH);   /* at the high mark: nothing taken */
    pool_kicked = 0;   /* the worker went to sleep */
    static vm_page_t got[POOL_HIGH];
    int wakes = pool_wakeups;
    for (unsigned i = 0; i < POOL_HIGH - POOL_LOW; i++)
        got[i] = nmx_page_alloc_block(9, VM_ALLOC_WIRED);
    CHECK(pool_wakeups == wakes && !pool_kicked);
    got[POOL_HIGH - POOL_LOW] = nmx_page_alloc_block(9, VM_ALLOC_WIRED);
    CHECK(pool_wakeups == wakes + 1 && pool_kicked);
    got[POOL_HIGH - POOL_LOW + 1] = nmx_page_alloc_block(9, VM_ALLOC_WIRED);
    CHECK(pool_wakeups == wakes + 1);
    for (unsigned i = 0; i < POOL_HIGH - POOL_LOW + 2; i++)
        free_block(got[i], 9);
    CHECK(pool_all_whole() && quiet());
}

/* a few thousand random block and page allocations and single-page frees over four whole chunks and one scrambled
 * whole chunk: no page is handed out twice, the free and live pages always add up, and once everything is freed
 * every chunk is one 2 MiB block again */
static void case_buddy_random(void)
{
    for (int i = 0; i < 4; i++)
        grow_whole();
    static uint16_t perm[CHUNK_PAGES];
    uint32_t seed = 0x5eed;
#define RND() (seed = seed * 1103515245u + 12345u, seed >> 8)
    for (unsigned i = 0; i < CHUNK_PAGES; i++)
        perm[i] = (uint16_t)i;
    for (unsigned i = CHUNK_PAGES - 1; i > 0; i--) {
        unsigned j = RND() % (i + 1);
        uint16_t t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
    }
    xnu_next_perm = perm;
    CHECK(pool_grow(POOL_FALLBACKS) == 0 && chunks->whole);   /* scrambled in kernel order, one physical run */
    const int requests = xnu_requests;
    const vm_paddr_t lo = WINDOW_PA(0) >> PAGE_SHIFT;
    static unsigned char out[BLOCKS * 4096];   /* per physical page of every window: handed out */
    static vm_page_t live[5 * CHUNK_PAGES];
    unsigned nlive = 0, allocs = 0, refused = 0;
    for (int op = 0; op < 6000; op++) {
        if (nlive > 0 && RND() % 100 < 48) {
            unsigned i = RND() % nlive;
            vm_page_t m = live[i];
            live[i] = live[--nlive];
            CHECK(out[page_pfn(m) - lo]);
            out[page_pfn(m) - lo] = 0;
            vm_page_free(m);
        } else {
            unsigned r = RND() % 100, k = r < 50 ? 0 : r < 70 ? 1 + RND() % 3 : r < 90 ? 4 + RND() % 3 : 7 + RND() % 3;
            vm_page_t m = k == 0 && pool_free_pages() != 0 && RND() % 2 ? pool_page()
                                                                         : nmx_page_alloc_block(k, VM_ALLOC_WIRED);
            if (m == NULL) {
                refused++;
                continue;
            }
            allocs++;
            check_block(m, k);
            for (unsigned i = 0; i < 1u << k; i++) {
                CHECK(!out[page_pfn(&m[i]) - lo]);
                out[page_pfn(&m[i]) - lo] = 1;
                live[nlive++] = &m[i];
            }
        }
        CHECK(pool_free_pages() + pages_live == 5 * CHUNK_PAGES && pages_live == nlive);
    }
#undef RND
    CHECK(allocs > 1000 && refused > 0 && xnu_requests == requests);
    while (nlive > 0)
        vm_page_free(live[--nlive]);
    CHECK(pool_all_whole() && pool_stats[POOL_CHUNKS] == 5 && quiet());
}

/* LinuxKPI's alloc_pages: an order above 0 with __GFP_NORETRY comes only from the pool and never asks xnu, with
 * GFP_DMA32 it is refused, and without __GFP_NORETRY it is a run of its own */
static void case_buddy_noretry(void)
{
    const int requests = xnu_requests;
    CHECK(linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 9) == NULL);   /* an empty pool */
    CHECK(linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 1) == NULL && xnu_requests == requests);
    struct backing *c = grow_whole();
    const int grown = xnu_requests;
    CHECK(linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 10) == NULL);
    CHECK(linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY | GFP_DMA32, 4) == NULL && xnu_requests == grown);
    vm_page_t m = linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 9);
    check_block(m, 9);
    CHECK(m == &c->pages[0] && xnu_requests == grown);
    free_block(m, 9);   /* each page with the pool pattern */
    m = linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY | M_ZERO, 4);   /* TTM's TTM_TT_FLAG_ZERO_ALLOC */
    check_block(m, 4);
    for (unsigned i = 0; i < 16; i++)
        for (unsigned q = 0; q < PAGE_SIZE / 8; q++)
            CHECK(((const uint64_t *)m[i].nmx_kva)[q] == 0);
    free_block(m, 4);
    vm_page_t r = linux_alloc_pages(GFP_KERNEL, 2);   /* no __GFP_NORETRY: a run from xnu */
    CHECK(r != NULL && ((struct backing *)r->nmx_alloc)->kind == BK_RUN && xnu_requests == grown + 1);
    free_block(r, 2);
    CHECK(pool_all_whole() && quiet());
}

/* a 2 MiB entry and a 64 KiB run of entries over pool blocks: each page counted once while bound and released
 * exactly when unbound, and the entry sizes counted for debug.bigsurfxe_stale_refs */
static void case_buddy_own_2m(void)
{
    grow_whole();
    vm_page_t m = linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 9);
    check_block(m, 9);
    struct xe_pt *pd = new_pt(1);
    u64 v = m->phys_addr | PRESENT | PS | 0x40;
    unsigned long long w[3] = { bsxe_pte_writes[0], bsxe_pte_writes[1], bsxe_pte_writes[2] };
    CHECK(bsxe_pt_write(pd, 5, v, NULL) == v && bsxe_pte_writes[2] == w[2] + 1);
    for (unsigned i = 0; i < CHUNK_PAGES; i++)
        CHECK(m[i].nmx_gpu_refs == 1);
    CHECK(bsxe_pt_write(pd, 5, 0, NULL) == 0);
    for (unsigned i = 0; i < CHUNK_PAGES; i++)
        CHECK(m[i].nmx_gpu_refs == 0);
    tlb_issue();
    tlb_ack();
    free_block(m, 9);
    CHECK(pool_all_whole() && quiet() && stat(NMX_OWN_HELD_NOW) == 0);

    vm_page_t s = linux_alloc_pages(GFP_KERNEL | __GFP_NORETRY, 4);
    check_block(s, 4);
    struct xe_pt *pt = new_pt(0);
    for (unsigned i = 0; i < 16; i++) {
        u64 e = s[i].phys_addr | PRESENT | BSXE_OWN_PS64 | 0x40;
        CHECK(bsxe_pt_write(pt, 16 + i, e, NULL) == e && s[i].nmx_gpu_refs == 1);
    }
    CHECK(bsxe_pte_writes[1] == w[1] + 16 && bsxe_pte_writes[0] == w[0]);
    for (unsigned i = 0; i < 16; i++)
        CHECK(bsxe_pt_write(pt, 16 + i, 0, NULL) == 0 && s[i].nmx_gpu_refs == 0);
    tlb_issue();
    tlb_ack();
    free_block(s, 4);
    CHECK(pool_all_whole() && quiet() && stat(NMX_OWN_HELD_NOW) == 0);
    bsxe_pt_retire(pt, 0);
    bsxe_pt_shadow_free(pt);
    bsxe_pt_retire(pd, 0);
    bsxe_pt_shadow_free(pd);
}

/* ---- E-NMX-BUDDY release: wholly free chunks go back to xnu above POOL_RELEASE (pool_release, pool_tick) ---- */

/* the start reserve counted as filed, so its floor (POOL_RESERVE whole chunks) does not bind: the double has room for
 * a couple of hundred chunks, not the reserve's 512 */
static void reserve_elsewhere(void) { pool_whole_chunks += POOL_RESERVE; }

/* the chunk whose memory is block b of the xnu double */
static struct backing *chunk_of(int b) { return find(blocks[b].pa + (blocks[b].perm ? blocks[b].perm[0] : 0) * PAGE_SIZE)->nmx_alloc; }

/* chunks xnu took back: -1 when a page of one still resolves in the registry, else their count */
static int released_unfound(void)
{
    int n = 0;
    for (int i = 0; i < nblocks; i++) {
        if (blocks[i].live || blocks[i].size != CHUNK_PAGES * PAGE_SIZE)
            continue;
        for (unsigned p = 0; p < CHUNK_PAGES; p++)
            if (find(blocks[i].pa + (uint64_t)(blocks[i].perm ? blocks[i].perm[p] : p) * PAGE_SIZE) != NULL)
                return -1;
        n++;
    }
    return n;
}

/* the chunk list, its back links, the slots and the counts agree, and every page of a chunk resolves to its record */
static int chunks_consistent(u_int phantom_whole)
{
    uint64_t n = 0;
    u_int whole = 0;
    for (struct backing *c = chunks, *prev = NULL; c != NULL; prev = c, c = c->next, n++) {
        if (c->chunk_prev != prev || pool_slot[c->slot] != c)
            return 0;
        whole += c->whole;
        for (unsigned i = 0; i < CHUNK_PAGES; i++)
            if (find(c->pages[i].phys_addr) != &c->pages[i])
                return 0;
    }
    return n == pool_stats[POOL_CHUNKS] && whole + phantom_whole == pool_whole_chunks;
}

/* pages 1..512 of a window: one run that is not 2 MiB aligned, so a plain chunk with blocks of every order below 9 */
static const uint16_t *shifted_perm(void)
{
    static uint16_t perm[CHUNK_PAGES];
    for (unsigned i = 0; i < CHUNK_PAGES; i++)
        perm[i] = (uint16_t)(i + 1);
    return perm;
}

/* pages 3..255, 512..767 and 1000..1002 of a window: a plain chunk whose records lie in two leaves, so two stripes,
 * and whose last records (the order-0 runs the layout places last) are page 3 and pages 1000..1002 */
static const uint16_t *two_leaf_perm(void)
{
    static uint16_t perm[CHUNK_PAGES];
    unsigned n = 0;
    for (unsigned p = 3; p < 256; p++)
        perm[n++] = (uint16_t)p;
    for (unsigned p = 512; p < 768; p++)
        perm[n++] = (uint16_t)p;
    for (unsigned p = 1000; p < 1003; p++)
        perm[n++] = (uint16_t)p;
    return perm;
}

static struct backing *grow_plain(const uint16_t *perm)
{
    xnu_next_perm = perm;
    CHECK(pool_grow(POOL_FALLBACKS) == 0 && !chunks->whole && chunks->live == 0);
    return chunks;
}

/* a pass of the worker as pool_thread_main runs it after a tick: the release pass asked for, then a refill when the
 * reserve is untaken or fewer than POOL_LOW free 2 MiB blocks are left; with xnu refusing contiguous chunks, the
 * refill's fallback, and the tick's fallback of the backoff that follows. Returns pool_refill's result, -1 for none. */
static int worker_pass(void)
{
    if (pool_release_asked != 0) {
        int lowmem = pool_release_asked > 1;
        pool_release_asked = 0;
        pool_release(lowmem);
    }
    int refused = -1;
    if (pool_reserve_left != 0 || pool_free_blocks[POOL_ORDERS - 1] < POOL_LOW)
        refused = pool_refill();
    if (refused == 1)
        pool_fallback();
    return refused;
}

/* a release pass gives back every wholly free plain chunk and the highest whole chunks down to POOL_RELEASE free
 * blocks; none of their pages resolves afterwards, a freed spill slot goes to the next plain chunk, and a low-memory
 * pass goes down to POOL_HIGH */
static void case_bound_release(void)
{
    reserve_elsewhere();
    for (int i = 0; i < POOL_RELEASE + 8; i++)
        grow_whole();
    struct backing *plain = grow_plain(shifted_perm());
    const u_int pslot = plain->slot;
    const int frees = xnu_frees, requests = xnu_requests;
    pool_release(0);
    CHECK(xnu_frees == frees + 9 && pool_free_blocks[POOL_ORDERS - 1] == POOL_RELEASE);
    CHECK(pool_stats[POOL_RELEASES] == 9 && pool_stats[POOL_CHUNKS] == POOL_RELEASE && pool_stats[POOL_RELEASE_BUSY] == 0);
    for (int b = 0; b < POOL_RELEASE + 8; b++)   /* the highest addresses went */
        CHECK(blocks[b].live == (b < POOL_RELEASE));
    CHECK(!blocks[POOL_RELEASE + 8].live && pool_slot[pslot] == NULL && pool_spill_nfree == 1);
    CHECK(released_unfound() == 9 && chunks_consistent(POOL_RESERVE));
    pool_release(0);
    CHECK(xnu_frees == frees + 9);
    plain = grow_plain(shifted_perm());
    CHECK(plain->slot == pslot && pool_spill_nfree == 0);
    pool_release(1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_HIGH && xnu_frees == frees + 10 + POOL_RELEASE - POOL_HIGH);
    CHECK(released_unfound() == 10 + POOL_RELEASE - POOL_HIGH && chunks_consistent(POOL_RESERVE));
    CHECK(xnu_requests == requests + 1 && pages_live == 0 && quiet());
}

/* a wholly free chunk with one page still named stays, whole and registered, and the pass releases the next one
 * instead: a page wired twice, a user pin over it, a GPU entry, a GPU unmapping not yet acknowledged, an ext ref, a borrowed
 * lookup; in a plain chunk over two stripes, a wired page in its last stripe run (the first run's records are put
 * back). A chunk with a held page is not wholly free; once its page is released it goes too. */
static void case_bound_busy(void)
{
    own_checks_on = 0;   /* GPU entries counted on any record, as in a boot without bigsurf-xe-own */
    reserve_elsewhere();
    enum { BUSY = 6 };
    for (int i = 0; i < POOL_RELEASE + BUSY; i++)
        grow_whole();
    struct backing *held = grow_plain(shifted_perm());
    struct backing *split = grow_plain(two_leaf_perm());
    uint64_t bad = 0;
    struct backing *c[BUSY];
    for (int i = 0; i < BUSY; i++)
        c[i] = chunk_of(POOL_RELEASE + i);
    vm_page_wire(&c[5]->pages[5]);   /* twice: a free page may keep the one wiring its last owner left */
    vm_page_wire(&c[5]->pages[5]);
    user_alias_pa = c[4]->pages[7].phys_addr;
    vm_page_t pinned[1];
    CHECK(nmx_user_pages_pin(NULL, 0, 1, 1, pinned) == 1 && pinned[0] == &c[4]->pages[7]);
    CHECK(nmx_own_swap(c[3]->pages[9].phys_addr, 1, 0, 0, NULL, 0, 0, &bad) == 1 && c[3]->pages[9].nmx_gpu_refs == 1);
    const u_int seq[2] = { dev.gt[0].tlb_invalidation.seqno, 0 };   /* issued, not acknowledged */
    nmx_own_swap(c[2]->pages[11].phys_addr, 1, 0, 0, NULL, 0, 0, &bad);
    nmx_own_swap(0, 0, c[2]->pages[11].phys_addr, 1, seq, 0, 0, &bad);
    CHECK(c[2]->pages[11].nmx_gpu_refs == 0 && !bsxe_tlb_seq_passed(c[2]->pages[11].nmx_unmap_seq));
    nmx_own_ext(c[1]->pages[13].phys_addr, PAGE_SIZE, 1);
    CHECK(c[1]->pages[13].nmx_ext_refs == 1);
    c[0]->pages[15].nmx_own_flags |= NMX_OWN_LOOKUP;
    vm_page_t last = find(blocks[POOL_RELEASE + BUSY + 1].pa + 3 * PAGE_SIZE);   /* placed after records of both leaves */
    CHECK(last->nmx_alloc == split && last - split->pages > CHUNK_PAGES / 2);
    CHECK(reg_stripe(page_pfn(last)) != reg_stripe(page_pfn(&split->pages[0])));
    vm_page_wire(last);
    vm_page_wire(last);
    /* a page of the plain chunk, named by a GPU entry when it is freed, is held */
    vm_page_t h = pool_page();
    CHECK(h->nmx_alloc == held);
    nmx_own_swap(h->phys_addr, 1, 0, 0, NULL, 0, 0, &bad);
    vm_page_free(h);
    CHECK((h->nmx_own_flags & NMX_OWN_HELD) && held->live == 1);

    uint64_t split_free[POOL_ORDERS];
    for (unsigned k = 0; k < POOL_ORDERS; k++)
        split_free[k] = split->free_n[k];
    const int frees = xnu_frees;
    pool_release(0);
    CHECK(pool_stats[POOL_RELEASE_BUSY] == BUSY + 1 && xnu_frees == frees + BUSY);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_RELEASE);
    for (int i = 0; i < BUSY; i++)
        CHECK(blocks[POOL_RELEASE + i].live && pool_block_free(c[i], POOL_ORDERS - 1, 0) && c[i]->live == 0);
    for (int b = POOL_RELEASE - BUSY; b < POOL_RELEASE; b++)   /* the next highest went instead */
        CHECK(!blocks[b].live);
    for (unsigned k = 0; k < POOL_ORDERS; k++)
        CHECK(split->free_n[k] == split_free[k]);
    check_free_runs(split);
    CHECK(released_unfound() == BUSY && chunks_consistent(POOL_RESERVE));

    /* the held page's entry goes and its unmapping is acknowledged, and with it c[2]'s: the page is free, and a
     * low-memory pass gives back its chunk and c[2] with the others down to POOL_HIGH */
    const u_int seq2[2] = { dev.gt[0].tlb_invalidation.seqno, 0 };
    nmx_own_swap(0, 0, h->phys_addr, 1, seq2, 0, 0, &bad);
    tlb_issue();
    tlb_ack();
    nmx_own_drain();   /* what the work the acknowledgement queues runs */
    CHECK(held->live == 0);
    pool_release(1);
    CHECK(!blocks[POOL_RELEASE + BUSY].live && blocks[POOL_RELEASE + BUSY + 1].live);
    for (int i = 0; i < BUSY; i++)
        CHECK(blocks[POOL_RELEASE + i].live == (i != 2));
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_HIGH && pool_stats[POOL_RELEASE_BUSY] == 2 * BUSY + 1);
    CHECK(released_unfound() == (int)pool_stats[POOL_RELEASES] && chunks_consistent(POOL_RESERVE));
}

/* no whole chunk goes while POOL_RESERVE or fewer are in the pool, however many blocks are free, and the tick asks
 * for no pass that could release nothing */
static void case_bound_reserve(void)
{
    for (int i = 0; i < POOL_RELEASE + 8; i++)
        grow_whole();
    const u_int phantom = POOL_RESERVE + 2 - (POOL_RELEASE + 8);
    pool_whole_chunks += phantom;
    const int frees = xnu_frees;
    pool_release(0);
    CHECK(xnu_frees == frees + 2 && pool_whole_chunks == POOL_RESERVE);
    pool_release(1);
    CHECK(xnu_frees == frees + 2 && chunks_consistent(phantom));
    for (unsigned t = 0; t < 2 * POOL_RELEASE_TICKS; t++)
        pool_tick();
    CHECK(pool_release_asked == 0);
}

/* the tick: vm_lowmem only below POOL_LOWMEM_PAGES and a read count, at most once per POOL_LOWMEM_TICKS, and only
 * while the gate is open; a release pass asked for every POOL_RELEASE_TICKS while one can give a chunk back, at once
 * after vm_lowmem; closing the gate wakes nobody when no call runs */
static void case_bound_tick(void)
{
    reserve_elsewhere();
    for (int i = 0; i < POOL_RELEASE + 2; i++)
        grow_whole();
    nmx_page_lowmem_gate(1);
    for (unsigned t = 1; t < POOL_RELEASE_TICKS; t++)
        pool_tick();
    CHECK(pool_release_asked == 0 && lowmem_calls == 0);
    pool_tick();
    CHECK(pool_release_asked == 1);
    pool_release_asked = 0;
    xnu_free_pages = POOL_LOWMEM_PAGES;
    for (unsigned t = 0; t < POOL_RELEASE_TICKS - 1; t++)
        pool_tick();
    CHECK(lowmem_calls == 0 && pool_release_asked == 0);
    xnu_free_pages = POOL_LOWMEM_PAGES - 1;
    int wakes = pool_wakeups;
    pool_tick();
    CHECK(lowmem_calls == 1 && pool_release_asked == 2 && pool_stats[POOL_LOWMEM] == 1);
    CHECK(pool_lowmem_running == 0 && pool_wakeups == wakes + 1);   /* a closing gate waiting on the call is woken */
    for (unsigned t = 1; t < POOL_LOWMEM_TICKS; t++)
        pool_tick();
    CHECK(lowmem_calls == 1);
    pool_tick();
    CHECK(lowmem_calls == 2);
    xnu_free_pages = 0;   /* the sysctl read failed */
    for (unsigned t = 0; t < 4 * POOL_LOWMEM_TICKS; t++)
        pool_tick();
    CHECK(lowmem_calls == 2);
    xnu_free_pages = 1000;
    nmx_page_lowmem_gate(0);   /* no call runs: returns at once */
    for (unsigned t = 0; t < 4 * POOL_LOWMEM_TICKS; t++)
        pool_tick();
    CHECK(lowmem_calls == 2 && pool_stats[POOL_LOWMEM] == 2);
    nmx_page_lowmem_gate(1);
    pool_tick();
    CHECK(lowmem_calls == 3);
}

/* the fallback with xnu refusing every contiguous chunk: the worker files plain chunks only while the pool's free
 * pages are under POOL_FALLBACK_PAGES, so at a fixed free count the chunk count stops growing; plain chunks go back
 * once POOL_PLAIN_RELEASE free pages are left, with no 2 MiB block free, and neither mark starts the other */
static void case_bound_fallback(void)
{
    xnu_refuse_contig = 1;
    pool_reserve_left = 0;
    nmx_page_lowmem_gate(1);
    xnu_plain_perm = shifted_perm();
#define PASSES(n) for (int p_ = 0; p_ < (n); p_++) { for (unsigned t_ = 0; t_ < POOL_RELEASE_TICKS; t_++) pool_tick(); \
                      worker_pass(); }
    PASSES(50);   /* an empty pool: two chunks, then nothing */
    CHECK(pool_stats[POOL_FALLBACKS] == 2 && pool_stats[POOL_CHUNKS] == 2 && pool_free_pages() == 2 * CHUNK_PAGES);
    CHECK(pool_whole_chunks == 0 && pool_free_blocks[POOL_ORDERS - 1] == 0);
    static vm_page_t got[4 * CHUNK_PAGES];
    unsigned n = 0;
    while (pool_free_pages() > POOL_FALLBACK_PAGES - 600)   /* a demand: 600 pages under the mark */
        got[n++] = pool_page();
    PASSES(50);
    CHECK(pool_stats[POOL_FALLBACKS] == 4 && pool_stats[POOL_CHUNKS] == 4);
    CHECK(pool_free_pages() >= POOL_FALLBACK_PAGES && pool_free_pages() < POOL_FALLBACK_PAGES + CHUNK_PAGES);
    const int frees = xnu_frees;
    while (n > 0)
        vm_page_free(got[--n]);
    CHECK(pool_free_pages() == 4 * CHUNK_PAGES && pool_free_pages() >= POOL_PLAIN_RELEASE);
    PASSES(50);   /* one chunk goes: 1536 free pages, between the marks */
    CHECK(xnu_frees == frees + 1 && pool_stats[POOL_CHUNKS] == 3 && pool_free_pages() == 3 * CHUNK_PAGES);
    CHECK(pool_stats[POOL_FALLBACKS] == 4 && released_unfound() == 1 && chunks_consistent(0) && quiet());
    pool_release(1);   /* low memory releases plain chunks by the same mark */
    CHECK(xnu_frees == frees + 1);
#undef PASSES
}

/* the worker's passes, one per tick round, at fixed free-block counts: once the count settles no pass asks xnu for a
 * chunk or gives one back, at every level between and at the watermarks, with low memory too */
static void case_bound_oscillate(void)
{
    reserve_elsewhere();
    for (int i = 0; i < POOL_RELEASE + 12; i++)
        grow_whole();
    nmx_page_lowmem_gate(1);
#define ROUNDS(n) for (int r_ = 0; r_ < (n); r_++) { for (unsigned t_ = 0; t_ < POOL_RELEASE_TICKS; t_++) pool_tick(); \
                      worker_pass(); }
    int requests = xnu_requests, frees = xnu_frees;
    ROUNDS(1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_RELEASE && xnu_frees == frees + 12 && xnu_requests == requests);
#define STEADY() do { requests = xnu_requests; frees = xnu_frees; ROUNDS(20); \
                      CHECK(xnu_requests == requests && xnu_frees == frees); } while (0)
    STEADY();
    static vm_page_t got[POOL_RELEASE];
    unsigned n = 0;
    while (pool_free_blocks[POOL_ORDERS - 1] > POOL_LOW)
        got[n++] = nmx_page_alloc_block(POOL_ORDERS - 1, VM_ALLOC_WIRED);
    STEADY();   /* at POOL_LOW */
    got[n++] = nmx_page_alloc_block(POOL_ORDERS - 1, VM_ALLOC_WIRED);
    requests = xnu_requests;
    ROUNDS(1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_HIGH && xnu_requests == requests + POOL_HIGH - POOL_LOW + 1);
    STEADY();
    while (n > 0)
        free_block(got[--n], POOL_ORDERS - 1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] > POOL_RELEASE);
    ROUNDS(1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] == POOL_RELEASE);
    STEADY();
    xnu_free_pages = 1000;
    int calls = lowmem_calls;
    ROUNDS(1);
    CHECK(lowmem_calls > calls && pool_free_blocks[POOL_ORDERS - 1] == POOL_HIGH);
    STEADY();
    CHECK(lowmem_calls > calls + 20 && released_unfound() > 0 && chunks_consistent(POOL_RESERVE) && quiet());
#undef STEADY
#undef ROUNDS
}

/* 6000 seeded random block and page allocations and frees over whole chunks and two plain ones, with release passes
 * (some in low memory) between them: no page is handed out twice, the pool's free and live pages always add up to its
 * chunks, every live page still resolves to its own record, and no page of a chunk xnu took back resolves */
static void case_bound_random(void)
{
    reserve_elsewhere();
    for (int i = 0; i < POOL_RELEASE + 8; i++)
        grow_whole();
    grow_plain(shifted_perm());
    grow_plain(two_leaf_perm());
    const int requests = xnu_requests;
    uint32_t seed = 0xb0bd;
#define RND() (seed = seed * 1103515245u + 12345u, seed >> 8)
    const vm_paddr_t lo = WINDOW_PA(0) >> PAGE_SHIFT;
    static unsigned char out[BLOCKS * 4096];
    static vm_page_t live[(POOL_RELEASE + 10) * CHUNK_PAGES];
    unsigned nlive = 0, allocs = 0, passes = 0;
    for (int op = 0; op < 6000; op++) {
        const unsigned free_pct = (op / 500) % 2 ? 75 : 35;   /* phases that fill and drain the pool */
        if (op % 40 == 39) {
            pool_release(RND() % 4 == 0);
            passes++;
            CHECK(released_unfound() >= 0);
        } else if (nlive > 0 && RND() % 100 < free_pct) {
            unsigned i = RND() % nlive;
            vm_page_t m = live[i];
            live[i] = live[--nlive];
            CHECK(out[page_pfn(m) - lo]);
            out[page_pfn(m) - lo] = 0;
            vm_page_free(m);
        } else {
            unsigned r = RND() % 100, k = r < 50 ? 0 : r < 70 ? 1 + RND() % 3 : r < 90 ? 4 + RND() % 3 : 7 + RND() % 3;
            vm_page_t m = k == 0 && pool_free_pages() != 0 && RND() % 2 ? pool_page()
                                                                         : nmx_page_alloc_block(k, VM_ALLOC_WIRED);
            if (m == NULL)
                continue;
            allocs++;
            check_block(m, k);
            for (unsigned i = 0; i < 1u << k; i++) {
                CHECK(!out[page_pfn(&m[i]) - lo]);
                out[page_pfn(&m[i]) - lo] = 1;
                live[nlive++] = &m[i];
            }
        }
        CHECK(pool_free_pages() + pages_live == pool_stats[POOL_CHUNKS] * CHUNK_PAGES && pages_live == nlive);
    }
#undef RND
    for (unsigned i = 0; i < nlive; i++)
        CHECK(find(live[i]->phys_addr) == live[i]);
    CHECK(allocs > 1000 && passes > 100 && pool_stats[POOL_RELEASES] > 0 && xnu_requests == requests);
    while (nlive > 0)
        vm_page_free(live[--nlive]);
    pool_release(1);
    CHECK(pool_free_blocks[POOL_ORDERS - 1] <= POOL_HIGH && released_unfound() == (int)pool_stats[POOL_RELEASES]);
    CHECK(chunks_consistent(POOL_RESERVE) && pages_live == 0 && quiet());
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        { "bind-unbind", case_bind_unbind }, { "foreign", case_foreign }, { "leave-mapped", case_leave_mapped },
        { "leave-before-tlb", case_leave_before_tlb }, { "table-retire", case_table_retire },
        { "vm-closed", case_vm_closed }, { "pool-poison", case_pool_poison }, { "ggtt", case_ggtt },
        { "leave-ggtt", case_leave_ggtt }, { "ext", case_ext }, { "pin-lifetime", case_pin_lifetime },
        { "pin-repin", case_pin_repin }, { "pin-ack-race", case_pin_ack_race }, { "managed-pin", case_managed_pin },
        { "iommu", case_iommu }, { "default-off", case_default_off }, { "vmap-foreign", case_vmap_foreign }, { "populate-chunk", case_populate_chunk },
        { "reg-lookup", case_reg_lookup }, { "reg-release", case_reg_release }, { "reg-retire", case_reg_retire },
        { "unpin-batch", case_unpin_batch }, { "threads", case_threads },
        { "buddy-orders", case_buddy_orders }, { "buddy-partial", case_buddy_partial },
        { "buddy-no-cross", case_buddy_no_cross }, { "buddy-fallback", case_buddy_fallback },
        { "buddy-refill", case_buddy_refill }, { "buddy-random", case_buddy_random },
        { "buddy-noretry", case_buddy_noretry }, { "buddy-own-2m", case_buddy_own_2m },
        { "bound-release", case_bound_release }, { "bound-busy", case_bound_busy },
        { "bound-reserve", case_bound_reserve }, { "bound-tick", case_bound_tick },
        { "bound-oscillate", case_bound_oscillate }, { "bound-random", case_bound_random },
        { "bound-fallback", case_bound_fallback },
    };
    CHECK(argc == 2);
    CHECK(reg_init(TABLE_BOUND) == 0);
    CHECK(pool_init(TABLE_BOUND) == 0);
    dev.gt[0].tlb_invalidation.seqno = 1;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (strcmp(argv[1], cases[i].name) == 0) {
            cases[i].fn();
            printf("own %s PASS\n", argv[1]);
            return 0;
        }
    }
    printf("unknown case %s\n", argv[1]);
    return 2;
}
