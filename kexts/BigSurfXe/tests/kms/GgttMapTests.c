// SPDX-License-Identifier: MIT
/*
 * #108 R2: xe_ggtt_map_bo with fork edit E-GGTT-MAP-CURSOR against the pristine one. Both are cut from
 * vendor/linux-6.14/drivers/gpu/drm/xe/xe_ggtt.c by tools/tests/test_xe_kms.py (the edited one with the edit table's
 * text applied), with xe's PTE encoders, __xe_bo_addr and the sg half of xe_res_cursor.h. A BO over a fragmented
 * sg table (page-sized runs, as an imported IOSurface arrives) must get the same PTE for every page from both, and
 * the edited one must walk the table once (sg steps linear in its length, not quadratic).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u64 dma_addr_t;

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define PAGE_SHIFT 12
#define PAGE_SIZE 4096ul
#define XE_PAGE_SIZE 4096u
#define BIT(n) (1u << (n))
#define BIT_ULL(n) (1ull << (n))
#define XE_PAGE_PRESENT BIT_ULL(0)
#define XE_GGTT_PTE_DM BIT_ULL(1)
#define XELPG_GGTT_PTE_PAT0 BIT_ULL(52)
#define XELPG_GGTT_PTE_PAT1 BIT_ULL(53)
#define XE_WARN_ON(c) ((void)(c), 0)
#define xe_assert(xe, c) CHECK(c)
#define xe_tile_assert(t, c) CHECK(c)
#define READ_ONCE(x) (x)
#define XE_PL_TT 1
#define XE_PL_STOLEN 2
#define XE_PL_VRAM0 3
#define XE_PL_VRAM1 4
enum xe_cache_level { XE_CACHE_NONE, XE_CACHE_WT, XE_CACHE_WB };
#define XE_BO_FLAG_NEEDS_UC BIT(0)
#define min(a, b) ((a) < (b) ? (a) : (b))

/* ------------------------------------------------------------------------------------------- doubles */
static long sg_steps;
struct scatterlist { dma_addr_t dma; unsigned len; struct scatterlist *next; };
struct sg_table { struct scatterlist *sgl; };
#define sg_dma_len(s) ((s)->len)
#define sg_dma_address(s) ((s)->dma)
static struct scatterlist *sg_next(struct scatterlist *s) { sg_steps++; return s->next; }
struct list_head { struct list_head *next; };
struct drm_buddy { int unused; };
struct drm_buddy_block { struct list_head link; };
#define list_entry(p, t, m) ((t *)(void *)(p))
static u64 drm_buddy_block_size(struct drm_buddy *mm, struct drm_buddy_block *b) { (void)mm; (void)b; return 0; }
static u64 drm_buddy_block_offset(struct drm_buddy_block *b) { (void)b; return 0; }

struct xe_device { struct { u16 idx[3]; } pat; };
struct xe_tile { u8 id; };
struct xe_ggtt_node { struct { u64 start, size; } base; };
struct ttm_tt { int unused; };
struct ttm_resource { int unused; };
struct xe_bo {
	struct { struct ttm_tt *ttm; struct ttm_resource *resource; int pin_count; } ttm;
	struct xe_ggtt_node *ggtt_node[1];
	u64 size;
	unsigned flags;
	struct sg_table *sg;
};
struct xe_ggtt;
struct xe_ggtt_pt_ops {
	u64 (*pte_encode_bo)(struct xe_bo *bo, u64 bo_offset, u16 pat_index);
	void (*ggtt_set_pte)(struct xe_ggtt *ggtt, u64 addr, u64 pte);
};
struct xe_ggtt { struct xe_tile *tile; const struct xe_ggtt_pt_ops *pt_ops; };

static struct xe_device xe_dev = { { { 0, 1, 2 } } };
#define xe_bo_device(bo) (&xe_dev)
#define tile_to_xe(t) (&xe_dev)
static bool xe_bo_is_vram(struct xe_bo *bo) { (void)bo; return false; }
static bool xe_bo_is_stolen(struct xe_bo *bo) { (void)bo; return false; }
static bool xe_bo_is_stolen_devmem(struct xe_bo *bo) { (void)bo; return false; }
static struct sg_table *xe_bo_sg(struct xe_bo *bo) { return bo->sg; }
static void xe_bo_assert_held(struct xe_bo *bo) { (void)bo; }
static u64 vram_region_gpu_offset(struct ttm_resource *r) { (void)r; return 0; }
struct xe_res_cursor;
static void xe_res_first(struct ttm_resource *res, u64 start, u64 size, struct xe_res_cursor *cur);

// ACTUAL_CURSOR

static void xe_res_first(struct ttm_resource *res, u64 start, u64 size, struct xe_res_cursor *cur)
{ (void)res; (void)start; (void)size; (void)cur; CHECK(0); }

// ACTUAL_ADDR

// ACTUAL_ENCODE

static u64 written[16384];
static void set_pte(struct xe_ggtt *g, u64 addr, u64 pte) { (void)g; written[addr / XE_PAGE_SIZE] = pte; }
static const struct xe_ggtt_pt_ops ops = { xelpg_ggtt_pte_encode_bo, set_pte };

// ACTUAL_MAP_PRISTINE

// ACTUAL_MAP_EDITED

int main(void)
{
	enum { PAGES = 5400 };
	struct scatterlist *runs = calloc(PAGES, sizeof(*runs));
	unsigned n = 0;
	/* page-sized runs with a few longer ones, at scattered addresses */
	for (unsigned page = 0; page < PAGES; n++) {
		unsigned len = (n % 7 == 3) ? 3 : 1;
		if (page + len > PAGES) len = PAGES - page;
		runs[n].dma = 0x100000000ull + (u64)((n * 7919u) % 100000u) * 0x10000u;
		runs[n].len = len * XE_PAGE_SIZE;
		if (n) runs[n - 1].next = &runs[n];
		page += len;
	}
	struct sg_table sgt = { runs };
	struct ttm_tt tt;
	struct xe_ggtt_node node = { { 0x1000000, (u64)PAGES * XE_PAGE_SIZE } };
	struct xe_tile tile = { 0 };
	struct xe_ggtt ggtt = { &tile, &ops };
	for (unsigned flags = 0; flags < 2; flags++) {	/* WB (pat 2) and NEEDS_UC (pat 0) */
		struct xe_bo bo = { { &tt, NULL, 0 }, { &node }, (u64)PAGES * XE_PAGE_SIZE, flags ? XE_BO_FLAG_NEEDS_UC : 0,
				    &sgt };
		static u64 oracle[16384];
		memset(written, 0, sizeof(written));
		sg_steps = 0;
		pristine_xe_ggtt_map_bo(&ggtt, &bo);
		const long pristine_steps = sg_steps;
		memcpy(oracle, written, sizeof(oracle));
		memset(written, 0, sizeof(written));
		sg_steps = 0;
		xe_ggtt_map_bo(&ggtt, &bo);
		const unsigned base = 0x1000000 / XE_PAGE_SIZE;
		CHECK(memcmp(oracle + base, written + base, PAGES * sizeof(u64)) == 0);
		CHECK(written[base] & XE_PAGE_PRESENT);
		CHECK(sg_steps < 2 * (long)n && pristine_steps > 1000 * (long)n);	/* one walk against one per page */
	}
	free(runs);
	if (fails)
		return 1;
	printf("ggtt map PASS\n");
	return 0;
}
