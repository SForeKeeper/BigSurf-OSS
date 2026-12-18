/*
 * xe userptr on NullMoth, actual sources (tools/tests/test_xe_userptr_pin.py splices them in at the marker below):
 * xe's bind path pins through xe_vma_userptr_pin_pages -> xe_hmm_userptr_populate_range (nmx_xe_hmm.c) ->
 * get_user_pages_remote -> nmx_user_pages_pin, and every way a userptr VMA goes (unbind, VM destroy, file close,
 * process exit closing the file) ends in xe_vma_destroy_late -> xe_hmm_userptr_free_sg -> put_page per page.
 * The cycles below drive those two entry points as xe does (create: notifier insert + notifier_seq LONG_MAX;
 * destroy: free_sg when populated, then notifier remove) and check that every wiring, pin entry, page reference,
 * DMA map and allocation is given back, including after each fault the kernel can return.
 * Usage: test [all | close-busy | close-unbound | record-fault-alone | record-fault-shared | read-only-mapping]
 */
#include "userptr_env.h"
#ifdef EDITED
#include "../../../glue/include/bsxe_stall.h"

int bsxe_gpu_stats = 1;
static uint64_t stall_clock;
static struct {
    uint64_t pages, reserve_ticks, publish_ticks;
    uintptr_t new_records;
} registry_event;

uint64_t bsxe_stall_now(void) { return ++stall_clock; }
uint64_t bsxe_stall_userptr_tick(void) { return bsxe_stall_now(); }
void bsxe_stall_userptr_sg(uint64_t start, uint64_t dma_start, uint64_t dma_end, uint64_t pages)
{
    assert(pages && start < dma_start && dma_start < dma_end && dma_end < bsxe_stall_now());
}

void bsxe_stall_note(unsigned int row, uint64_t start, uint64_t end, uint64_t size,
                     uintptr_t site, uintptr_t other, const char *name)
{
    (void)name;
    if (row == BSXE_STALL_USERPTR_REGISTRY) {
        assert(end > start && site <= end - start);
        registry_event.pages = size;
        registry_event.reserve_ticks = site;
        registry_event.publish_ticks = end - start - site;
        registry_event.new_records = other;
    }
}
#else
#include "../../stall_double.h"
#endif
#include <limits.h>

// ACTUAL_SHIM_SOURCES

#ifdef EDITED
/* The ownership suite covers a last pin deferred by a GPU entry. */
static int own_should_hold(vm_page_t m, uint64_t kind, void *caller) { (void)m; (void)kind; (void)caller; return 0; }
static bool own_hold_locked(struct pin_ref *h) { (void)h; abort(); }
void bsxe_own_held_kick(void) { abort(); }
#define BASE_REF 0
#else
#define BASE_REF 1
#endif

unsigned long long nmx_userptr_closed[2];   /* tentative: the edited nmx_xe_hmm.c defines it, the pristine one has none */
static unsigned long long nmx_userptr_bound;   /* tentative, as nmx_userptr_closed */

static struct mm_struct mm = { 1 };
static struct xe_device xe;
static struct xe_vm vm = { &xe, { { 0 } }, 1ULL << 48 };   /* open: xe_vm_close zeroes size */

static void mk(struct xe_userptr_vma *u, uint64_t uaddr, uint64_t size, bool ro)
{
    memset(u, 0, sizeof(*u));
    u->vma.vm = &vm;
    u->vma.start = 0x300000;
    u->vma.size = size;
    u->vma.userptr = uaddr;
    u->vma.read_only = ro;
    assert(mmu_interval_notifier_insert(&u->userptr.notifier, &mm, uaddr, size, NULL) == 0);
    u->userptr.notifier_seq = LONG_MAX;   /* xe_vma_create */
}

/* xe_vma_destroy_late for a userptr VMA */
static void destroy(struct xe_userptr_vma *u)
{
    if (u->userptr.sg)
        xe_hmm_userptr_free_sg(u);
    mmu_interval_notifier_remove(&u->userptr.notifier);
}

static struct vm_page *rec(uint64_t uaddr)
{
#ifdef EDITED
    unsigned s = reg_lock((uaddr + PA_BIAS) >> PAGE_SHIFT);
    vm_page_t m = reg_find_locked((uaddr + PA_BIAS) >> PAGE_SHIFT);
    reg_unlock(s);
    return m;
#else
    for (int i = 0; i < nrec; i++)
        if (records[i].phys_addr == uaddr + PA_BIAS)
            return &records[i];
    return NULL;
#endif
}

static int pins_on(struct vm_page *m)
{
    int n = 0;
    for (struct pin_ref *r = m->nmx_pins; r != NULL; r = r->next)
        n++;
    return n;
}

static void quiescent(void)
{
    assert(live_wires == 0 && wires == NULL && live_task_refs == 0);
    assert(live_allocs == 0);
    assert(live_kv == 0);
    assert(live_sg == 0);
    assert(live_dma == 0);
    assert(vm.userptr.notifier_lock.readers == 0);
#ifdef EDITED
    for (size_t i = 0; i < REG_BUCKETS; i++)
        assert(reg_table[i] == NULL);
#else
    for (int i = 0; i < nrec; i++) {
        assert(records[i].ref_count == 1);
        assert(records[i].nmx_pins == NULL);
    }
#endif
}

#define BASE 0x7f0000010000ULL
#define HOST 20480ULL   /* the WindowServer host-pointer import that crash-looped on EOPNOTSUPP */

#ifdef EDITED
static void registry_allocation_paths(void)
{
    enum { PAGE_COUNT = 5400, HALF = PAGE_COUNT / 2 };
    struct xe_userptr_vma first, second;
    const int cold_slabs = (PAGE_COUNT + FICTITIOUS_BATCH - 1) / FICTITIOUS_BATCH;
    const int partial_slabs = cold_slabs - HALF / FICTITIOUS_BATCH;
    const uint64_t second_offsets[] = {0, 0, HALF * PAGE_SIZE, PAGE_COUNT * PAGE_SIZE};
    const int expected[] = {2, 2 + cold_slabs, 2 + partial_slabs, 2 + cold_slabs};
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        mk(&first, BASE, PAGE_COUNT * PAGE_SIZE, false);
        assert(xe_hmm_userptr_populate_range(&first, false) == 0);
        if (i == 1)
            destroy(&first); /* Reimport after the last owner dropped its PFNs. */
        mk(&second, BASE + second_offsets[i], PAGE_COUNT * PAGE_SIZE, false);
        const int before = alloc_calls;
        assert(xe_hmm_userptr_populate_range(&second, false) == 0);
        const int allocated = alloc_calls - before;
        printf("PFN case %u: pages=%d allocations=%d existing=%llu\n", i, PAGE_COUNT, allocated,
               (unsigned long long)(PAGE_COUNT - registry_event.new_records));
        assert(allocated == expected[i]);
        if (i != 1)
            destroy(&first);
        destroy(&second);
        quiescent();
    }
}

static vm_page_t concurrent_pages[FICTITIOUS_BATCH];

static void concurrent_first_miss(void)
{
    assert(nmx_user_pages_pin(&mm, BASE, FICTITIOUS_BATCH, 1, concurrent_pages) == FICTITIOUS_BATCH);
}

static void registry_retry(void)
{
    vm_page_t pages[FICTITIOUS_BATCH];
    on_alloc_call = alloc_calls + 3;
    on_alloc = concurrent_first_miss;
    assert(nmx_user_pages_pin(&mm, BASE, FICTITIOUS_BATCH, 1, pages) == FICTITIOUS_BATCH);
    for (int i = 0; i < FICTITIOUS_BATCH; ++i) {
        assert(pages[i] == concurrent_pages[i] && pins_on(pages[i]) == 2);
        vm_page_unwire(pages[i], 0);
        assert(pins_on(concurrent_pages[i]) == 1 && wired(concurrent_pages[i]->phys_addr));
        vm_page_unwire(concurrent_pages[i], 0);
    }
    quiescent();
}

static void batch_churn(void)
{
    const size_t npages = 2 * FICTITIOUS_BATCH + 1;
    for (int i = 0; i < 8; i++) {
        struct xe_userptr_vma u;
        uint64_t start = BASE + i * npages * PAGE_SIZE;
        mk(&u, start, npages * PAGE_SIZE, false);
        int before = alloc_calls;
        assert(xe_hmm_userptr_populate_range(&u, false) == 0);
        assert(alloc_calls - before == 5);  /* one PFN list, one pin array and three record batches */
        assert(rec(start) != NULL && rec(start + (npages - 1) * PAGE_SIZE) != NULL);
        destroy(&u);
        quiescent();
    }
}
#endif

static void bind_unbind(void)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, HOST, false);
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(live_wires == 1 && wire_writes == 1 && live_dma == 1 && dma_map_dir == DMA_BIDIRECTIONAL);
    assert(u.userptr.sg == &u.userptr.sgt && u.userptr.mapped);
    for (unsigned i = 0; i < HOST / PAGE_SIZE; i++) {
        struct vm_page *m = rec(BASE + i * PAGE_SIZE);
        assert(m != NULL && m->ref_count == BASE_REF + 1 && pins_on(m) == 1 && wired(m->phys_addr));
        assert(sg_page(&u.userptr.sgt.sgl[i]) == m);
    }
    /* exec and the rebind worker revalidate: the sequence never advances, so nothing is wired again */
    int made = wires_made;
    assert(!mmu_interval_read_retry(&u.userptr.notifier, u.userptr.notifier_seq));
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(wires_made == made);
    destroy(&u);
    assert(dma_unmap_dir == DMA_BIDIRECTIONAL);
    quiescent();
}

static void shared_pages(int first_out)
{
    struct xe_userptr_vma a, b;
    mk(&a, BASE, HOST, false);
    mk(&b, BASE + 2 * PAGE_SIZE, 4 * PAGE_SIZE, false);   /* pages 2..4 are in both */
    assert(xe_hmm_userptr_populate_range(&a, false) == 0);
    assert(xe_hmm_userptr_populate_range(&b, false) == 0);
#ifdef EDITED
    assert(registry_event.pages == 4 && registry_event.new_records == 1);
    assert(registry_event.reserve_ticks == 1 && registry_event.publish_ticks > 0);
#endif
    assert(live_wires == 2);
    for (int i = 2; i < 5; i++)
        assert(rec(BASE + i * PAGE_SIZE)->ref_count == BASE_REF + 2 && pins_on(rec(BASE + i * PAGE_SIZE)) == 2);
    struct xe_userptr_vma *gone = first_out ? &a : &b, *kept = first_out ? &b : &a;
    destroy(gone);
    /*
     * a put pops any of the page's pin entries, so which request's wiring xnu releases first depends on the order;
     * what holds is that every page still referenced stays under some live wiring
     */
    for (uint64_t off = 0; off < kept->vma.size; off += PAGE_SIZE) {
        struct vm_page *m = rec(kept->vma.userptr + off);
        assert(m->ref_count == BASE_REF + 1 && pins_on(m) == 1 && wired(m->phys_addr));
    }
    destroy(kept);
    quiescent();
}

static void read_only(void)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, HOST, true);
    int writes = wire_writes;
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(wire_writes == writes && dma_map_dir == DMA_TO_DEVICE);
    destroy(&u);
    assert(dma_unmap_dir == DMA_TO_DEVICE);
    quiescent();
}

/*
 * A range the process maps read-only (a file mapping, a copy-on-write source, a surface another process owns): a
 * writable VMA's bind fails with -EPERM, as Linux's hmm_range_fault does, and pins nothing; a read-only VMA over it
 * is wired for reading and DMA-mapped to the device only. Wired read-only, the pages are the shared ones copy-on-write
 * has not split, so a writable binding over them would let the GPU write them by physical address.
 */
static void read_only_mapping(void)
{
    struct xe_userptr_vma u;
    ro_lo = BASE + PAGE_SIZE;
    ro_hi = BASE + 3 * PAGE_SIZE;
    int made = wires_made, writes = wire_writes;
    mk(&u, BASE, HOST, false);
    assert(xe_hmm_userptr_populate_range(&u, false) == -EPERM);
    assert(u.userptr.sg == NULL && !u.userptr.mapped && wires_made == made);
    for (unsigned i = 0; i < HOST / PAGE_SIZE; i++)
        assert(rec(BASE + i * PAGE_SIZE) == NULL || pins_on(rec(BASE + i * PAGE_SIZE)) == 0);
    assert(nmx_userptr_ro[8] == 1 && nmx_userptr_ro[9] == 42 && nmx_userptr_ro[10] == BASE &&
           nmx_userptr_ro[11] == HOST);
    destroy(&u);
    quiescent();

    mk(&u, BASE, HOST, true);
    uint64_t ro = nmx_userptr_ro[0];
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(wires_made == made + 1 && wire_writes == writes && dma_map_dir == DMA_TO_DEVICE);
    assert(nmx_userptr_ro[0] == ro + 1 && nmx_userptr_ro[4] == 0);
    destroy(&u);
    quiescent();

    mk(&u, BASE + 4 * PAGE_SIZE, 2 * PAGE_SIZE, false);                 /* writable pages beside it */
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(wire_writes == writes + 1 && dma_map_dir == DMA_BIDIRECTIONAL && nmx_userptr_ro[4] == 0);
    destroy(&u);
    quiescent();
    ro_lo = ro_hi = 0;
}

static void fault(int *knob, int expect)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, HOST, false);
    *knob = 1;
    assert(xe_hmm_userptr_populate_range(&u, false) == expect);
    *knob = 0;
    assert(u.userptr.sg == NULL && !u.userptr.mapped);
    quiescent();
    /* the next bind attempt (xe retries after -EAGAIN, the caller after anything else) starts clean */
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    destroy(&u);
    quiescent();
}

static void process_gone(void)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, HOST, false);
    mm.mm_users = 0;
    assert(xe_hmm_userptr_populate_range(&u, false) == -EFAULT);
    mm.mm_users = 1;
    destroy(&u);
    quiescent();
}

static void destroyed(void)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, HOST, false);
    u.vma.gpuva.flags |= XE_VMA_DESTROYED;
    int made = wires_made;
    assert(xe_hmm_userptr_populate_range(&u, false) == 0);
    assert(wires_made == made && u.userptr.sg == NULL);
    destroy(&u);
    quiescent();
}

static void fail_page_records(bool on)
{
#ifdef EDITED
    /* The PFN buffer, pin array and first record batch succeed. */
    F.alloc_fail_at = on ? alloc_calls + 4 : 0;
#else
    record_calls = 0;
    F.record_fail_at = on ? 3 : 0;
#endif
}

/* An allocation failure after preparing part of a multi-batch range. */
static void record_fault_alone(void)
{
    struct xe_userptr_vma u;
    mk(&u, BASE, 2 * 16 * PAGE_SIZE, false);
    fail_page_records(true);
    assert(xe_hmm_userptr_populate_range(&u, false) == -ENOMEM);
    fail_page_records(false);
    quiescent();
    destroy(&u);
}

/* the same while another VMA holds those pages: its pins, references and wiring stay */
static void record_fault_shared(void)
{
    struct xe_userptr_vma a, b;
    mk(&a, BASE, HOST, false);
    assert(xe_hmm_userptr_populate_range(&a, false) == 0);
    long allocs = live_allocs;
    mk(&b, BASE, 2 * 16 * PAGE_SIZE, false);
    fail_page_records(true);
    assert(xe_hmm_userptr_populate_range(&b, false) == -ENOMEM);
#ifdef EDITED
    assert(registry_event.pages == 2 * FICTITIOUS_BATCH);
    assert(registry_event.new_records == BSXE_STALL_REGISTRY_FAILED);
    assert(registry_event.reserve_ticks == 2 && registry_event.publish_ticks > 0);
#endif
    fail_page_records(false);
    assert(live_wires == 1 && live_allocs == allocs);
    for (unsigned i = 0; i < HOST / PAGE_SIZE; i++)
        assert(rec(BASE + i * PAGE_SIZE)->ref_count == BASE_REF + 1 && pins_on(rec(BASE + i * PAGE_SIZE)) == 1 &&
               wired(rec(BASE + i * PAGE_SIZE)->phys_addr));
    destroy(&b);
    destroy(&a);
    quiescent();
}

/*
 * VM close with a job still running: xe_vm_close_and_put destroys the VMA at once (xe_vma_destroy(vma, NULL)) with
 * its PTEs present, so the job can still write the pages. They must stay wired until the job has ended. An unbound
 * VMA (the unbind's fence already ran) and an idle VM release at once.
 */
static uint64_t busy_pa;
static int wired_at_wait;
static void on_wait(void) { wired_at_wait = wired(busy_pa); }

static unsigned long long userptr_bound(void) { return nmx_userptr_bound; }

static void close_busy(void)
{
    struct xe_userptr_vma a, b, c;
    unsigned long long bound = userptr_bound();
    resv_on_wait = on_wait;
    vm.size = 0;                                                        /* xe_vm_close */
    mk(&a, BASE, 2 * PAGE_SIZE, false);
    assert(xe_hmm_userptr_populate_range(&a, false) == 0);
    busy_pa = rec(BASE)->phys_addr;
    a.vma.tile_present = 1;
    resv_busy = 1;
    resv_waits = 0;
    wired_at_wait = 0;
    destroy(&a);
    assert(resv_waits == 1 && wired_at_wait == 1 && resv_busy == 0);   /* unwired only after the job ended */
    assert(!wired(busy_pa));

    mk(&b, BASE, 2 * PAGE_SIZE, false);                                 /* bound, VM idle */
    assert(xe_hmm_userptr_populate_range(&b, false) == 0);
    b.vma.tile_present = 1;
    destroy(&b);
    assert(resv_waits == 1 && !wired(busy_pa));

    /* a VM close releases its bound VMAs by design: not counted as userptr-unpin-bound */
    assert(userptr_bound() == bound);
    vm.size = 1ULL << 48;
    mk(&c, BASE, 2 * PAGE_SIZE, false);                                 /* unbound first, other jobs running */
    assert(xe_hmm_userptr_populate_range(&c, false) == 0);
    resv_busy = 1;
    destroy(&c);
    assert(resv_waits == 1 && resv_busy == 1 && !wired(busy_pa));
    resv_busy = 0;
    resv_on_wait = NULL;
    mk(&b, BASE, 2 * PAGE_SIZE, false);
    assert(xe_hmm_userptr_populate_range(&b, false) == 0);
    b.vma.tile_present = 1;
    destroy(&b);
    assert(userptr_bound() == bound + 1);
    quiescent();
}

/*
 * An unbind still queued when the VM closes: unbind_op_commit cleared tile_present when the unbind was committed, the
 * close killed the bind queue before the page-table job ran, and the cancelled job's fence then ran
 * xe_vma_destroy_late. The PTEs are still there and the client's last jobs are still on the engines, so the pages
 * stay wired until those jobs have ended. With the VM idle, or with the VM open (the unbind did run), the release
 * is immediate.
 */
static void close_unbound(void)
{
    struct xe_userptr_vma a, b, c;
    resv_on_wait = on_wait;
    mk(&a, BASE, 2 * PAGE_SIZE, false);
    assert(xe_hmm_userptr_populate_range(&a, false) == 0);
    busy_pa = rec(BASE)->phys_addr;
    vm.size = 0;                                                        /* xe_vm_close */
    resv_busy = 1;
    resv_waits = 0;
    wired_at_wait = 0;
    destroy(&a);
    assert(resv_waits == 1 && wired_at_wait == 1 && resv_busy == 0);   /* unwired only after the jobs ended */
    assert(!wired(busy_pa));
    assert(nmx_userptr_closed[0] == 1 && nmx_userptr_closed[1] == 1);

    mk(&b, BASE, 2 * PAGE_SIZE, false);                                 /* closed, nothing running */
    assert(xe_hmm_userptr_populate_range(&b, false) == 0);
    destroy(&b);
    assert(resv_waits == 1 && !wired(busy_pa));
    assert(nmx_userptr_closed[0] == 2 && nmx_userptr_closed[1] == 1);

    vm.size = 1ULL << 48;
    mk(&c, BASE, 2 * PAGE_SIZE, false);                                 /* open VM: the unbind ran */
    assert(xe_hmm_userptr_populate_range(&c, false) == 0);
    resv_busy = 1;
    destroy(&c);
    assert(resv_waits == 1 && resv_busy == 1 && !wired(busy_pa));
    assert(nmx_userptr_closed[0] == 2 && nmx_userptr_closed[1] == 1);
    resv_busy = 0;
    resv_on_wait = NULL;
    quiescent();
}

/* Segment descriptions are per offset, independent of the production walk. */
static unsigned segment_shape, segment_queries;

uint64_t iomd_segment(uint64_t addr, uint64_t off, uint64_t *len)
{
    const uint64_t pa = PA_BIAS + addr + off;
    ++segment_queries;
    *len = PAGE_SIZE;
    if (!segment_shape)
        return pa;
    if (off == 0) {
        *len = (segment_shape == 5 ? 4 : 2) * PAGE_SIZE;
        return pa;
    }
    if (off == 2 * PAGE_SIZE) {
        if (segment_shape == 2)
            return 0;  /* no physical address returned after an initial valid run */
        if (segment_shape == 3) {
            *len = PAGE_SIZE - 1;
            return pa;
        }
        if (segment_shape == 4)
            return pa + 1;
        *len = 3 * PAGE_SIZE + 31;  /* clip to the requested range */
        return pa + 8 * PAGE_SIZE;
    }
    assert(!"unexpected segment query");
    return 0;
}

static void physical_runs(void)
{
    uint64_t phys[5] = {0, 0, 0, 0, UINT64_MAX};
    void *handle = NULL;
    segment_shape = 5;
    segment_queries = 0;
    assert(nmx_xnu_user_wire(NULL, BASE, 4, 1, phys, &handle) == 0);
    assert(handle != NULL && segment_queries == 1);
    for (size_t i = 0; i < 4; ++i)
        assert(phys[i] == PA_BIAS + BASE + i * PAGE_SIZE);
    assert(phys[4] == UINT64_MAX);
    nmx_xnu_user_unwire(handle);
    quiescent();

    segment_shape = 1;
    segment_queries = 0;
    assert(nmx_xnu_user_wire(NULL, BASE, 4, 1, phys, &handle) == 0);
    assert(handle != NULL && segment_queries == 2);
    assert(phys[0] == PA_BIAS + BASE && phys[1] == PA_BIAS + BASE + PAGE_SIZE);
    assert(phys[2] == PA_BIAS + BASE + 10 * PAGE_SIZE && phys[3] == PA_BIAS + BASE + 11 * PAGE_SIZE);
    assert(phys[4] == UINT64_MAX);
    nmx_xnu_user_unwire(handle);
    quiescent();

    for (segment_shape = 2; segment_shape <= 4; ++segment_shape) {
        segment_queries = 0;
        assert(nmx_xnu_user_wire(NULL, BASE, 4, 1, phys, &handle) == EFAULT);
        assert(handle == NULL && segment_queries == 2);
        quiescent();
    }
    segment_shape = 0;
}

int main(int argc, char **argv)
{
#ifdef EDITED
    /* the registry's table covers 64 GiB; the user pages here (PA_BIAS) lie above it, in the hash. Its own arrays
     * live until unload, so the allocation count starts after them. */
    assert(reg_init(0x1000000) == 0);
    live_allocs = 0;
#endif
    const char *only = argc > 1 ? argv[1] : "all";
    if (strcmp(only, "close-busy") == 0) {
        close_busy();
    } else if (strcmp(only, "close-unbound") == 0) {
        close_unbound();
    } else if (strcmp(only, "record-fault-alone") == 0) {
        record_fault_alone();
    } else if (strcmp(only, "record-fault-shared") == 0) {
        record_fault_shared();
    } else if (strcmp(only, "read-only-mapping") == 0) {
        read_only_mapping();
    } else {
        bind_unbind();
        shared_pages(1);
        shared_pages(0);
        read_only();
        read_only_mapping();
        fault(&F.wire_efault, -EFAULT);
        fault(&F.alloc_fail, -ENOMEM);
        fault(&F.sg_fail, -ENOMEM);
        fault(&F.dma_fail, -ENOMEM);
        fault(&F.dma_empty, -EIO);
        fault(&F.intr, -EINTR);
        process_gone();
        destroyed();
        close_busy();
        close_unbound();
        record_fault_alone();
        record_fault_shared();
#ifdef EDITED
        batch_churn();
        registry_allocation_paths();
        registry_retry();
        physical_runs();
#endif
    }
    printf("userptr pin %s PASS\n", only);
    return 0;
}
