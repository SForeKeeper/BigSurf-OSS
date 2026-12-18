/* SPDX-License-Identifier: MIT */
/*
 * #676 ownership instruments: one GPU page-table entry change, counted against the pages the driver owns
 * (nmx_page.c, fork edit E-NMX-OWN). Plain C so that tools/tests/test_xe_own.py compiles it with the actual
 * nmx_page.c text; glue/xe/bsxe_own.c is the xe side.
 *
 * The value checked is the entry exactly as it is written: xe_res_dma (the sg table's dma address, set by
 * linux_dma_map_sg_attrs from page_to_phys, i.e. the record's phys_addr, unchanged while no IOMMU is active) plus
 * the encode flags. Nothing translates it after this point.
 */
#ifndef BSXE_OWN_CORE_H
#define BSXE_OWN_CORE_H

int nmx_own_kind(unsigned long long pa);
int nmx_own_swap(unsigned long long npa, unsigned int nn, unsigned long long opa, unsigned int on,
		 const unsigned int *seq, int closed, int ggtt, unsigned long long *bad);
void nmx_own_foreign(unsigned long long pa, int cls, int where, void *caller);
unsigned long long nmx_own_quarantine(int table);

#define BSXE_OWN_PRESENT	(1ULL << 0)	/* XE_PAGE_PRESENT */
#define BSXE_OWN_GGTT_DM	(1ULL << 1)	/* XE_GGTT_PTE_DM */
#define BSXE_OWN_PS		(1ULL << 7)	/* XE_PDE_PS_2M / XE_PDPE_PS_1G: an entry above level 0 that is a leaf */
#define BSXE_OWN_PS64		(1ULL << 8)	/* XE_PTE_PS64: a level-0 entry in a 64 KiB run of entries */
#define BSXE_OWN_NULL		(1ULL << 9)	/* XE_PTE_NULL */
#define BSXE_OWN_PPGTT_DM	(1ULL << 11)	/* XE_PPGTT_PTE_DM on a leaf */
#define BSXE_OWN_ADDR		0x000ffffffffff000ULL	/* bits 51:12, the address field of every entry kind */

enum { BSXE_OWN_PPGTT = 1, BSXE_OWN_ENCODE = 2, BSXE_OWN_GGTT = 3 };	/* where (nmx_own_foreign) */
#define BSXE_OWN_DEVMEM		(-4)	/* class of a device-memory entry: this integrated GPU has no stolen BOs */

/*
 * The pages an entry names: 0 for none (not present, a null leaf), else the count (512 for a 2 MiB leaf) from *pa.
 * level is the page table's level, -1 for the GGTT. *table: the entry names a page table (a directory entry).
 */
static inline unsigned int bsxe_own_target(unsigned long long v, int level, unsigned long long *pa, int *table)
{
	int leaf = level <= 0 || (v & BSXE_OWN_PS) != 0;
	unsigned int shift = level > 0 && leaf ? 9u * (unsigned int)level : 0;

	*table = 0;
	if (!(v & BSXE_OWN_PRESENT) || (level >= 0 && leaf && (v & BSXE_OWN_NULL)))
		return 0;
	*pa = v & BSXE_OWN_ADDR & ~((1ULL << (12 + shift)) - 1);
	*table = !leaf;
	return 1u << shift;
}

static inline unsigned long long bsxe_own_dm_bit(unsigned long long v, int level)
{
	if (level < 0)
		return v & BSXE_OWN_GGTT_DM;
	return (level == 0 || (v & BSXE_OWN_PS)) ? v & BSXE_OWN_PPGTT_DM : 0;
}

/*
 * One entry changes from *slot to v (slot NULL: no shadow, the value is only checked). skip_pa names a page that
 * is neither checked nor counted (the GGTT's scratch page, which every unused GGTT entry names). Returns what to
 * write: v, or, when v names a page the driver does not own, v naming the quarantine page (a 4 KiB entry) or 0
 * (a 2 MiB entry, or no quarantine page). *slot keeps the counted value, 0 when nothing is counted. *was_table:
 * the old entry named a page table. seq: the TLB invalidation seqnos for pages whose last entry goes now.
 */
static inline unsigned long long bsxe_own_write(unsigned long long *slot, int level, unsigned long long v,
						unsigned long long skip_pa, const unsigned int *seq, int closed,
						int where, void *caller, int *was_table)
{
	unsigned long long old = slot ? *slot : 0, npa = 0, opa = 0, bad = 0, dm;
	unsigned int nn, on = 0;
	int ntable, otable = 0, k;

	*was_table = 0;
	if (slot && old == v)
		return v;
	nn = bsxe_own_target(v, level, &npa, &ntable);
	if (nn && npa == skip_pa)
		nn = 0;
	if (slot)
		on = bsxe_own_target(old, level, &opa, &otable);
	*was_table = on && otable;
	dm = nn ? bsxe_own_dm_bit(v, level) : 0;
	if (nn == 0 && on == 0) {
		if (slot)
			*slot = 0;
		return v;
	}
	k = nmx_own_swap(npa, dm ? 0 : nn, opa, on, seq, closed, level < 0, &bad);
	if (dm) {
		k = BSXE_OWN_DEVMEM;
		bad = npa;
	}
	if (k < 0) {
		unsigned long long q = nn == 1 ? nmx_own_quarantine(ntable) : 0;

		nmx_own_foreign(bad, k, where, caller);
		v = q ? (v & ~(BSXE_OWN_ADDR | dm)) | q : 0;
		nn = 0;
	}
	if (slot)
		*slot = nn ? v : 0;
	return v;
}

#endif
