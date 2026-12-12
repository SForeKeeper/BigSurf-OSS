/* SPDX-License-Identifier: MIT */
#ifndef BIGSURF_VA_IOSURFACE_H
#define BIGSURF_VA_IOSURFACE_H
#include "bva_input.h"
#include <IOSurface/IOSurface.h>
/* Caller keeps this object alive until input_close succeeds. wait_producer is
 * mandatory: completion of capture/Metal/CPU production is external to VA.
 * Caller also excludes producer reuse until close; CF retention is not a fence.
 */
typedef struct {
    IOSurfaceRef surface;
    int (*wait_producer)(void *);
    void *producer;
} bva_iosurface;
extern const bva_source_ops bva_iosurface_ops;
#endif
