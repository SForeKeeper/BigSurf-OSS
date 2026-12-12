/* SPDX-License-Identifier: MIT
 * #461: linear userptr encode input. Zero-copy means zero CPU pixel copies.
 */
#ifndef BIGSURF_VA_INPUT_H
#define BIGSURF_VA_INPUT_H
#include <stddef.h>
#include <stdint.h>
#include <va/va.h>

/* Offsets are relative to allocation base, NOT plane zero. No inferred pitches. */
typedef struct {
    uintptr_t base;
    size_t size, page_size;
    uint32_t fourcc, width, height, planes;
    size_t pitch[2], offset[2];
    /* Optional verified page-backed extent; pixel bounds always use size. */
    size_t mapped_size;
} bva_layout;

typedef enum {
    BVA_OK = 0, BVA_BAD_LAYOUT = -1, BVA_NEEDS_ALIAS = -2,
    BVA_SOURCE_FAILED = -3, BVA_VA_FAILED = -4, BVA_BUSY = -5
} bva_result;

/* Source callbacks serialize producer/consumer ownership. retain must prevent
 * recycling, not merely preserve an address. wait must wait for GPU production
 * AND CPU writers; an IOSurfaceLock alone is not a producer fence.
 * The source and callback context remain alive until close succeeds.
 */
typedef struct {
    void (*retain)(void *);
    int (*wait)(void *);
    int (*lock)(void *);
    int (*describe)(void *, bva_layout *);
    void (*unlock)(void *);
    void (*release)(void *);
} bva_source_ops;

typedef struct {
    VADisplay display;
    VASurfaceID surface;
    const bva_source_ops *ops;
    void *source;
    int active;
    VAStatus va_status;
    /* Layout passed to VA for this surface. Its addresses remain valid while
     * active, including while a failed close is awaiting retry. */
    bva_layout layout;
} bva_input;

/* Stable descriptor storage: caller owns both descriptor and pointer slot.
 * Requires iHD patch 0007 to preserve NV12 sub-row plane offsets.
 * BVA_NEEDS_ALIAS means GPU byte-addressable staging/alias support is needed;
 * never silently shift pixels or perform a CPU fallback.
 */
bva_result bva_input_descriptor(const bva_layout *, VASurfaceAttribExternalBuffers *, uintptr_t *);
bva_result bva_input_open(bva_input *, VADisplay, const bva_source_ops *, void *);
/* Sync then unbind/destroy BEFORE unlocking/releasing. A VA failure leaves the
 * source held for retry; caller must not overwrite/free it or discard input.
 */
bva_result bva_input_close(bva_input *);
#endif
