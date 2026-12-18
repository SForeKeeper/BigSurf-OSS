/* SPDX-License-Identifier: MIT */
/*
 * #683 H2.2 / #684 H2.3: the doubles under xe_pm.c, xe_bo_evict.c, bsxe_stage_pm.c and bsxe_kms_pm.c
 * (tests/pm/PmTests.c, run by tools/tests/test_xe_pm.py). One device with one tile and two GTs (LNL: primary and media),
 * its GGTT as an entry array, its BOs (pinned kernel BOs on xe->pinned, TT BOs a TTM eviction moves to system, imported
 * framebuffer BOs whose dma-buf mapping goes with the eviction), the DRM framebuffer list, and recording doubles of the
 * xe, display and glue calls the sequences make. Faults are the ones the hardware gives: pcode not ready, a GT that
 * does not suspend or resume (GuC load failure), an eviction or validation that runs out of memory.
 */
#ifndef PM_DOUBLE_H
#define PM_DOUBLE_H

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

#define __init
#define __maybe_unused
#define ALLOW_ERROR_INJECTION(f, t)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_mb() do { } while (0)
static inline bool dbl_warn(bool c) { return c; }
#define WARN_ON(c) dbl_warn(c)
#define CONFIG_LOCKDEP 1
#define drm_WARN(drm, c, ...) dbl_warn(c)
#define drm_dbg(drm, ...) ((void)(drm))
#define drm_warn(drm, ...) ((void)(drm))
#define xe_assert(xe, c) assert(c)
#define IS_ENABLED(x) (x)
#define CONFIG_DRM_XE_DISPLAY 1
#define CONFIG_ACPI_SLEEP 1
#define ACPI_STATE_S0 0
#define ACPI_STATE_S3 3
#define ACPI_STATE_S4 4
typedef int suspend_state_t;
extern suspend_state_t pm_suspend_target_state;
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define DIV_ROUND_UP_ULL(a, b) (((a) + (b) - 1) / (b))
#define GFP_KERNEL 0
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define typeof __typeof__

/* ---- trace points, lockdep, reclaim ------------------------------------------------------------------------------ */
#define trace_xe_pm_suspend(...) do { } while (0)
#define trace_xe_pm_resume(...) do { } while (0)
#define trace_xe_pm_runtime_suspend(...) do { } while (0)
#define trace_xe_pm_runtime_resume(...) do { } while (0)
#define trace_xe_pm_runtime_get(...) do { } while (0)
#define trace_xe_pm_runtime_put(...) do { } while (0)
#define trace_xe_pm_runtime_get_ioctl(...) do { } while (0)
struct lock_class_key { int unused; };
struct lockdep_map { const char *name; };
#define lock_map_acquire(m) ((void)(m))
#define lock_map_release(m) ((void)(m))
static inline void fs_reclaim_acquire(int gfp) { (void)gfp; }
static inline void fs_reclaim_release(int gfp) { (void)gfp; }

/* ---- lists and locks ------------------------------------------------------------------------------------------- */
struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static inline bool list_empty(const struct list_head *l) { return l->next == l; }
static inline void list_del_init(struct list_head *e)
{
	e->prev->next = e->next;
	e->next->prev = e->prev;
	INIT_LIST_HEAD(e);
}
static inline void list_add_tail(struct list_head *e, struct list_head *h)
{
	e->prev = h->prev;
	e->next = h;
	h->prev->next = e;
	h->prev = e;
}
static inline void list_move_tail(struct list_head *e, struct list_head *h) { list_del_init(e); list_add_tail(e, h); }
static inline void list_splice_tail(struct list_head *l, struct list_head *h)
{
	if (list_empty(l))
		return;
	l->next->prev = h->prev;
	h->prev->next = l->next;
	l->prev->next = h;
	h->prev = l->prev;
}
#define list_entry(p, t, m) container_of(p, t, m)
#define list_first_entry_or_null(h, t, m) (list_empty(h) ? NULL : list_entry((h)->next, t, m))
#define list_for_each_entry(pos, head, member) \
	for (pos = list_entry((head)->next, typeof(*pos), member); &pos->member != (head); \
	     pos = list_entry(pos->member.next, typeof(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
	for (pos = list_entry((head)->next, typeof(*pos), member), \
	     n = list_entry(pos->member.next, typeof(*pos), member); &pos->member != (head); \
	     pos = n, n = list_entry(n->member.next, typeof(*n), member))

struct mutex { int held; };
typedef struct { int held; } spinlock_t;
#define mutex_lock(m) do { assert(!(m)->held); (m)->held = 1; } while (0)
#define mutex_unlock(m) do { assert((m)->held); (m)->held = 0; } while (0)
#define spin_lock(l) do { assert(!(l)->held); (l)->held = 1; } while (0)
#define spin_unlock(l) do { assert((l)->held); (l)->held = 0; } while (0)
static inline int drmm_mutex_init(void *drm, struct mutex *m) { (void)drm; m->held = 0; return 0; }
struct dma_resv { int held; };
static inline void dma_resv_init(struct dma_resv *r) { r->held = 0; }
static inline int dma_resv_lock(struct dma_resv *r, void *ctx) { (void)ctx; r->held = 1; return 0; }
static inline void dma_resv_unlock(struct dma_resv *r) { r->held = 0; }
struct task_struct { int unused; };
static struct task_struct dbl_task;
#define current (&dbl_task)

/* ---- the recorder ------------------------------------------------------------------------------------------------ */
static char dbl_log[4096];
static unsigned dbl_ops;		/* every recorded call: the budget */
static void dbl_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void dbl_note(const char *fmt, ...)
{
	char one[96];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(one, sizeof(one), fmt, ap);
	va_end(ap);
	if (dbl_log[0])
		strncat(dbl_log, ",", sizeof(dbl_log) - strlen(dbl_log) - 1);
	strncat(dbl_log, one, sizeof(dbl_log) - strlen(dbl_log) - 1);
	dbl_ops++;
}

/* ---- PCI and runtime PM (xe_pm.c's runtime half; never reached by the S4 path) --------------------------------- */
struct device { int unused; };
struct pci_dev { struct device dev; };
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)
static inline bool pci_pme_capable(struct pci_dev *p, int s) { (void)p; (void)s; return false; }
static inline bool pci_pr3_present(struct pci_dev *p) { (void)p; return false; }
static inline struct pci_dev *pci_upstream_bridge(struct pci_dev *p) { (void)p; return NULL; }
static inline struct pci_dev *pcie_find_root_port(struct pci_dev *p) { (void)p; return NULL; }
#define PCI_D3cold 4
#define DPM_FLAG_NO_DIRECT_COMPLETE 1
static inline void dev_pm_set_driver_flags(struct device *d, int f) { (void)d; (void)f; }
static inline void device_set_pm_not_required(struct device *d) { (void)d; }
static inline void pm_runtime_use_autosuspend(struct device *d) { (void)d; }
static inline void pm_runtime_set_autosuspend_delay(struct device *d, int ms) { (void)d; (void)ms; }
static inline void pm_runtime_set_active(struct device *d) { (void)d; }
static inline void pm_runtime_allow(struct device *d) { (void)d; }
static inline void pm_runtime_forbid(struct device *d) { (void)d; }
static inline void pm_runtime_mark_last_busy(struct device *d) { (void)d; }
static inline int pm_runtime_put(struct device *d) { (void)d; return 0; }
static inline void pm_runtime_put_noidle(struct device *d) { (void)d; }
static inline int pm_runtime_get_sync(struct device *d) { (void)d; return 0; }
static inline void pm_runtime_get_noresume(struct device *d) { (void)d; }
static inline int pm_runtime_get_if_active(struct device *d) { (void)d; return 1; }
static inline int pm_runtime_get_if_in_use(struct device *d) { (void)d; return 1; }
static inline int pm_runtime_resume(struct device *d) { (void)d; return 0; }
static inline int pm_runtime_resume_and_get(struct device *d) { (void)d; return 0; }
static inline bool pm_runtime_suspended(struct device *d) { (void)d; return false; }

/* ---- DRM: the framebuffer list ------------------------------------------------------------------------------------ */
struct drm_gem_object { int unused; };
struct drm_framebuffer { struct list_head head; struct drm_gem_object *obj[4]; };
struct drm_mode_config { struct mutex fb_lock; struct list_head fb_list; };
struct drm_device { struct device *dev; struct drm_mode_config mode_config; };

/* ---- TTM, BOs, GGTT ------------------------------------------------------------------------------------------------ */
#define XE_PL_SYSTEM 0
#define XE_PL_TT 1
#define XE_PL_VRAM0 2
#define XE_PL_VRAM1 3
#define XE_PL_STOLEN 7
enum ttm_bo_type { ttm_bo_type_device, ttm_bo_type_kernel, ttm_bo_type_sg };
#define XE_BO_FLAG_GGTT (1u << 7)
#define XE_BO_FLAG_GGTTx(tile) (XE_BO_FLAG_GGTT << (1 + (tile)->id))
#define DBL_PAGES 4		/* every BO is 4 pages */
#define DBL_GGTT 256		/* GGTT entries */
struct iosys_map { void *vaddr; };
static inline bool iosys_map_is_null(const struct iosys_map *m) { return m->vaddr == NULL; }
struct ttm_resource_manager { int type; u64 size; };
struct ttm_device { struct ttm_resource_manager man[4]; };
struct ttm_buffer_object { enum ttm_bo_type type; struct dma_resv resv; int mem_type; };
struct xe_ggtt_node { u64 start; };
struct xe_tile;
struct xe_bo {
	struct ttm_buffer_object ttm;
	struct drm_gem_object gem;
	u32 flags;
	u64 size;
	struct list_head pinned_link;
	struct list_head vram_userfault_link;
	struct xe_tile *tile;
	struct iosys_map vmap;
	struct xe_ggtt_node *ggtt_node[1];
	struct xe_ggtt_node node;
	u64 pages[DBL_PAGES];		/* device addresses */
	bool sg_mapped;			/* an import's dma-buf mapping (dropped by the move to system) */
	bool pinned_evicted;		/* xe_bo_evict_pinned copied it out */
	int validate_error;		/* the next xe_bo_validate fails with this */
	int refs;
	const char *name;
};
#define gem_to_xe_bo(o) container_of(o, struct xe_bo, gem)
struct xe_ggtt { struct mutex lock; struct xe_tile *tile; u64 gsm[DBL_GGTT]; };

/* ---- device, tile, GT -------------------------------------------------------------------------------------------- */
enum xe_force_wake_domains { XE_FW_GT = 1 << 0 };
struct xe_force_wake { int held, fail; };	/* XE_FW_GT refs held; fail: the GT's forcewake never acks */
struct xe_guc {
	struct { bool enabled, stopped; } submission_state;
	int pc;
};
struct xe_gt {
	u8 id;
	struct { struct xe_guc guc; } uc;
	int suspend_error, resume_error;	/* xe_gt_suspend / xe_gt_resume fail with this */
	struct xe_force_wake fw;
};
struct xe_tile { u8 id; struct xe_device *xe; struct { struct xe_ggtt *ggtt; } mem; };
enum xe_platform { XE_LUNARLAKE = 20, XE_BATTLEMAGE = 21 };
#define DEFAULT_VRAM_THRESHOLD 300
struct xe_device {
	struct drm_device drm;
	struct device dev;
	struct { int platform; bool has_sriov, is_dgfx, has_flat_ccs, probe_display; u8 tile_count, gt_count; } info;
	struct xe_tile tiles[1];
	struct xe_gt gts[2];
	struct xe_ggtt ggtt;
	struct ttm_device ttm;
	struct { spinlock_t lock; struct list_head kernel_bo_present, evicted, external_vram; } pinned;
	struct { struct { struct mutex lock; struct list_head list; } vram_userfault; } mem_access;
	struct { bool capable, allowed; struct mutex lock; u32 vram_threshold; } d3cold;
	struct task_struct *pm_callback_task;
	int wedged;
};
#define to_xe_device(d) container_of(d, struct xe_device, drm)
#define IS_DGFX(xe) ((xe)->info.is_dgfx)
#define IS_SRIOV_VF(xe) false
#define for_each_tile(tile__, xe__, id__) \
	for ((id__) = 0; (id__) < (xe__)->info.tile_count; (id__)++) if (((tile__) = &(xe__)->tiles[(id__)]), true)
#define for_each_gt(gt__, xe__, id__) \
	for ((id__) = 0; (id__) < (xe__)->info.gt_count; (id__)++) if (((gt__) = &(xe__)->gts[(id__)]), true)
static inline struct xe_tile *xe_device_get_root_tile(struct xe_device *xe) { return &xe->tiles[0]; }
static inline bool xe_device_has_flat_ccs(struct xe_device *xe) { return xe->info.has_flat_ccs; }
static inline bool xe_device_uc_enabled(struct xe_device *xe) { (void)xe; return true; }

#endif
