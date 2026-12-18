// SPDX-License-Identifier: MIT
/*
 * #741: the DSB buffers of each pipe are kept across commits. drm-kmod's intel_dsb_prepare and intel_dsb_cleanup
 * (intel_dsb.c, fork edit E-DISP-DSBPOOL), xe's intel_dsb_buffer_create and intel_dsb_buffer_cleanup
 * (xe/display/xe_dsb_buffer.c), intel_crtc_destroy (intel_crtc.c, E-DISP-DSBPOOL-FREE) and
 * glue/display/bsxe_dsb_pool.c, cut in by tools/tests/test_xe_kms.py, on a buffer object double that counts the xnu
 * memory calls behind xe_bo_create_pin_map (nmx_xnu_mem_alloc, the kernel mapping) and xe_bo_unpin_map_no_vm
 * (nmx_xnu_unmap, nmx_xnu_mem_free).
 *
 * Commits run on the joined pipes B and C in the nonblocking order of intel_atomic_commit_tail: commit k prepares
 * its DSBs while commit k-1's are still executing and commit k-2's still wait for their cleanup work.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PAGE_ALIGN(x) (((x) + 4095u) & ~(size_t)4095u)
#define ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define GFP_KERNEL 0
#define ENOMEM 12

/* ------------------------------------------------------------------------------------------- doubles */
typedef struct { int v; } atomic_t;
static int atomic_cmpxchg(atomic_t *a, int old, int new_)
{
	__atomic_compare_exchange_n(&a->v, &old, new_, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return old;
}
static void atomic_set(atomic_t *a, int v) { __atomic_store_n(&a->v, v, __ATOMIC_SEQ_CST); }
#define smp_mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)

static int live_allocs;
static void *kzalloc(size_t n, int gfp) { (void)gfp; live_allocs++; return calloc(1, n); }
static void kfree(void *p) { if (p) live_allocs--; free(p); }

/* The xnu memory calls of the shim: a buffer object is allocated and mapped, unmapped and freed. */
static int xnu_calls, live_bos;
struct xe_bo {
	size_t size;
	bool held;		/* an intel_dsb owns it (prepare .. cleanup) */
	bool executing;		/* its DSB was committed and not yet waited for */
};
struct xe_tile { int id; };
struct xe_device { struct xe_tile root; };
struct drm_device { struct xe_device *xe; };
static struct xe_tile *xe_device_get_root_tile(struct xe_device *xe) { return &xe->root; }
#define to_xe_device(dev) ((dev)->xe)
#define XE_BO_FLAG_VRAM_IF_DGFX(t) 0
#define XE_BO_FLAG_SCANOUT 1
#define XE_BO_FLAG_GGTT 2
enum { ttm_bo_type_kernel };
static struct xe_bo *xe_bo_create_pin_map(struct xe_device *xe, struct xe_tile *tile, void *vm, size_t size,
					  int type, unsigned int flags)
{
	(void)xe; (void)tile; (void)vm; (void)type; (void)flags;
	struct xe_bo *bo = calloc(1, sizeof(*bo));
	if (!bo)
		return ERR_PTR(-ENOMEM);
	bo->size = size;
	xnu_calls += 2;		/* nmx_xnu_mem_alloc, nmx_xnu_map_pages */
	live_bos++;
	return bo;
}
static void xe_bo_unpin_map_no_vm(struct xe_bo *bo)
{
	CHECK(!bo->held && !bo->executing);
	xnu_calls += 2;		/* nmx_xnu_unmap, nmx_xnu_mem_free */
	live_bos--;
	free(bo);
}
struct i915_vma { struct xe_bo *bo; };

/* intel_dsb_buffer.h */
struct intel_crtc;
struct intel_dsb_buffer {
	u32 *cmd_buf;
	struct i915_vma *vma;
	size_t buf_size;
};
bool intel_dsb_buffer_create(struct intel_crtc *crtc, struct intel_dsb_buffer *dsb_buf, size_t size);
void intel_dsb_buffer_cleanup(struct intel_dsb_buffer *dsb_buf);

/* display */
struct drm_crtc { struct { int id; } base; const char *name; struct drm_device *dev; };
struct pm_qos_request { int n; };
struct intel_crtc { struct drm_crtc base; int pipe; struct pm_qos_request vblank_pm_qos; };
#define to_intel_crtc(c) ((struct intel_crtc *)(c))
static void cpu_latency_qos_remove_request(struct pm_qos_request *q) { (void)q; }
static void drm_crtc_cleanup(struct drm_crtc *c) { (void)c; }
struct runtime_pm { int refs; };
struct drm_i915_private { struct drm_device drm; struct runtime_pm runtime_pm;
			  struct { struct { bool enable_dsb; } params; } display; };
static struct drm_i915_private i915_dev;
#define to_i915(dev) (&i915_dev)
#define HAS_DSB(i915) true
typedef long intel_wakeref_t;
static intel_wakeref_t intel_runtime_pm_get(struct runtime_pm *r) { return ++r->refs; }
static void intel_runtime_pm_put(struct runtime_pm *r, intel_wakeref_t w) { (void)w; r->refs--; }
#define drm_info_once(drm, ...) do { (void)(drm); } while (0)
struct intel_atomic_state { struct { struct drm_device *dev; } base; };
enum intel_dsb_id { INTEL_DSB_0, INTEL_DSB_1 };
static u32 dsb_chicken(struct intel_atomic_state *s, struct intel_crtc *c) { (void)s; (void)c; return 0; }
static int dsb_dewake_scanline_start(struct intel_atomic_state *s, struct intel_crtc *c) { (void)s; (void)c; return 0; }
static int dsb_scanline_to_hw(struct intel_atomic_state *s, struct intel_crtc *c, int l) { (void)s; (void)c; return l; }

/* ------------------------------------------------------------------------------------------- production code */
void bsxe_dsb_pool_release(int pipe);
// ACTUAL_DSB_STRUCT
// ACTUAL_DSB_PREPARE
// ACTUAL_DSB_BUFFER
// ACTUAL_POOL
// ACTUAL_CRTC_DESTROY

/* ------------------------------------------------------------------------------------------- tests */
static struct intel_dsb *prepare(struct intel_atomic_state *state, struct intel_crtc *crtc, unsigned int cmds)
{
	struct intel_dsb *dsb = intel_dsb_prepare(state, crtc, INTEL_DSB_0, cmds);

	CHECK(dsb != NULL);
	if (!dsb)
		return NULL;
	struct xe_bo *bo = dsb->dsb_buf.vma->bo;
	CHECK(!bo->held);		/* never a buffer another commit still holds */
	CHECK(!bo->executing);		/* never a buffer a DSB engine still runs */
	CHECK(bo->size >= PAGE_ALIGN(ALIGN(cmds * 8, CACHELINE_BYTES)));
	bo->held = true;
	return dsb;
}

static void cleanup(struct intel_dsb *dsb)
{
	if (!dsb)
		return;
	CHECK(!dsb->dsb_buf.vma->bo->executing);
	dsb->dsb_buf.vma->bo->held = false;
	intel_dsb_cleanup(dsb);
}

#define COMMITS 200
#define WARM 3

int main(void)
{
	struct xe_device xe = { { 0 } };
	struct drm_device *dev = &i915_dev.drm;
	struct intel_atomic_state state = { { dev } };
	struct intel_crtc *crtc[2];
	struct intel_dsb *dsb[COMMITS][2] = { { 0 } };
	int warm_calls = 0;

	i915_dev.drm.xe = &xe;
	i915_dev.display.params.enable_dsb = true;
	for (int c = 0; c < 2; c++) {
		crtc[c] = kzalloc(sizeof(*crtc[c]), GFP_KERNEL);
		crtc[c]->base.dev = dev;
		crtc[c]->base.name = c ? "pipe C" : "pipe B";
		crtc[c]->pipe = 1 + c;
	}

	/* intel_atomic_commit_tail of a plain flip on B and C: dsb_commit with 1024 commands (8 KiB) */
	for (int k = 0; k < COMMITS; k++) {
		if (k == WARM)
			warm_calls = xnu_calls;
		for (int c = 0; c < 2; c++)
			dsb[k][c] = prepare(&state, crtc[c], 1024);	/* commit k-1 still executing */
		for (int c = 0; c < 2 && k >= 1; c++)
			if (dsb[k - 1][c])
				dsb[k - 1][c]->dsb_buf.vma->bo->executing = false;	/* k-1's intel_dsb_wait */
		for (int c = 0; c < 2 && k >= 2; c++)
			cleanup(dsb[k - 2][c]);		/* k-2's cleanup work */
		for (int c = 0; c < 2; c++)
			if (dsb[k][c])
				dsb[k][c]->dsb_buf.vma->bo->executing = true;	/* intel_dsb_commit */
	}
	printf("steady xnu calls after warm-up: %d\n", xnu_calls - warm_calls);
	CHECK(xnu_calls - warm_calls == 0);	/* warm-up: no xnu memory call per commit */
	for (int c = 0; c < 2; c++) {
		dsb[COMMITS - 1][c]->dsb_buf.vma->bo->executing = false;
		cleanup(dsb[COMMITS - 2][c]);
		cleanup(dsb[COMMITS - 1][c]);
	}

	/* the pool runs dry: six DSBs held at once on pipe B allocate past the kept ones */
	struct intel_dsb *many[6];
	int before = xnu_calls;
	for (int i = 0; i < 6; i++)
		many[i] = prepare(&state, crtc[0], 1024);
	CHECK(xnu_calls > before);
	/* a larger request does not take a smaller kept buffer */
	struct intel_dsb *big = prepare(&state, crtc[1], 2048);
	CHECK(big && big->dsb_buf.vma->bo->size == 16384);
	for (int i = 0; i < 6; i++)
		cleanup(many[i]);
	cleanup(big);

	/* teardown: drm_mode_config_cleanup destroys the CRTCs, which free their kept buffers */
	for (int c = 0; c < 2; c++)
		intel_crtc_destroy(&crtc[c]->base);
	printf("live buffer objects after teardown: %d, live allocations: %d\n", live_bos, live_allocs);
	CHECK(live_bos == 0);
	CHECK(live_allocs == 0);
	CHECK(i915_dev.runtime_pm.refs == 0);

	if (fails) {
		printf("dsb pool FAILED (%d)\n", fails);
		return 1;
	}
	printf("dsb pool PASS\n");
	return 0;
}
