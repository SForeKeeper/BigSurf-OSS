// SPDX-License-Identifier: MIT
/*
 * #880 E-BO-WB-NO-CCS: xe_bo_move and xe_bo_needs_ccs_pages (vendor/linux-6.14/drivers/gpu/drm/xe/xe_bo.c, with or
 * without the fork edits) and TTM's ttm_bo_vm_fault_idle (vendor/drm-kmod/drivers/gpu/drm/ttm/ttm_bo_vm.c), compiled
 * against doubles of what they call. tools/tests/test_xe_bo_ccs.py pastes them in at ACTUAL_XE_BO and ACTUAL_TTM_VM.
 *
 * The device is an integrated GPU of graphics version 20 with flat CCS (LNL). A user BO is taken through its life
 * as TTM drives it: created into XE_PL_TT with its pages populated, mapped (the first CPU fault, taken with the
 * flags NMX_DRM_IOCTL_MMAP's populate uses: write, no retry), evicted to system memory and brought back. The doubles
 * count the migrate jobs the moves issue, the fences they leave in the reservation object, and the times a caller
 * had to sleep on a fence the GPU had not signalled. A sleep signals what it waited for.
 * glue/xe/bsxe_wait.c (#880 E-BO-WAIT, pasted in at ACTUAL_BSXE_WAIT) runs on a clock that only a sleep advances,
 * by SLEEP_NS: its map-kernel-fence row and its clear counts are the last line of a life.
 * Usage: test wb | wc | pages. Output: one "key=value ..." line per step.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef unsigned int vm_fault_t;
#define __iomem
#define unlikely(x) (x)
#define BIT(n) (1u << (n))
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#ifndef EMULTIHOP
#define EMULTIHOP 72
#endif
#define ERESTARTSYS 512
#define MAX_SCHEDULE_TIMEOUT 0x7fffffffffffffffL
#define PAGE_SHIFT 12
#define XE_BO_INVALID_OFFSET (~0ul)

#define XE_PL_SYSTEM 0
#define XE_PL_TT 1
#define XE_PL_VRAM0 2
#define XE_PL_VRAM1 3
#define XE_PL_STOLEN 4
#define TTM_PL_FLAG_TEMPORARY BIT(2)
#define TTM_TT_FLAG_SWAPPED BIT(0)
#define TTM_TT_FLAG_ZERO_ALLOC BIT(1)
#define XE_BO_FLAG_USER BIT(0)
#define XE_BO_FLAG_SYSTEM BIT(1)
#define XE_BO_FLAG_VRAM0 BIT(2)
#define DRM_XE_GEM_CPU_CACHING_WB 1
#define DRM_XE_GEM_CPU_CACHING_WC 2
#define XE_MIGRATE_CLEAR_FLAG_BO_DATA BIT(0)
#define XE_MIGRATE_CLEAR_FLAG_CCS_DATA BIT(1)
#define XE_MIGRATE_CLEAR_FLAG_FULL (XE_MIGRATE_CLEAR_FLAG_BO_DATA | XE_MIGRATE_CLEAR_FLAG_CCS_DATA)
#define FAULT_FLAG_WRITE BIT(0)
#define FAULT_FLAG_ALLOW_RETRY BIT(2)
#define FAULT_FLAG_RETRY_NOWAIT BIT(3)
#define FAULT_FLAG_TRIED BIT(5)
#define VM_FAULT_SIGBUS 0x0002
#define VM_FAULT_NOPAGE 0x0100
#define VM_FAULT_RETRY 0x0400

enum dma_resv_usage { DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ, DMA_RESV_USAGE_BOOKKEEP };
enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_kernel, ttm_bo_type_sg };

struct dma_fence_ops { unsigned kind; };
static const struct dma_fence_ops dma_fence_array_ops = { 1 }, invalidation_fence_ops = { 2 };
struct dma_fence {
	bool signaled;
	enum dma_resv_usage usage;
	u64 context, seqno, delay, timestamp;
	const struct dma_fence_ops *ops;
	unsigned long flags;
	int wait_error, error;
	bool times_out;
};
/* PT trace layout */
struct xe_gt_tlb_invalidation_fence {
	struct bsxe_pt_trace *bsxe_pt;
	struct dma_fence base;
	u64 invalidation_time, bsxe_request_time;
	int seqno;
	unsigned char bsxe_origin_gt;
};
#define DMA_FENCE_FLAG_TIMESTAMP_BIT 1
#define test_bit(bit, word) (((*(word)) >> (bit)) & 1)
#define ktime_to_ns(t) (t)
#define READ_ONCE(value) (value)
// ACTUAL_FAULT_OBJECT
struct dma_resv { struct dma_fence *fences[8]; unsigned int count; u64 bsxe_kernel_context, bsxe_kernel_seqno; long bsxe_kernel_site; };
struct drm_gem_object { u64 size; struct dma_resv *resv; struct dma_resv _resv; };
struct ttm_resource { u32 mem_type; unsigned long start; };
struct ttm_place { unsigned int fpfn, lpfn; u32 mem_type, flags; };
struct ttm_tt { u32 page_flags; bool populated; };
struct ttm_device { int unused; };
struct ttm_operation_ctx { int unused; };
struct ttm_buffer_object {
	struct drm_gem_object base;
	struct ttm_device *bdev;
	struct ttm_resource *resource;
	struct ttm_tt *ttm;
	enum ttm_bo_type type;
};
struct iosys_map { void *vaddr; };
struct xe_migrate { int unused; };
struct xe_tile { struct xe_migrate *migrate; };
struct xe_mem_region { char *mapping; };
struct xe_device {
	struct { bool is_dgfx, has_flat_ccs; int graphics_ver; } info;
	struct xe_tile tiles[1];
	struct { int unused; } drm;
	struct ttm_device ttm;
};
struct xe_bo {
	struct ttm_buffer_object ttm;
	u32 flags;
	struct xe_tile *tile;
	bool ccs_cleared;
	u16 cpu_caching;
	struct ttm_place *placements;
	struct iosys_map vmap;
};
struct mm_struct { int unused; };
struct vm_area_struct { struct mm_struct *vm_mm; };
struct vm_fault { unsigned int flags; struct vm_area_struct *vma; };

#define ttm_to_xe_device(b) container_of(b, struct xe_device, ttm)
#define ttm_to_xe_bo(b) container_of(b, struct xe_bo, ttm)
#define xe_bo_device(bo) ttm_to_xe_device((bo)->ttm.bdev)
#define IS_DGFX(xe) ((xe)->info.is_dgfx)
#define GRAPHICS_VER(xe) ((xe)->info.graphics_ver)
#define xe_device_has_flat_ccs(xe) ((xe)->info.has_flat_ccs)
#define xe_assert(xe, cond) assert(cond)
#define drm_WARN_ON(drm, cond) assert(!(cond))
#define XE_WARN_ON(cond) (cond)
#define trace_xe_bo_move(bo, new_type, old_type, lacks_source) ((void)0)
#define fault_flag_allow_retry_first(f) (((f) & FAULT_FLAG_ALLOW_RETRY) && !((f) & FAULT_FLAG_TRIED))

/* ---- what the run counts */
static unsigned int clears, clear_flags, copies, kernel_fences, sleeps, pm_gets, pm_puts;
#define SLEEP_NS 23400000ULL
static uint64_t clock_ns;
static int caller_pid = 201;
static uint64_t caller_tid = 1001;
int proc_selfpid(void) { return caller_pid; }
void *bsxe_wait_thread(void) __asm("_current_thread");
uint64_t bsxe_wait_tid(void *) __asm("_thread_tid");
void *bsxe_wait_thread(void) { return &caller_tid; }
uint64_t bsxe_wait_tid(void *t) { return *(uint64_t *)t; }
int bsxe_gpu_stats = 1;
static unsigned clock_reads;
uint64_t mach_absolute_time(void) { clock_reads++; return clock_ns; }
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }
static struct dma_fence fence_pool[8];
static unsigned int fences_made;

static void unexpected(const char *what)
{
	printf("unexpected call: %s\n", what);
	exit(2);
}

static bool ttm_tt_is_populated(struct ttm_tt *tt) { return tt->populated; }
static bool mem_type_is_vram(u32 t) { return t == XE_PL_VRAM0 || t == XE_PL_VRAM1; }
static bool resource_is_vram(struct ttm_resource *res) { return mem_type_is_vram(res->mem_type); }
static struct xe_migrate *mem_type_to_migrate(struct xe_device *xe, u32 t) { unexpected("mem_type_to_migrate"); return NULL; }
static struct xe_mem_region *res_to_mem_region(struct ttm_resource *res) { unexpected("res_to_mem_region"); return NULL; }
static void iosys_map_set_vaddr_iomem(struct iosys_map *map, void *addr) { map->vaddr = addr; }
static int xe_tt_map_sg(struct ttm_tt *tt) { return 0; }
static void xe_tt_unmap_sg(struct ttm_tt *tt) { }
static void ttm_bo_move_null(struct ttm_buffer_object *bo, struct ttm_resource *new_mem) { bo->resource = new_mem; }
static int ttm_bo_move_memcpy(struct ttm_buffer_object *bo, struct ttm_operation_ctx *ctx, struct ttm_resource *m) { unexpected("ttm_bo_move_memcpy"); return 0; }
static int xe_bo_move_dmabuf(struct ttm_buffer_object *bo, struct ttm_resource *m) { unexpected("xe_bo_move_dmabuf"); return 0; }
static int xe_bo_move_notify(struct xe_bo *bo, const struct ttm_operation_ctx *ctx) { return 0; }
static bool xe_bo_is_pinned(struct xe_bo *bo) { return false; }
static bool xe_bo_is_user(struct xe_bo *bo) { return bo->flags & XE_BO_FLAG_USER; }
static int xe_bo_vmap(struct xe_bo *bo) { unexpected("xe_bo_vmap"); return 0; }
static bool xe_rpm_reclaim_safe(const struct xe_device *xe) { return true; }
static void xe_pm_runtime_get(struct xe_device *xe) { pm_gets++; }
static void xe_pm_runtime_get_noresume(struct xe_device *xe) { pm_gets++; }
static void xe_pm_runtime_put(struct xe_device *xe) { pm_puts++; }
static void dma_fence_put(struct dma_fence *f) { }
static long dma_fence_wait(struct dma_fence *f, bool intr) { unexpected("dma_fence_wait"); return 0; }
static void drm_gem_object_get(struct drm_gem_object *o) { }
static void drm_gem_object_put(struct drm_gem_object *o) { }
static void mmap_read_unlock(struct mm_struct *mm) { }
static void dma_resv_unlock(struct dma_resv *r) { }

static struct dma_fence *new_fence(void)
{
	assert(fences_made < 8);
	return &fence_pool[fences_made++];
}

static void dma_resv_add_fence(struct dma_resv *r, struct dma_fence *f, enum dma_resv_usage usage)
{
	assert(r->count < 8);
	f->usage = usage;
	r->fences[r->count++] = f;
	if (usage == DMA_RESV_USAGE_KERNEL)
		kernel_fences++;
}

static bool dma_resv_test_signaled(struct dma_resv *r, enum dma_resv_usage usage)
{
	for (unsigned int i = 0; i < r->count; i++)
		if (r->fences[i]->usage <= usage && !r->fences[i]->signaled)
			return false;
	return true;
}

/* a wait that finds an unsignalled fence is a sleep until the GPU has run that job */
static long dma_resv_wait_timeout(struct dma_resv *r, enum dma_resv_usage usage, bool intr, long timeout)
{
	if (!dma_resv_test_signaled(r, usage)) {
		sleeps++;
		clock_ns += SLEEP_NS;
	}
	for (unsigned int i = 0; i < r->count; i++)
		if (r->fences[i]->usage <= usage)
			r->fences[i]->signaled = true;
	return 1;
}

// ACTUAL_FAULT_LAYOUT
struct dma_resv_iter { struct dma_resv *r; enum dma_resv_usage usage; unsigned i; };
#define dma_resv_iter_begin(c,rp,u) (*(c)=(struct dma_resv_iter){.r=(rp),.usage=(u)})
#define dma_resv_for_each_fence_unlocked(c,f) for ((c)->i=0;(c)->i<(c)->r->count;(c)->i++) \
    if (((f)=(c)->r->fences[(c)->i])->usage <= (c)->usage && !(f)->signaled)
#define dma_resv_iter_end(c) ((void)(c))
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long timeout)
{
	if (!f->signaled) {
		sleeps++;
		clock_ns += f->delay ? f->delay : SLEEP_NS;
		if (f->wait_error) return f->wait_error;
		if (f->times_out) return 0;
		f->timestamp = clock_ns;
		f->flags |= BIT(DMA_FENCE_FLAG_TIMESTAMP_BIT);
		f->signaled = true;
	}
	return timeout;
}
unsigned long long bsxe_wt_now(void);
// ACTUAL_RESV_WAIT
static bool xe_bo_is_xe_bo(struct ttm_buffer_object *bo) { return true; }
// ACTUAL_BO_CACHING

/* xe_migrate.c: one job on the migrate queue; the fence returned is its scheduler fence */
static struct dma_fence *xe_migrate_clear(struct xe_migrate *m, struct xe_bo *bo, struct ttm_resource *dst, u32 flags)
{
	clears++;
	clear_flags |= flags;
	if (flags & XE_MIGRATE_CLEAR_FLAG_CCS_DATA)
		bo->ccs_cleared = true;   /* xe_migrate_clear's last statement */
	return new_fence();
}

static struct dma_fence *xe_migrate_copy(struct xe_migrate *m, struct xe_bo *src_bo, struct xe_bo *dst_bo,
					 struct ttm_resource *src, struct ttm_resource *dst, bool copy_only_ccs)
{
	copies++;
	return new_fence();
}

/* ttm_bo_util.c: the copy's fence guards the old pages, then the BO has the new resource */
static int ttm_bo_move_accel_cleanup(struct ttm_buffer_object *bo, struct dma_fence *fence, bool evict, bool pipeline,
				     struct ttm_resource *new_mem)
{
	dma_resv_add_fence(bo->base.resv, fence, DMA_RESV_USAGE_KERNEL);
	bo->resource = new_mem;
	return 0;
}

bool xe_bo_needs_ccs_pages(struct xe_bo *bo);

// ACTUAL_BSXE_WAIT

// ACTUAL_XE_BO

// ACTUAL_TTM_VM

static struct xe_migrate migrate;
static struct xe_device lnl = { .info = { .is_dgfx = false, .has_flat_ccs = true, .graphics_ver = 20 },
				.tiles = { { &migrate } } };

static void origin_check(void)
{
	struct dma_fence a = { .context=1, .seqno=7, .delay=9 };
	struct dma_fence b = { .context=2, .seqno=8, .delay=23 };
	struct dma_fence other = { .usage=DMA_RESV_USAGE_BOOKKEEP, .delay=700 };
	struct dma_resv r = { .fences={&a,&other,&b}, .count=3, .bsxe_kernel_context=2, .bsxe_kernel_seqno=8,
		.bsxe_kernel_site=-12345 };
	struct bsxe_fault_fence f = {};
	long ret = bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,999,&f);
	assert(ret==999 && f.calls==2 && f.longest_ticks==23 && f.context==2 && f.seqno==8 && f.site==-12345);
	assert(!other.signaled);
	a.signaled=false;
	memset(&f,0,sizeof(f));
	assert(bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,888,&f)==888 && f.calls==1 && f.site==0);
	/* The shared VM published a later fence. Only the held stale-slot fence identifies its GT and queue interval. */
	struct xe_gt_tlb_invalidation_fence primary = {
		.base = { .ops=&invalidation_fence_ops, .context=99, .seqno=1, .delay=37 },
		.bsxe_origin_gt=0, .seqno=317, .bsxe_request_time=clock_ns+2, .invalidation_time=clock_ns+5,
	};
	r.fences[0]=&primary.base;
	memset(&f,0,sizeof(f));
	assert(bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,888,&f)==888);
	assert(f.calls==1 && f.site==0 && f.tlb_gt==0 && f.tlb_seqno==317 && f.request_ns==primary.bsxe_request_time && !f.status && f.pending_ns==primary.invalidation_time);
	assert(f.signal_ns==f.wait_start+37 && f.ops_offset==(long)&invalidation_fence_ops-(long)&dma_fence_array_ops);
	primary.base.signaled=false;
	primary.base.flags=0;
	primary.base.wait_error=-ERESTARTSYS;
	struct bsxe_pt_trace stale = { .path=BSXE_PT_DEFERRED, .context=109 };
	primary.bsxe_pt=&stale;
	primary.bsxe_origin_gt=1;
	primary.invalidation_time=0;
	primary.seqno=0;
	memset(&f,0,sizeof(f));
	assert(bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,888,&f)==-ERESTARTSYS);
	assert(f.pt.path==BSXE_PT_NONE && !f.pt.context);
	assert(f.calls==1 && f.tlb_gt==1 && !f.tlb_seqno && f.status==-ERESTARTSYS && !f.pending_ns && !f.signal_ns && !other.signaled);
	/* The next actual wait reused the BO and saw a non-TLB fence; it must replace all TLB detail. */
	r.fences[0]=&a;
	a.ops=&dma_fence_array_ops;
	a.error=-EIO;
	a.signaled=false;
	a.delay=50;
	assert(bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,111,&f)==111);
	assert(f.pt.path==BSXE_PT_NONE && !f.pt.context);
	assert(f.calls==2 && f.tlb_gt==-1 && !f.request_ns && !f.tlb_seqno && f.status==-EIO && !f.pending_ns && f.signal_ns==f.wait_start+50 && !f.ops_offset);
	a.signaled=false;
	a.times_out=true;
	memset(&f,0,sizeof(f));
	assert(bsxe_dma_resv_wait(&r,DMA_RESV_USAGE_KERNEL,true,111,&f)==0);
	assert(f.calls==1 && f.status==-ETIMEDOUT && !f.signal_ns && f.tlb_gt==-1);


}

static void user_bo(struct xe_bo *bo, struct xe_device *xe, struct ttm_tt *tt, struct dma_resv *vm_resv, u16 caching)
{
	memset(bo, 0, sizeof(*bo));
	memset(tt, 0, sizeof(*tt));
	bo->ttm.bdev = &xe->ttm;
	bo->ttm.type = ttm_bo_type_device;
	bo->ttm.base.resv = vm_resv;                 /* a VM-private BO shares the VM's reservation object */
	bo->flags = XE_BO_FLAG_USER | XE_BO_FLAG_SYSTEM;
	bo->cpu_caching = caching;
	tt->page_flags = TTM_TT_FLAG_ZERO_ALLOC;
}

static void step(const char *name, int rc)
{
	if (caller_pid == 201) printf("%s rc=%d clears=%u clear-flags=%u copies=%u kernel-fences=%u sleeps=%u pm=%d\n", name, rc, clears,
	       clear_flags, copies, kernel_fences, sleeps, (int)pm_gets - (int)pm_puts);
	clears = clear_flags = copies = kernel_fences = sleeps = 0;
}

static int life(u16 caching)
{
	struct dma_resv vm_resv = { 0 };
	struct ttm_tt tt;
	struct xe_bo bo;
	struct ttm_operation_ctx ctx = { 0 };
	struct ttm_place hop = { 0 };
	struct ttm_resource in_tt = { XE_PL_TT, 0 }, in_sys = { XE_PL_SYSTEM, 0 }, back = { XE_PL_TT, 0 };
	struct mm_struct mm = { 0 };
	struct vm_area_struct vma = { &mm };
	struct vm_fault vmf = { FAULT_FLAG_WRITE, &vma };   /* nmx_linux_cdev.c umap_populate */

	user_bo(&bo, &lnl, &tt, &vm_resv, caching);

	/* DRM_IOCTL_XE_GEM_CREATE: ttm_bo_handle_move_mem creates and populates the tt, then calls the driver's move */
	bo.ttm.ttm = &tt;
	tt.populated = true;
	int rc = xe_bo_move(&bo.ttm, false, &ctx, &in_tt, &hop);
	if (bo.ttm.resource != &in_tt)
		return 1;
	step("create", rc);

	/* NMX_DRM_IOCTL_MMAP: the fault handler's wait for the BO to be idle, once per populate */
	step("map", (int)ttm_bo_vm_fault_idle(&bo.ttm, &vmf));

	/* memory pressure: out to system memory, and back for the next use */
	rc = xe_bo_move(&bo.ttm, true, &ctx, &in_sys, &hop);
	if (bo.ttm.resource != &in_sys)
		return 1;
	step("evict", rc);
	rc = xe_bo_move(&bo.ttm, false, &ctx, &back, &hop);
	if (bo.ttm.resource != &back)
		return 1;
	step("restore", rc);
	return 0;
}

/* xe_bo_needs_ccs_pages over the BOs a device can hold; also sizes the tt's CCS backup pages (xe_ttm_tt_create) */
static int pages(void)
{
	static const struct { const char *name; bool dgfx, flat; int ver; enum ttm_bo_type type; u32 flags; u16 caching; } rows[] = {
		{ "lnl-user-wb", false, true, 20, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_SYSTEM, DRM_XE_GEM_CPU_CACHING_WB },
		{ "lnl-user-wc", false, true, 20, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_SYSTEM, DRM_XE_GEM_CPU_CACHING_WC },
		{ "lnl-kernel", false, true, 20, ttm_bo_type_kernel, XE_BO_FLAG_SYSTEM, 0 },
		{ "mtl-user-wb", false, false, 12, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_SYSTEM, DRM_XE_GEM_CPU_CACHING_WB },
		{ "dg2-vram-wc", true, true, 12, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_VRAM0, DRM_XE_GEM_CPU_CACHING_WC },
		{ "dg2-system-wb", true, true, 12, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_SYSTEM, DRM_XE_GEM_CPU_CACHING_WB },
		{ "bmg-vram-wc", true, true, 20, ttm_bo_type_device, XE_BO_FLAG_USER | XE_BO_FLAG_VRAM0, DRM_XE_GEM_CPU_CACHING_WC },
	};
	for (unsigned int i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		struct xe_device xe = { .info = { rows[i].dgfx, rows[i].flat, rows[i].ver } };
		struct xe_bo bo = { .ttm = { .bdev = &xe.ttm, .type = rows[i].type }, .flags = rows[i].flags,
				    .cpu_caching = rows[i].caching };
		printf("%s ccs-pages=%d\n", rows[i].name, (int)xe_bo_needs_ccs_pages(&bo));
	}
	return 0;
}

/* what debug.bigsurfxe_waits would read after one life */
static int waits(int rc)
{
	unsigned long long head[3], row[5];

	bsxe_wt_head(head);
	bsxe_wt_read(BSXE_WT_MAP_KFENCE, row);
	printf("waits clears-wb=%llu clears-other=%llu kfence-count=%llu kfence-ns=%llu kfence-over-8ms=%llu\n", head[0],
	       head[1], row[0], row[1], row[4]);
	if (row[0]) {
		const uint64_t first_begin = wt_fences.events[0].begin;
		const uint64_t first_end = wt_fences.events[0].end;
		/* The edited production TTM fault below executes the ordinary sleep for a second caller. */
		caller_tid++;
		caller_pid++;
		const uint64_t call_start = mach_absolute_time();
		if (life(DRM_XE_GEM_CPU_CACHING_WC)) return 1;
		const uint64_t call_end = mach_absolute_time();
		if (wt_fences.written != 2 || wt_fences.events[0].pid != 201 || wt_fences.events[0].tid != 1001 ||
		    wt_fences.events[1].pid != 202 || wt_fences.events[1].tid != 1002 ||
		    first_begin >= first_end || first_end > call_start || wt_fences.events[1].begin < call_start ||
		    wt_fences.events[1].end > call_end || wt_fences.events[1].end - wt_fences.events[1].begin != SLEEP_NS)
			return 1;
	}
	return rc;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "off")) {
		bsxe_gpu_stats = 0;
		int rc = life(DRM_XE_GEM_CPU_CACHING_WC);
		unsigned long long row[5];
		bsxe_wt_read(BSXE_WT_MAP_KFENCE, row);
		assert(!rc && clock_ns == 2 * SLEEP_NS && !clock_reads && !row[0] && !wt_fences.written);
		return rc;
	}
	if (argc==2 && !strcmp(argv[1],"origin")) { origin_check(); return 0; }
	if (argc == 2 && !strcmp(argv[1], "wb"))
		return waits(life(DRM_XE_GEM_CPU_CACHING_WB));
	if (argc == 2 && !strcmp(argv[1], "wc"))
		return waits(life(DRM_XE_GEM_CPU_CACHING_WC));
	if (argc == 2 && !strcmp(argv[1], "pages"))
		return pages();
	return 64;
}
