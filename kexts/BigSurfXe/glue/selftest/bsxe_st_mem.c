/* SPDX-License-Identifier: MIT */
/*
 * Memory classes (device only: they need the XNU page pool, IOKit mappings and pmap lookups).
 *
 * vmap-multi-run / vmap-wc-multi-run (NullMoth-Xe 0012): a single multi-range physical IOMemoryDescriptor
 * mapped only its first physically contiguous run, so xe_lrc_init faulted on the first page past it. The case
 * builds a page array with at least two physical runs, checks every page of the new mapping with vtophys()
 * before touching it (a regression is a clean -3, not a fault), then writes through the mapping and reads the
 * words back (write-back: through each page's own kernel view; write-combined: through the mapping itself,
 * because the write-back alias may hold stale lines).
 *   -1 page allocation, -2 vmap returned NULL, -3 a page of the mapping is not mapped to its page,
 *   -4 data mismatch; skip when the allocator returned one contiguous run in the shuffled order.
 *
 * wc-page-attr (NullMoth-Xe 0033/0034): the kernel view of a page stays write-back on macOS, so kunmap() and
 * clear_page() write a non-write-back page's lines out. Both find the attribute through the page record; the
 * case checks the attribute is recorded by set_pages_wc(), that virt_to_page() of the kernel views returns the
 * page (else the flush silently never runs), that clear_page() zeroes, and that set_pages_wb() restores.
 *   -1 allocation, -2 set_pages_wc failed, -3 attribute not recorded, -4 virt_to_page mismatch,
 *   -5 clear_page left data, -6 set_pages_wb did not restore. Info: set-memory-wc-recorded (set_memory_wc on
 *   an address only reaches pmap_change_attr, which records nothing on macOS).
 *
 * kmalloc-align: Linux's kmalloc contract (8-byte minimum, power-of-two sizes up to a page naturally aligned,
 * which NullMoth's malloc(9) documents and drivers rely on), kzalloc zeroes. No kmalloc_array overflow probe:
 * LinuxKPI's kmalloc_array panics on overflow (slab.h), unlike Linux (NULL); b3 stage 1 died there.
 *   -1 allocation, -2 alignment, -3 kzalloc not zero.
 *
 * drmm-free-type (PLAN-ADDENDA A21): drm-kmod's drmm_kzalloc allocates the payload with kzalloc (malloc(9)
 * type M_KMALLOC) and drmm_kfree/release free it with free(p, DRM_MEM_MANAGED). NullMoth's free() takes the
 * size and type from its own header or big-block record and uses the argument only in a panic message, so the
 * pairing is safe; the case proves it for a small block, a contigmalloc block (> one page) and a page-sized
 * block, and checks the accounting returns to the recorded type (M_KMALLOC) and never touches the passed one.
 *   -1 allocation, -2 the passed type's count changed, -3 M_KMALLOC did not return to its count.
 */
#include <sys/param.h>
#include <sys/malloc.h>
#include <vm/vm.h>
#include <vm/pmap.h>

#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/set_memory.h>

#include "bsxe_st_case.h"

#define VR_PAGES 4
#define VR_MAGIC 0xb5e50000u

static int vr_run(struct bsxe_st_ctx *ctx, int wc)
{
	struct page *pg[VR_PAGES] = { NULL }, *order[VR_PAGES];
	vm_paddr_t phys[VR_PAGES];
	unsigned runs = 1, i;
	char *va = NULL;
	int rc = BSXE_ST_PASS;

	if (!ctx->env->kernel_mapping_allowed) {
		/* Before pciBind the BAR2 guard fails closed for every kernel mapping (bsxe_pci.cpp bsxe_map_phys_check),
		 * so vmap returns NULL here; xe itself never maps before pciBind. */
		bsxe_st_note_str(ctx, "why", "bar2-unknown");
		return BSXE_ST_SKIP;
	}
	for (i = 0; i < VR_PAGES; i++) {
		pg[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (pg[i] == NULL) {
			rc = -1;
			goto out;
		}
	}
	/* swap the middle pages: an ascending contiguous allocation now has a break after the first page */
	order[0] = pg[0];
	order[1] = pg[2];
	order[2] = pg[1];
	order[3] = pg[3];
	for (i = 0; i < VR_PAGES; i++) {
		phys[i] = page_to_phys(order[i]);
		if (i > 0 && phys[i] != phys[i - 1] + PAGE_SIZE)
			runs++;
	}
	bsxe_st_note_int(ctx, "runs", runs);
	if (runs < 2) {
		bsxe_st_note_str(ctx, "why", "one-run");
		rc = BSXE_ST_SKIP;
		goto out;
	}
	/* NullMoth vmap takes the protection as int (override linux_page.c:373) */
	va = vmap(order, VR_PAGES, VM_MAP, (int)(wc ? pgprot_writecombine(PAGE_KERNEL) : PAGE_KERNEL));
	if (va == NULL) {
		rc = -2;
		goto out;
	}
	for (i = 0; i < VR_PAGES; i++) {
		vm_paddr_t got = vtophys(va + i * PAGE_SIZE + 64);

		if (got != phys[i] + 64) {
			bsxe_st_note_int(ctx, "page", i);
			bsxe_st_note_hex(ctx, "got", (unsigned long long)got);
			rc = -3;
			goto out;
		}
	}
	for (i = 0; i < VR_PAGES; i++) {
		volatile uint32_t *w = (volatile uint32_t *)(va + i * PAGE_SIZE);

		w[5] = VR_MAGIC | i;
		w[PAGE_SIZE / 4 - 1] = VR_MAGIC | 0x100 | i;
	}
	wmb();
	for (i = 0; i < VR_PAGES; i++) {
		volatile uint32_t *r = wc ? (volatile uint32_t *)(va + i * PAGE_SIZE)
		                          : (volatile uint32_t *)page_address(order[i]);

		if (r[5] != (VR_MAGIC | i) || r[PAGE_SIZE / 4 - 1] != (VR_MAGIC | 0x100 | i)) {
			bsxe_st_note_int(ctx, "page", i);
			bsxe_st_note_hex(ctx, "word", r[5]);
			rc = -4;
			goto out;
		}
	}
out:
	if (va != NULL)
		vunmap(va);
	for (i = 0; i < VR_PAGES; i++)
		if (pg[i] != NULL)
			__free_page(pg[i]);
	return rc;
}

int bsxe_st_vmap_runs(struct bsxe_st_ctx *ctx)
{
	return vr_run(ctx, 0);
}

int bsxe_st_vmap_wc_runs(struct bsxe_st_ctx *ctx)
{
	return vr_run(ctx, 1);
}

int bsxe_st_wc_page(struct bsxe_st_ctx *ctx)
{
	struct page *p = alloc_page(GFP_KERNEL | __GFP_ZERO);
	volatile uint32_t *w;
	void *va;
	int rc = BSXE_ST_PASS;
	unsigned i;

	if (p == NULL)
		return -1;
	if (set_pages_wc(p, 1) != 0) {
		rc = -2;
		goto out;
	}
	bsxe_st_note_int(ctx, "memattr", (long long)pmap_page_get_memattr(p));
	if (pmap_page_get_memattr(p) != VM_MEMATTR_WRITE_COMBINING) {
		rc = -3;
		goto out;
	}
	va = kmap(p);
	if (va == NULL || virt_to_page(va) != p) {
		bsxe_st_note_str(ctx, "view", "kmap");
		rc = -4;
		goto out;
	}
	w = va;
	for (i = 0; i < PAGE_SIZE / 4; i += 16)
		w[i] = VR_MAGIC | i;
	kunmap(p);                     /* writes the dirty lines out (nmx_kunmap_flush) */
	va = kmap_local_page(p);
	if (virt_to_page(va) != p) {
		bsxe_st_note_str(ctx, "view", "kmap_local");
		rc = -4;
		goto out;
	}
	kunmap_local(va);
	va = page_address(p);
	if (va == NULL || virt_to_page(va) != p) {
		bsxe_st_note_str(ctx, "view", "page_address");
		rc = -4;
		goto out;
	}
	clear_page(va);                /* zeroes and writes the lines out (nmx_clear_page) */
	w = va;
	for (i = 0; i < PAGE_SIZE / 4; i++) {
		if (w[i] != 0) {
			bsxe_st_note_int(ctx, "word", i);
			rc = -5;
			goto out;
		}
	}
	/* informational: an address-based request records no attribute on macOS */
	(void)set_memory_wc((unsigned long)(uintptr_t)va, 1);
	bsxe_st_note_int(ctx, "set-memory-wc-recorded",
	    pmap_page_get_memattr(p) == VM_MEMATTR_WRITE_COMBINING);
	(void)set_memory_wb((unsigned long)(uintptr_t)va, 1);
out:
	(void)set_pages_wb(p, 1);
	if (rc == BSXE_ST_PASS && pmap_page_get_memattr(p) != VM_MEMATTR_WRITE_BACK)
		rc = -6;
	__free_page(p);
	return rc;
}

static const unsigned ka_sizes[] = { 1, 8, 16, 24, 32, 48, 64, 100, 128, 256, 512, 1000, 1024, 2048, 4095, 4096,
                                     8192, 12288 };

int bsxe_st_kmalloc_align(struct bsxe_st_ctx *ctx)
{
	unsigned i, j;

	for (i = 0; i < nitems(ka_sizes); i++) {
		unsigned sz = ka_sizes[i];
		unsigned char *p = kmalloc(sz, GFP_KERNEL);
		unsigned char *z;
		uintptr_t a = (uintptr_t)p;
		int pow2 = (sz & (sz - 1)) == 0;

		if (p == NULL)
			return -1;
		if ((a & 7) != 0 || (pow2 && sz <= PAGE_SIZE && (a & (sz - 1)) != 0)) {
			bsxe_st_note_int(ctx, "size", sz);
			bsxe_st_note_hex(ctx, "addr", a);
			kfree(p);
			return -2;
		}
		memset(p, 0xa5, sz);
		kfree(p);
		z = kzalloc(sz, GFP_KERNEL);
		if (z == NULL)
			return -1;
		for (j = 0; j < sz; j++) {
			if (z[j] != 0) {
				bsxe_st_note_int(ctx, "size", sz);
				kfree(z);
				return -3;
			}
		}
		kfree(z);
	}
	bsxe_st_note_int(ctx, "sizes", (long long)nitems(ka_sizes));
	return BSXE_ST_PASS;
}

MALLOC_DEFINE(M_BSXE_ST, "bsxe_st", "BigSurfXe self-test stand-in for DRM_MEM_MANAGED");

static const unsigned df_sizes[] = { 64, PAGE_SIZE, PAGE_SIZE + 1, 3 * PAGE_SIZE };

int bsxe_st_drmm_free_type(struct bsxe_st_ctx *ctx)
{
	unsigned i;

	for (i = 0; i < nitems(df_sizes); i++) {
		uint64_t before_k = 0, before_t = 0, after_k = 0;
		int attempt;

		/* another thread's kmalloc can move M_KMALLOC; retry the measurement once before calling it a leak */
		for (attempt = 0; attempt < 2; attempt++) {
			void *p;

			before_k = __atomic_load_n(&M_KMALLOC->ks_inuse, __ATOMIC_RELAXED);
			before_t = __atomic_load_n(&M_BSXE_ST->ks_inuse, __ATOMIC_RELAXED);
			p = kzalloc(df_sizes[i], GFP_KERNEL);   /* as drmm_kzalloc */
			if (p == NULL)
				return -1;
			free(p, M_BSXE_ST);                     /* as drmm_kfree: free(p, DRM_MEM_MANAGED) */
			after_k = __atomic_load_n(&M_KMALLOC->ks_inuse, __ATOMIC_RELAXED);
			if (__atomic_load_n(&M_BSXE_ST->ks_inuse, __ATOMIC_RELAXED) != before_t) {
				bsxe_st_note_int(ctx, "size", df_sizes[i]);
				return -2;
			}
			if (after_k == before_k)
				break;
		}
		if (after_k != before_k) {
			bsxe_st_note_int(ctx, "size", df_sizes[i]);
			bsxe_st_note_int(ctx, "kmalloc-delta", (long long)(after_k - before_k));
			return -3;
		}
	}
	bsxe_st_note_int(ctx, "sizes", (long long)nitems(df_sizes));
	return BSXE_ST_PASS;
}
