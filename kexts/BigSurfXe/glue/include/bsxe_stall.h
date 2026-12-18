/* SPDX-License-Identifier: MIT */
/*
 * #741: the commit-worker stall readout (glue/xe/bsxe_stall.c, built in every profile). The fork edits that feed it
 * (E-KMS-TAIL, E-NMX-LOCKTIME, E-NMX-VMTIME) declare the functions they call themselves, with these row numbers.
 */
#ifndef BSXE_STALL_H
#define BSXE_STALL_H

#include <stdint.h>

#define BSXE_STALL_TAIL_PHASES 7	/* fence, dsb, deps, dc-off, arm, flip-done, end (E-KMS-TAIL marks 1-7) */
#define BSXE_STALL_CLEANUP_PHASES 3	/* dsb-free, planes, put */
#define BSXE_STALL_SLOW_NS 1000000ULL	/* "slow": at least 1 ms */
#define BSXE_STALL_FLOOR_NS 100000ULL	/* the lock rows note holds and waits from 100 us */
#define BSXE_STALL_RING 8		/* the newest slow events each row keeps */

enum bsxe_stall_row {
	BSXE_STALL_TAIL_PLAIN = 0,
	BSXE_STALL_TAIL_CURSOR = BSXE_STALL_TAIL_PLAIN + BSXE_STALL_TAIL_PHASES,
	BSXE_STALL_CLEANUP = BSXE_STALL_TAIL_CURSOR + BSXE_STALL_TAIL_PHASES,
	BSXE_STALL_MTX_HOLD = BSXE_STALL_CLEANUP + BSXE_STALL_CLEANUP_PHASES,	/* 17 */
	BSXE_STALL_MTX_WAIT,	/* 18 */
	BSXE_STALL_SX_HOLD,	/* 19 */
	BSXE_STALL_SX_WAIT,	/* 20 */
	BSXE_STALL_VM_ALLOC_CONTIG,	/* 21 */
	BSXE_STALL_VM_ALLOC,	/* 22 */
	BSXE_STALL_VM_FREE,	/* 23 */
	BSXE_STALL_VM_MAP,	/* 24 */
	BSXE_STALL_VM_UNMAP,	/* 25 */
	BSXE_STALL_USERPTR_PREPARE,
	BSXE_STALL_USERPTR_WALK,
	BSXE_STALL_USERPTR_REGISTRY,
	BSXE_STALL_ROWS,
	/* Capture-only stages skip the always-on stall table. */
	BSXE_CAPTURE_USERPTR_SG = BSXE_STALL_ROWS,
	BSXE_CAPTURE_USERPTR_BIND,
	BSXE_CAPTURE_ROWS
};

#ifdef __cplusplus
extern "C" {
#endif
extern int bsxe_gpu_stats;
uint64_t bsxe_stall_now(void);
void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size, uintptr_t site, uintptr_t other,
		     const char *name);
/* The registry row stores elapsed reservation ticks and new PFNs in the site/other slots. */
#define BSXE_STALL_REGISTRY_FAILED UINTPTR_MAX
static inline void bsxe_stall_userptr_registry(uint64_t start, uint64_t reserve_ticks, uint64_t end,
                                              uint64_t pages, uintptr_t new_records)
{
	bsxe_stall_note(BSXE_STALL_USERPTR_REGISTRY, start, end, pages, reserve_ticks, new_records, 0);
}
void bsxe_stall_tail(const uint64_t *t, int cursor);
void bsxe_stall_cleanup(const uint64_t *t);
int bsxe_stall_format(char *buf, unsigned long size);
void bsxe_stall_reset(void);
void bsxe_stall_arm(void);
int bsxe_stall_capture_userptr(int pid);
uint64_t bsxe_stall_userptr_tick(void);
/* An explicitly armed import still needs its outer phase boundaries when global profiling is disabled. */
static inline uint64_t bsxe_stall_import_start(void)
{
    return bsxe_gpu_stats ? bsxe_stall_now() : bsxe_stall_userptr_tick();
}
void bsxe_stall_userptr_sg(uint64_t start, uint64_t dma_start, uint64_t dma_end, uint64_t pages);
#include "bsxe_bind_probe.h"
unsigned long bsxe_stall_userptr_snapshot_size(void);
int bsxe_stall_format_userptr(char *buf, unsigned long size, void *snapshot);
#ifdef __cplusplus
}
#endif

#endif
