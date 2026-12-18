// SPDX-License-Identifier: MIT
/*
 * #676 ownership instruments, xe side (glue/include/bsxe_own_core.h, nmx_page.c fork edit E-NMX-OWN).
 *
 * Every value xe writes into a GPU page table passes through here once, as written:
 * - PPGTT: an xe_pt of a client VM carries a shadow of its 512 entries. Fork edit E-PT-OWN routes every place xe
 *   writes an entry through bsxe_pt_write: xe_pt_populate_empty, xe_pt_insert_entry (a subtree not yet linked),
 *   the populate and clear callbacks of a bind job (CPU or GPU path: the value is checked when the job is built),
 *   xe_pt_zap_ptes; xe_pt_destroy retires the shadow, and E-VM-OWN retires a closing VM's tree before its VMAs and
 *   scratch tables go. The migrate VM's tables are written by its own jobs; their values are checked where they
 *   are encoded (bsxe_own_encode, E-VM-OWN) and not counted.
 * - GGTT: every entry goes through xe_ggtt_set_pte (E-GGTT-OWN); a shadow chunk of 512 entries is made only where
 *   an entry other than the scratch page was written.
 * The counting and the hold it feeds run in every boot without an IOMMU; replacing an entry that names a page the
 * driver does not own happens only with boot argument bigsurf-xe-own=1 (nmx_page.c own_checks).
 * An unmapping by a bind job keeps the GTs' TLB invalidation seqnos current when the job is built: the
 * invalidation that covers it is sent after the job and so carries one of those seqnos or a later one.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "regs/xe_gtt_defs.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_ggtt_types.h"
#include "xe_gt_types.h"
#include "xe_guc_ct.h"
#include "xe_pt_types.h"
#include "xe_vm_types.h"
#include "bsxe_hooks.h"
#include "bsxe_own_core.h"

void nmx_own_drain(void);
extern uint64_t nmx_own_stats[];
int bsxe_tlb_seq_passed(const unsigned int seq[2]);
void bsxe_own_held_kick(void);
void bsxe_own_tlb_acked(void);
u64 bsxe_own_encode(u64 addr, int table);
void bsxe_pt_shadow_new(struct xe_vm *vm, struct xe_pt *pt);
void bsxe_pt_shadow_free(struct xe_pt *pt);
u64 bsxe_pt_write(struct xe_pt *pt, unsigned int idx, u64 val, struct xe_pt *old_child);
void bsxe_pt_inherit(struct xe_pt *child, const struct xe_pt *parent);
void bsxe_pt_retire(struct xe_pt *pt, int closed);
u64 bsxe_ggtt_write(struct xe_ggtt *ggtt, u64 addr, u64 pte);

#define BSXE_OWN_HELD_NOW	21	/* nmx_own_stats index NMX_OWN_HELD_NOW */

/*
 * PPGTT leaf entries written that name pages, by size: [0] 4 KiB, [1] 64 KiB (XE_PTE_PS64), [2] 2 MiB (XE_PDE_PS_2M), for
 * whether BO backing reaches xe's large entries (debug.bigsurfxe_stale_refs pte-4k, pte-64k, pte-2m). Plain increments
 * from every binding thread with no lock, so two racing writers can lose a count: lower bounds, not exact totals.
 */
extern unsigned long long bsxe_pte_writes[3];
unsigned long long bsxe_pte_writes[3];

static struct work_struct bsxe_own_drain_work;
static int bsxe_own_work_ready;

static void bsxe_own_drain_fn(struct work_struct *w)
{
	nmx_own_drain();
}

static void bsxe_own_init(void)
{
	if (!READ_ONCE(bsxe_own_work_ready)) {
		INIT_WORK(&bsxe_own_drain_work, bsxe_own_drain_fn);
		smp_wmb();
		WRITE_ONCE(bsxe_own_work_ready, 1);
	}
}

void bsxe_own_held_kick(void)
{
	if (READ_ONCE(bsxe_own_work_ready))
		schedule_work(&bsxe_own_drain_work);
}

/* E-TLB-OWN: an acknowledgement (or a GT reset) moved seqno_recv; held pages may go */
void bsxe_own_tlb_acked(void)
{
	if (READ_ONCE(nmx_own_stats[BSXE_OWN_HELD_NOW]))
		bsxe_own_held_kick();
}

/* the seqno each GT will give its next invalidation; 0 for a GT whose CT is down (it sends none) */
static void bsxe_tlb_snapshot(struct xe_device *xe, unsigned int seq[2])
{
	struct xe_gt *gt;
	u8 id;

	seq[0] = seq[1] = 0;
	if (!xe)
		return;
	for_each_gt(gt, xe, id)
		if (id < 2 && xe_guc_ct_enabled(&gt->uc.guc.ct))
			seq[id] = (unsigned int)READ_ONCE(gt->tlb_invalidation.seqno);
}

/* tlb_invalidation_seqno_past (xe_gt_tlb_invalidation.c:172-183, static there), for each GT with a seqno */
int bsxe_tlb_seq_passed(const unsigned int seq[2])
{
	struct xe_device *xe = bsxe_xe_device();
	u8 id;

	if (!xe)
		return 1;
	for (id = 0; id < 2; id++) {
		struct xe_gt *gt = seq[id] ? xe_device_get_gt(xe, id) : NULL;
		int s = (int)seq[id], recv;

		if (!gt)
			continue;
		recv = READ_ONCE(gt->tlb_invalidation.seqno_recv);
		if (s - recv < -(TLB_INVALIDATION_SEQNO_MAX / 2))
			return 0;
		if (s - recv > (TLB_INVALIDATION_SEQNO_MAX / 2))
			continue;
		if (recv < s)
			return 0;
	}
	return 1;
}

/* E-VM-OWN: a system-memory address encoded into an entry of the migrate VM or of the kernel's own tables */
u64 bsxe_own_encode(u64 addr, int table)
{
	int k;

	if (!addr)
		return addr;
	k = nmx_own_kind(addr);
	if (k > 0)
		return addr;
	nmx_own_foreign(addr, k, BSXE_OWN_ENCODE, __builtin_return_address(0));
	return nmx_own_quarantine(table);
}

void bsxe_pt_shadow_new(struct xe_vm *vm, struct xe_pt *pt)
{
	bsxe_own_init();
	pt->bsxe_shadow = NULL;
	pt->bsxe_seq_set = false;
	if (!(vm->flags & XE_VM_FLAG_MIGRATION))
		pt->bsxe_shadow = kzalloc(XE_PDES * sizeof(u64), GFP_KERNEL);
}

void bsxe_pt_shadow_free(struct xe_pt *pt)
{
	kfree(pt->bsxe_shadow);
	pt->bsxe_shadow = NULL;
}

/* E-PT-OWN: entry idx of pt becomes val; old_child is the table the old entry named (directories only) */
u64 bsxe_pt_write(struct xe_pt *pt, unsigned int idx, u64 val, struct xe_pt *old_child)
{
	unsigned long long pa;
	unsigned int seq[2], n;
	int was_table, table;
	u64 out;

	n = bsxe_own_target(val, (int)pt->level, &pa, &table);
	if (n != 0 && !table && n <= 512)
		bsxe_pte_writes[n == 512 ? 2 : (val & BSXE_OWN_PS64) ? 1 : 0]++;
	bsxe_tlb_snapshot(xe_bo_device(pt->bo), seq);
	out = bsxe_own_write(pt->bsxe_shadow ? &pt->bsxe_shadow[idx] : NULL, (int)pt->level, val, ~0ULL, seq, 0,
			     BSXE_OWN_PPGTT, __builtin_return_address(0), &was_table);
	if (was_table && old_child) {
		old_child->bsxe_seq[0] = seq[0];
		old_child->bsxe_seq[1] = seq[1];
		old_child->bsxe_seq_set = true;
	}
	return out;
}

/* a table destroyed with its parent was unlinked when the parent's entry naming it went */
void bsxe_pt_inherit(struct xe_pt *child, const struct xe_pt *parent)
{
	if (!child->bsxe_seq_set && parent->bsxe_seq_set) {
		child->bsxe_seq[0] = parent->bsxe_seq[0];
		child->bsxe_seq[1] = parent->bsxe_seq[1];
		child->bsxe_seq_set = true;
	}
}

/*
 * Every entry of pt stops naming its page: when pt is freed (its pages wait for the invalidation that covered the
 * entry that linked pt, if it was ever linked), or when its VM closes (closed: 6.14 sends no invalidation then).
 */
void bsxe_pt_retire(struct xe_pt *pt, int closed)
{
	unsigned int now[2];
	const unsigned int *seq = NULL;
	unsigned int i;

	if (!pt->bsxe_shadow)
		return;
	if (closed) {
		bsxe_tlb_snapshot(xe_bo_device(pt->bo), now);
		seq = now;
	} else if (pt->bsxe_seq_set) {
		seq = pt->bsxe_seq;
	}
	for (i = 0; i < XE_PDES; i++) {
		unsigned long long pa = 0, bad;
		unsigned int n;
		int table;

		if (!pt->bsxe_shadow[i])
			continue;
		n = bsxe_own_target(pt->bsxe_shadow[i], (int)pt->level, &pa, &table);
		nmx_own_swap(0, 0, pa, n, seq, closed, 0, &bad);
		pt->bsxe_shadow[i] = 0;
	}
}

/* 4 GiB of GGTT (GUC_GGTT_TOP is below it) in chunks of 512 entries */
#define BSXE_GGTT_CHUNKS	2048
static u64 *bsxe_ggtt_shadow[BSXE_GGTT_CHUNKS];
static struct xe_ggtt *bsxe_ggtt_owner;
static u64 bsxe_ggtt_scratch_pa = ~0ULL;

/* E-GGTT-OWN: GGTT entry addr becomes pte; under ggtt->lock (or before the GGTT is in use) */
u64 bsxe_ggtt_write(struct xe_ggtt *ggtt, u64 addr, u64 pte)
{
	u64 idx = addr >> XE_PTE_SHIFT, *chunk, *slot = NULL;
	int was_table;

	if (bsxe_ggtt_scratch_pa == ~0ULL && ggtt->scratch)
		bsxe_ggtt_scratch_pa = xe_bo_addr(ggtt->scratch, 0, XE_PAGE_SIZE);
	if (!bsxe_ggtt_owner)
		bsxe_ggtt_owner = ggtt;
	if (ggtt == bsxe_ggtt_owner && idx / XE_PDES < BSXE_GGTT_CHUNKS) {
		chunk = bsxe_ggtt_shadow[idx / XE_PDES];
		if (!chunk && (pte & XE_PAGE_PRESENT) && (pte & BSXE_OWN_ADDR) != bsxe_ggtt_scratch_pa) {
			bsxe_own_init();
			chunk = kzalloc(XE_PDES * sizeof(u64), GFP_KERNEL);
			bsxe_ggtt_shadow[idx / XE_PDES] = chunk;
		}
		if (chunk)
			slot = &chunk[idx % XE_PDES];
	}
	/* the initial clear writes the scratch page into every entry: nothing to look up */
	if (!slot && (!(pte & XE_PAGE_PRESENT) || (pte & BSXE_OWN_ADDR) == bsxe_ggtt_scratch_pa))
		return pte;
	return bsxe_own_write(slot, -1, pte, bsxe_ggtt_scratch_pa, NULL, 0, BSXE_OWN_GGTT,
			      __builtin_return_address(0), &was_table);
}
