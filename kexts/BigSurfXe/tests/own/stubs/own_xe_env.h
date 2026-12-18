/*
 * The xe and LinuxKPI surface glue/xe/bsxe_own.c compiles against, for tools/tests/test_xe_own.py: two GTs with
 * the TLB invalidation seqnos of xe_gt_types.h, page tables with the fields fork edit E-PT-OWN-TYPES adds, a
 * GGTT with a scratch BO, and a work queue the test runs by hand.
 */
#ifndef OWN_XE_ENV_H
#define OWN_XE_ENV_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

extern void (*own_after_read)(const volatile void *);
#define READ_ONCE(x) ({ \
	__typeof__(x) value = *(volatile __typeof__(x) *)&(x); \
	if (own_after_read != NULL) own_after_read(&(x)); \
	value; \
})
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define smp_wmb() __atomic_thread_fence(__ATOMIC_RELEASE)
#define GFP_KERNEL 0
static inline void *kzalloc(size_t n, int gfp) { (void)gfp; return calloc(1, n); }
static inline void kfree(const void *p) { free((void *)p); }

struct work_struct { void (*fn)(struct work_struct *); int pending; };
#define INIT_WORK(w, f) do { (w)->fn = (f); (w)->pending = 0; } while (0)
extern struct work_struct *own_test_queued;
static inline bool schedule_work(struct work_struct *w) { w->pending = 1; own_test_queued = w; return true; }

#define XE_PTE_SHIFT 12
#define XE_PAGE_SIZE 4096
#define XE_PDES 512
#define XE_VM_MAX_LEVEL 4
#define XE_PAGE_PRESENT (1ULL << 0)
#define XE_VM_FLAG_MIGRATION (1u << 3)
#define TLB_INVALIDATION_SEQNO_MAX 0x100000

struct xe_device;
struct xe_bo { struct xe_device *xe; u64 addr; };
static inline struct xe_device *xe_bo_device(struct xe_bo *bo) { return bo->xe; }
static inline u64 xe_bo_addr(struct xe_bo *bo, u64 offset, size_t page_size) { (void)page_size; return bo->addr + offset; }

struct xe_guc_ct { int enabled; };
static inline bool xe_guc_ct_enabled(struct xe_guc_ct *ct) { return ct->enabled; }
struct xe_gt {
	struct { struct { struct xe_guc_ct ct; } guc; } uc;
	struct { int seqno, seqno_recv; } tlb_invalidation;
};
struct xe_device { struct xe_gt gt[2]; int gt_count; };
static inline struct xe_gt *xe_device_get_gt(struct xe_device *xe, u8 id) { return id < xe->gt_count ? &xe->gt[id] : NULL; }
#define for_each_gt(gt__, xe__, id__) \
	for ((id__) = 0; (id__) < (xe__)->gt_count; (id__)++) \
		if (((gt__) = &(xe__)->gt[(id__)]) != NULL)
struct xe_device *bsxe_xe_device(void);

struct xe_ptw { struct xe_ptw **children; struct xe_ptw **staging; };
struct xe_pt {
	struct xe_ptw base;
	struct xe_bo *bo;
	unsigned int level;
	unsigned int num_live;
	bool rebind;
	bool is_compact;
	u64 *bsxe_shadow;
	u32 bsxe_seq[2];
	bool bsxe_seq_set;
};
struct xe_vm { u32 flags; };
struct xe_ggtt { struct xe_bo *scratch; };
#endif
