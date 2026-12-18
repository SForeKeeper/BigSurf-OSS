/* SPDX-License-Identifier: MIT */
/*
 * D4a item 3 (#100): the per-IOSurface write fence, BigSurfXe's stand-in for a dma-buf's dma_resv write fence.
 *
 * Userspace records the fence of the exec that wrote a surface with BSXE_DRM_IOCTL_SURFACE_WRITE_FENCE on its DRM
 * file, naming the exec's signal syncobj, as Mesa's WSI attaches the submit's fence to the buffer on Linux. The
 * display (BigSurfAccel) arms a callback on that fence through the BigSurfXeDrmNub platform functions
 * "bsxeSurfaceWaitArm" (a = struct BsxeSurfaceWait *) and "bsxeSurfaceWaitEnd" (a = BsxeSurfaceWait.wait).
 *
 * The ioctl part needs the kernel's or userspace's __u32 and _IOW, so it is C only; the wait interface is plain C
 * with <stdint.h> types so the C++ nub can include it.
 */
#ifndef BSXE_SURFACE_FENCE_H
#define BSXE_SURFACE_FENCE_H

#include <stdint.h>

#ifndef __cplusplus
struct bsxe_surface_write_fence {
	__u32 surface_id;	/* IOSurfaceID */
	__u32 syncobj;		/* syncobj handle on this DRM file; its current fence is recorded */
	__u32 flags;		/* 0 */
	__u32 pad;		/* 0 */
};

/* 0x45/0x46 are reserved for fence transfer (userspace/BigSurfXe/include/bsxe_drm_uapi.h), 0x47 is xetool's unknown probe */
#define BSXE_DRM_IOCTL_SURFACE_WRITE_FENCE _IOW('N', 0x48, struct bsxe_surface_write_fence)

struct drm_file;
/* Returns 0 or a positive errno: EINVAL (flags, pad, syncobj without a fence), ENOENT (unknown handle), ENOSPC. */
int bsxe_surface_fence_set(struct drm_file *file, const struct bsxe_surface_write_fence *arg);
#endif

struct BsxeSurfaceWait {		/* version 2 */
	uint32_t version;		/* in: 2 (1 is refused: the identity field moved it) */
	uint32_t surface;		/* in: IOSurfaceID */
	uint64_t identity;		/* in: the caller's identity for that surface (its IOSurface pointer), 0 unknown */
	void (*fn)(void *ctx);		/* in: called once when the fence signals; thread context, a mutex held */
	void *ctx;			/* in */
	uint32_t state;			/* out: 0 no fence recorded, 1 recorded fence already signaled, 2 armed */
	uint32_t pad;
	void *wait;			/* out: set when state == 2; pass to bsxeSurfaceWaitEnd exactly once */
};

/* #676: the table is keyed by the surface ID *and* the identity the consumer attaches with; an IOSurfaceID the
 * kernel reuses after a destroy no longer returns the old surface's fence. */
#define BSXE_SURFACE_WAIT_VERSION 2
#define BSXE_SURFACE_WAIT_NONE 0
#define BSXE_SURFACE_WAIT_SIGNALED 1
#define BSXE_SURFACE_WAIT_ARMED 2

#ifdef __cplusplus
extern "C" {
#endif
/* Returns 0, or ENOMEM when the wait record cannot be allocated (state and wait are then unset). */
int bsxe_surface_wait_arm(struct BsxeSurfaceWait *w);
/* Removes the callback if still queued, drops the fence reference, frees the record. */
void bsxe_surface_wait_end(void *wait);
/* Gate close: drops every slot's fence. Armed waits keep their own reference until bsxe_surface_wait_end. */
void bsxe_surface_fence_reset(void);
#ifdef __cplusplus
}
#endif

#endif
