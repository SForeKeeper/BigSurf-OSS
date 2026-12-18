/*
 * Host doubles for the userptr pin test (tools/tests/test_xe_userptr_pin.py). The code under test is the actual
 * shim text: nmx_page.c's user-page pin section (fork edits applied), linux_page.c's get_user_pages_remote, the
 * override linux/mmu_notifier.h, override/xe/nmx_xe_hmm.c and nmx_mm.cpp's wiring (C++, over iomd_double.hpp).
 * These doubles stand in for what lies below them: xnu's UPL wiring, the allocator,
 * scatterlists and DMA mapping. Every injectable fault is one the kernel can return: a range the task has not
 * mapped (EFAULT), a writable wiring of a range it maps read-only (KERN_PROTECTION_FAILURE), an allocation
 * failure, a DMA map failure and a signal during the interruptible wait.
 */
#ifndef USERPTR_ENV_H
#define USERPTR_ENV_H

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
typedef uint16_t u16;
typedef unsigned int u_int;
typedef int gfp_t;
#define GFP_KERNEL 0
#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define CHUNK_PAGES 512   /* nmx_page.c's 2 MiB chunk; struct backing sizes its free-block bitmap by it */
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#ifndef EOPNOTSUPP
#define EOPNOTSUPP 102
#endif

/* ---- faults ---- */
struct faults {
    int wire_efault;      /* nmx_xnu_user_wire: the task cannot wire the range */
    int record_fail_at;   /* nmx_phys_to_page: the Nth call (1-based) gets no record (allocation failure) */
    int alloc_fail;       /* the next pin allocation fails */
    int alloc_fail_at;    /* fail one allocation after a prefix succeeded */
    int sg_fail, dma_fail, dma_empty, intr;
};
static struct faults F;
#ifndef EDITED
static int record_calls;
#endif

/* ---- allocator (M_NMXPAGE malloc/free) ---- */
static long live_allocs;
static int alloc_calls;
static int on_alloc_call;
static void (*on_alloc)(void);
static void *t_malloc(size_t n, bool zero)
{
    alloc_calls++;
    if (on_alloc && alloc_calls == on_alloc_call) {
        void (*action)(void) = on_alloc;
        on_alloc = NULL;
        action();
    }
    if (F.alloc_fail || alloc_calls == F.alloc_fail_at) {
        F.alloc_fail = 0;
        return NULL;
    }
    live_allocs++;
    void *p = malloc(n);
    /* IOMalloc can recycle dirty storage. New page records must clear every ownership field themselves. */
    if (p != NULL)
        memset(p, zero ? 0 : 0xa5, n);
    return p;
}
static void t_free(void *p)
{
    if (p != NULL)
        live_allocs--;
    free(p);
}
static long live_kv;
static void *kvmalloc_array(size_t n, size_t s, gfp_t g)
{
    (void)g;
    live_kv++;
    return calloc(n, s);
}
static void kvfree(void *p)
{
    if (p != NULL)
        live_kv--;
    free(p);
}

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))   /* linux/kernel.h */

/* ---- page records ---- */
#define PG_FICTITIOUS 0x1
#define VPO_UNMANAGED 0x04
#define VM_MEMATTR_WRITE_BACK 6
#define REG_BUCKET_BITS 18
#define REG_BUCKETS (1u << REG_BUCKET_BITS)
typedef uint64_t vm_paddr_t;
typedef int lck_spin_t;
typedef int boolean_t;
#define FALSE 0
struct vm_page {
    vm_paddr_t phys_addr;
    void *nmx_kva, *nmx_alloc, *nmx_pins, *object;
    volatile u_int ref_count, nmx_ext_refs, nmx_gpu_refs, nmx_own_flags;
    unsigned flags, oflags;
    struct { int pat_mode; } md;
};
typedef struct vm_page *vm_page_t;
#define page vm_page
#ifndef EDITED
#define NREC 64
static struct vm_page records[NREC];
static int nrec;
static vm_page_t nmx_phys_to_page(uint64_t pa)
{
    if (++record_calls == F.record_fail_at)
        return NULL;
    for (int i = 0; i < nrec; i++)
        if (records[i].phys_addr == pa)
            return &records[i];
    assert(nrec < NREC);
    records[nrec].phys_addr = pa;
    records[nrec].flags = PG_FICTITIOUS;
    records[nrec].ref_count = 1;   /* as nmx_phys_to_page: a fictitious record keeps one reference for good */
    return &records[nrec++];
}
static void vm_page_wire(vm_page_t m) { __atomic_fetch_add(&m->ref_count, 1, __ATOMIC_SEQ_CST); }
#else
boolean_t ml_set_interrupts_enabled(boolean_t enable) { return enable; }
#endif
static void vm_page_free(vm_page_t m) { (void)m; }
static int spin;
static void lck_spin_lock(lck_spin_t *l) { assert(*l == 0); *l = 1; }
static void lck_spin_unlock(lck_spin_t *l) { assert(*l == 1); *l = 0; }
#ifndef EDITED
static lck_spin_t *pg_lock = &spin;
#else
/* E-NMX-REGTABLE: each stripe lock and the pool lock is its own int; no path here nests two */
static void *nmx_lck_grp;
#define LCK_ATTR_NULL NULL
static lck_spin_t *lck_spin_alloc_init(void *grp, void *attr) { (void)grp; (void)attr; return calloc(1, sizeof(lck_spin_t)); }
#endif

/*
 * ---- xnu wiring: a task's range, uaddr -> pa = uaddr + PA_BIAS ----
 * nmx_xnu_user_wire and nmx_xnu_user_unwire are the actual nmx_mm.cpp text, compiled as C++ over an
 * IOMemoryDescriptor double (iomd_double.hpp) whose prepare and complete land here. A range the task maps without
 * write permission fails a writable prepare with KERN_PROTECTION_FAILURE (vme_allows_upl_write) and wires for reading.
 */
#define PA_BIAS 0x100000000ULL
struct wire { uint64_t uaddr; size_t npages; int write; struct wire *next; };
static struct wire *wires;
static int live_wires, wires_made, wire_writes;
static uint64_t ro_lo, ro_hi;   /* the task's read-only mapping [ro_lo, ro_hi) */
int nmx_xnu_user_wire(void *mm, uint64_t uaddr, size_t npages, int write, uint64_t *phys, void **handle);
void nmx_xnu_user_unwire(void *handle);
extern int live_task_refs;
/* the readout E-NMX-USERPTR-RO adds; the pristine nmx_mm.cpp has none */
__attribute__((weak)) uint64_t nmx_userptr_ro[12];

/* 0 wired, 1 the range is not mapped (any direction), 2 KERN_PROTECTION_FAILURE (writable over a read-only entry) */
int iomd_wire_prepare(uint64_t uaddr, size_t npages, int write, void **out);
int iomd_wire_prepare(uint64_t uaddr, size_t npages, int write, void **out)
{
    *out = NULL;
    if (F.wire_efault)
        return 1;
    if (write && uaddr < ro_hi && uaddr + npages * PAGE_SIZE > ro_lo)
        return 2;
    struct wire *w = calloc(1, sizeof(*w));
    w->uaddr = uaddr;
    w->npages = npages;
    w->write = write;
    w->next = wires;
    wires = w;
    live_wires++;
    wires_made++;
    wire_writes += write;
    *out = w;
    return 0;
}
void iomd_wire_complete(void *handle);
void iomd_wire_complete(void *handle)
{
    assert(handle != NULL);
    struct wire **pp = &wires;
    while (*pp != handle)
        pp = &(*pp)->next;
    *pp = ((struct wire *)handle)->next;
    live_wires--;
    free(handle);
}

/* some live wiring holds the page: xnu keeps it wired */
static bool wired(uint64_t pa)
{
    for (struct wire *w = wires; w != NULL; w = w->next)
        if (pa >= w->uaddr + PA_BIAS && pa < w->uaddr + PA_BIAS + w->npages * PAGE_SIZE)
            return true;
    return false;
}

/* ---- LinuxKPI mm, page puts ---- */
struct mm_struct { int mm_users; };
static bool mmget_not_zero(struct mm_struct *mm) { return mm->mm_users > 0 ? (mm->mm_users++, true) : false; }
static void mmput(struct mm_struct *mm) { mm->mm_users--; }
struct task_struct;
struct vm_area_struct;
#define FOLL_WRITE 0x01
static void vm_page_unwire(vm_page_t m, uint8_t queue);
static void put_page(struct page *p) { vm_page_unwire(p, 0); }   /* LinuxKPI: __free_page -> vm_page_unwire */
static void release_pages(struct page **pages, int nr)
{
    for (int i = 0; i < nr; i++)
        put_page(pages[i]);
}

/* ---- scatterlists and DMA ---- */
struct scatterlist { struct page *pg; unsigned int length; };
struct sg_table { struct scatterlist *sgl; unsigned int nents, orig_nents; };
static int live_sg;
static int sg_alloc_table(struct sg_table *st, unsigned int n, gfp_t g)
{
    (void)g;
    if (F.sg_fail)
        return -ENOMEM;
    st->sgl = calloc(n, sizeof(*st->sgl));
    st->nents = st->orig_nents = n;
    live_sg++;
    return 0;
}
static void sg_free_table(struct sg_table *st)
{
    free(st->sgl);
    st->sgl = NULL;
    live_sg--;
}
#define for_each_sg(sgl, sg, n, i) for ((i) = 0, (sg) = (sgl); (i) < (n); (i)++, (sg)++)
static void sg_set_page(struct scatterlist *sg, struct page *p, unsigned int len, unsigned int off)
{
    (void)off;
    sg->pg = p;
    sg->length = len;
}
static struct page *sg_page(struct scatterlist *sg) { return sg->pg; }
enum dma_data_direction { DMA_BIDIRECTIONAL = 0, DMA_TO_DEVICE = 1, DMA_FROM_DEVICE = 2 };
#define DMA_ATTR_SKIP_CPU_SYNC 0x1
#define DMA_ATTR_NO_KERNEL_MAPPING 0x2
static int live_dma, dma_map_dir = -1, dma_unmap_dir = -1;
static int dma_map_sgtable(void *dev, struct sg_table *st, enum dma_data_direction d, unsigned long attrs)
{
    (void)dev, (void)st, (void)attrs;
    if (F.dma_fail)
        return -ENOMEM;
    if (F.dma_empty) {
        st->nents = 0;
        return 0;
    }
    live_dma++;
    dma_map_dir = d;
    return 0;
}
static void dma_unmap_sgtable(void *dev, struct sg_table *st, enum dma_data_direction d, unsigned long attrs)
{
    (void)dev, (void)st, (void)attrs;
    live_dma--;
    dma_unmap_dir = d;
}

/* ---- locks ---- */
struct mutex { int held; };
struct rw_semaphore { int readers; };
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
static int down_read_interruptible(struct rw_semaphore *s)
{
    if (F.intr)
        return -EINTR;
    s->readers++;
    return 0;
}
static void up_read(struct rw_semaphore *s) { s->readers--; }

/* the shim's malloc(9) */
#define M_NMXPAGE 0
#define M_WAITOK 0
#define M_ZERO 1
#define malloc(n, t, f) t_malloc((n), ((f) & M_ZERO) != 0)
#define free(p, t) t_free(p)

#endif
