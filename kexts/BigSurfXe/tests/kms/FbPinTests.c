// SPDX-License-Identifier: MIT
/*
 * #108 R2: a scanout framebuffer's GGTT binding across flips. Linux's xe display pin and unpin
 * (vendor/linux-6.14/drivers/gpu/drm/xe/display/xe_fb_pin.c __xe_pin_fb_vma_ggtt, __xe_unpin_fb_vma) and the
 * bridge's one bind per framebuffer (glue/xe/bsxe_kms_fb.c bsxe_kms_ggtt_bind), cut in by tools/tests/test_xe_kms.py,
 * on a GGTT double that counts PTE writes and node inserts and removals.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t ktime_t;

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define XE_PAGE_SIZE 4096u
#define SZ_64K 0x10000u
#define XE_GGTT_FLAGS_64K 1
#define XE_CACHE_NONE 0
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))

/* ------------------------------------------------------------------------------------------- doubles */
struct mutex { int held; };
static int mutex_lock_interruptible(struct mutex *m) { if (m->held) return -EDEADLK; m->held = 1; return 0; }
static void mutex_lock(struct mutex *m) { m->held = 1; }
static void mutex_unlock(struct mutex *m) { m->held = 0; }
#define DEFINE_MUTEX(n) struct mutex n = { 0 }
static ktime_t now_ns;
static ktime_t ktime_get(void) { return now_ns += 1000; }
static int64_t ktime_to_ns(ktime_t t) { return t; }
static ktime_t ktime_sub(ktime_t a, ktime_t b) { return a - b; }

struct xe_tile;
struct xe_ggtt;
struct drm_mm_node { u64 start, size; };
struct xe_ggtt_node { struct xe_ggtt *ggtt; struct drm_mm_node base; };
struct xe_bo;
struct xe_ggtt_pt_ops {
	u64 (*pte_encode_bo)(struct xe_bo *bo, u64 offset, u16 pat_index);
	void (*ggtt_set_pte)(struct xe_ggtt *ggtt, u64 addr, u64 pte);
};
struct xe_ggtt { struct xe_tile *tile; struct mutex lock; unsigned flags; const struct xe_ggtt_pt_ops *pt_ops; u64 next; };
struct xe_tile { u8 id; struct { struct xe_ggtt *ggtt; } mem; };
struct xe_device { struct xe_tile tiles[1]; struct { u16 idx[4]; } pat; };
struct drm_device { struct xe_device *xe; };
struct drm_gem_object { struct drm_device *dev; u64 size; };
struct ttm_buffer_object { struct drm_gem_object base; int pin_count; int reserved; };
struct xe_bo { struct ttm_buffer_object ttm; struct xe_ggtt_node *ggtt_node[1]; u64 size; int validates; };
struct drm_framebuffer { struct drm_device *dev; struct drm_gem_object *obj; };
struct intel_framebuffer { struct drm_framebuffer base; };
enum i915_gtt_view_type { I915_GTT_VIEW_NORMAL, I915_GTT_VIEW_ROTATED };
struct intel_remapped_plane_info { u32 offset, width, height, src_stride, dst_stride; };
struct intel_rotation_info { struct intel_remapped_plane_info plane[2]; };
struct i915_gtt_view { enum i915_gtt_view_type type; struct intel_rotation_info rotated; };
struct i915_vma { struct xe_bo *bo; struct xe_ggtt_node *node; struct xe_bo *dpt; };

static struct xe_device xe_dev;
static struct drm_device drm_dev = { &xe_dev };
static struct xe_ggtt ggtt;
static int pte_writes, inserts, removes, insert_error;
static u64 ptes[64];

static u64 pte_encode(struct xe_bo *bo, u64 offset, u16 pat) { (void)bo; return 0x1000000 + offset + pat; }
static void set_pte(struct xe_ggtt *g, u64 addr, u64 pte) { (void)g; pte_writes++; if (addr / XE_PAGE_SIZE < 64) ptes[addr / XE_PAGE_SIZE] = pte; }
static const struct xe_ggtt_pt_ops ops = { pte_encode, set_pte };

#define gem_to_xe_bo(obj) ((struct xe_bo *)(obj))
#define intel_fb_bo(fb) ((fb)->obj)
#define to_xe_device(dev) ((dev)->xe)
#define xe_bo_device(bo) (&xe_dev)
#define tile_to_xe(t) (&xe_dev)
static struct xe_tile *xe_device_get_root_tile(struct xe_device *xe) { return &xe->tiles[0]; }
static void xe_pm_runtime_get_noresume(struct xe_device *xe) { (void)xe; }
static void xe_pm_runtime_put(struct xe_device *xe) { (void)xe; }
static bool xe_bo_is_vram(struct xe_bo *bo) { (void)bo; return false; }
static struct xe_ggtt_node *xe_ggtt_node_init(struct xe_ggtt *g)
{
	struct xe_ggtt_node *n = calloc(1, sizeof(*n));
	n->ggtt = g;
	return n;
}
static void xe_ggtt_node_fini(struct xe_ggtt_node *n) { free(n); }
static int xe_ggtt_node_insert_locked(struct xe_ggtt_node *n, u64 size, u32 align, u64 flags)
{
	(void)align; (void)flags;
	n->base.start = n->ggtt->next;
	n->base.size = size;
	n->ggtt->next += size;
	inserts++;
	return 0;
}
static bool xe_ggtt_node_allocated(const struct xe_ggtt_node *n) { return n && n->base.size; }
static void xe_ggtt_node_remove(struct xe_ggtt_node *n, bool invalidate)
{
	(void)invalidate;
	removes++;
	free(n);
}
static u32 intel_rotation_info_size(const struct intel_rotation_info *r) { (void)r; return 0; }
static void write_ggtt_rotated(struct xe_bo *bo, struct xe_ggtt *g, u32 *ofs, u32 a, u32 b, u32 c, u32 d, u32 e)
{ (void)bo; (void)g; (void)ofs; (void)a; (void)b; (void)c; (void)d; (void)e; }
static void xe_bo_unpin_map_no_vm(struct xe_bo *bo) { (void)bo; }
static int ttm_bo_reserve(struct ttm_buffer_object *b, bool i, bool n, void *t) { (void)i; (void)n; (void)t; b->reserved = 1; return 0; }
static void ttm_bo_unreserve(struct ttm_buffer_object *b) { b->reserved = 0; }
static void ttm_bo_unpin(struct ttm_buffer_object *b) { b->pin_count--; }
#define kfree free

/* xe_ggtt.c xe_ggtt_insert_bo (the BO's node, written once): the double validates and maps the whole BO */
static int xe_bo_lock(struct xe_bo *bo, bool intr) { (void)intr; bo->ttm.reserved = 1; return 0; }
static void xe_bo_unlock(struct xe_bo *bo) { bo->ttm.reserved = 0; }
static int xe_ggtt_insert_bo(struct xe_ggtt *g, struct xe_bo *bo)
{
	if (insert_error)
		return insert_error;
	CHECK(bo->ttm.reserved);	/* under the BO's lock, as __xe_bo_create_locked inserts */
	bo->validates++;
	bo->ggtt_node[0] = xe_ggtt_node_init(g);
	mutex_lock(&g->lock);
	xe_ggtt_node_insert_locked(bo->ggtt_node[0], bo->size, XE_PAGE_SIZE, 0);
	for (u64 x = 0; x < bo->size; x += XE_PAGE_SIZE)
		g->pt_ops->ggtt_set_pte(g, bo->ggtt_node[0]->base.start + x, pte_encode(bo, x, 2));
	mutex_unlock(&g->lock);
	return 0;
}
/* xe_bo.c:1217-1218 at the BO's destruction */
static void bo_destroy(struct xe_bo *bo)
{
	if (bo->ggtt_node[0] && bo->ggtt_node[0]->base.size)
		xe_ggtt_node_remove(bo->ggtt_node[0], false);
	bo->ggtt_node[0] = NULL;
}

/* the flush timing hook the bind calls (glue/xe/bsxe_ggtt_flush.c) */
static void bsxe_kms_flush_timing(int on, uint64_t *ns, uint32_t *writes) { if (!on) { *ns = 0; *writes = 0; } }
struct bsxe_kms_bind_record { uint32_t count, failed, flush_writes; uint64_t sum_us, max_us, flush_us; };

/* ------------------------------------------------------------------------------------------- the cut code */
// ACTUAL_FB_PIN

DEFINE_MUTEX(bsxe_kms_bind_lock);
static struct bsxe_kms_bind_record bsxe_kms_binds;
// ACTUAL_GGTT_BIND

/* ------------------------------------------------------------------------------------------- tests */
static struct xe_bo *new_bo(u64 size)
{
	struct xe_bo *bo = calloc(1, sizeof(*bo));
	bo->ttm.base.dev = &drm_dev;
	bo->ttm.base.size = size;
	bo->size = size;
	return bo;
}

/* one flip's pin and the next flip's cleanup unpin, as intel_plane_pin_fb / intel_plane_unpin_fb do */
static struct i915_vma *pin(struct intel_framebuffer *fb, struct xe_bo *bo)
{
	static const struct i915_gtt_view normal = { I915_GTT_VIEW_NORMAL, { { { 0 } } } };
	struct i915_vma *vma = calloc(1, sizeof(*vma));
	bo->ttm.pin_count++;
	vma->bo = bo;
	CHECK(__xe_pin_fb_vma_ggtt(fb, &normal, vma, 0) == 0);
	return vma;
}

int main(void)
{
	const u64 size = 16 * XE_PAGE_SIZE;
	xe_dev.tiles[0].mem.ggtt = &ggtt;
	ggtt.tile = &xe_dev.tiles[0];
	ggtt.pt_ops = &ops;
	ggtt.next = 0x1000000;

	/* without a node on the BO (161-164): every flip inserts a node, writes every PTE, and the unpin removes it */
	{
		struct xe_bo *bo = new_bo(size);
		struct intel_framebuffer fb = { { &drm_dev, &bo->ttm.base } };
		pte_writes = inserts = removes = 0;
		for (int flip = 0; flip < 3; flip++)
			__xe_unpin_fb_vma(pin(&fb, bo));
		CHECK(inserts == 3 && pte_writes == 3 * 16 && removes == 3);
		bo_destroy(bo);
		free(bo);
	}
	/* 165: the framebuffer's bind gives the BO its node once; flips reuse it, write nothing, remove nothing */
	{
		struct xe_bo *bo = new_bo(size);
		struct intel_framebuffer fb = { { &drm_dev, &bo->ttm.base } };
		pte_writes = inserts = removes = 0;
		bsxe_kms_ggtt_bind(&bo->ttm.base);
		CHECK(bo->ggtt_node[0] && inserts == 1 && pte_writes == 16 && !bo->ttm.reserved);
		CHECK(bsxe_kms_binds.count == 1 && bsxe_kms_binds.failed == 0);
		const u64 start = bo->ggtt_node[0]->base.start;
		for (int flip = 0; flip < 100; flip++) {
			struct i915_vma *vma = pin(&fb, bo);
			CHECK(vma->node == bo->ggtt_node[0] && vma->node->base.start == start);
			__xe_unpin_fb_vma(vma);
		}
		CHECK(inserts == 1 && pte_writes == 16 && removes == 0 && bo->ttm.pin_count == 0);
		bo_destroy(bo);	/* the last framebuffer reference: the node goes with the BO */
		CHECK(removes == 1);
		free(bo);
	}
	/* a refused insert leaves the BO without a node: the per-flip pin still works */
	{
		struct xe_bo *bo = new_bo(size);
		struct intel_framebuffer fb = { { &drm_dev, &bo->ttm.base } };
		insert_error = -ENOSPC;
		bsxe_kms_ggtt_bind(&bo->ttm.base);
		insert_error = 0;
		CHECK(!bo->ggtt_node[0] && bsxe_kms_binds.failed == 1 && !bo->ttm.reserved);
		pte_writes = inserts = removes = 0;
		__xe_unpin_fb_vma(pin(&fb, bo));
		CHECK(inserts == 1 && pte_writes == 16 && removes == 1);
		free(bo);
	}
	if (fails)
		return 1;
	printf("fb pin PASS\n");
	return 0;
}
