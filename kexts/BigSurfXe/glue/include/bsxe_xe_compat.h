/* SPDX-License-Identifier: MIT */
/*
 * Force-included into every xe-group unit (vendored xe sources and glue/xe/ C files) after the shim's
 * nmx_xe_compat.h (PLAN.md section 2). It holds the build-time switches the fork edits test and makes the
 * BigSurf hook declarations visible to the edited xe files, which have no #include of their own for them.
 *
 *   BSXE_NO_STOLEN          1  E-STOLEN-1: xe gets no stolen-memory manager (the scanout lives there, #36)
 *   BSXE_REGISTER           0  E-DRM-1: no drm_dev_register (and no display/OA/debugfs/hwmon register) in
 *                              D0/D1 (D14); D2 sets 1
 *   BSXE_POWERGATE_DEFAULT  0  E-PG-1: default of the xe.pg tunable read by bsxe_powergate_enabled (D13)
 *
 * Each may be overridden with -D from build-config.json; the value must stay an integer constant expression.
 */
#ifndef BSXE_XE_COMPAT_H
#define BSXE_XE_COMPAT_H

#ifndef BSXE_NO_STOLEN
#define BSXE_NO_STOLEN 1
#endif
#ifndef BSXE_REGISTER
#define BSXE_REGISTER 0
#endif
#ifndef BSXE_POWERGATE_DEFAULT
#define BSXE_POWERGATE_DEFAULT 0
#endif

/*
 * #36: the scanout lives in stolen memory, reached by the CPU only through BAR2, which no BigSurf code may
 * touch in D0-D3. With BSXE_NO_STOLEN 0, xe_ttm_stolen_mgr_init would size stolen memory and TTM could map
 * it through BAR2 (io_size), and the stolen manager would hand out BOs over the scanout. Building with
 * BSXE_NO_STOLEN 0 therefore also needs -DBSXE_ALLOW_STOLEN, a deliberate opt-in once the #36 rule is
 * lifted (review R3-F3).
 */
#if !defined(BSXE_ALLOW_STOLEN)
_Static_assert(BSXE_NO_STOLEN == 1, "BSXE_NO_STOLEN must be 1 in D0-D3 (#36: no stolen memory or BAR2 access)");
#endif

#include "bsxe_hooks.h"

/*
 * D2 K2: fork edits in xe units that add code for profile d2 only write it as BSXE_D2_ONLY(...) on the anchor's own
 * last line, not as an #if BSXE_UAPI block: a block adds lines, which moves every later __LINE__ (WARN_ON,
 * XE_IOCTL_DBG, drm_dbg) and so changes d1's code although the block preprocesses away. On one line, d1's objects
 * keep their bytes.
 */
#if BSXE_UAPI
#define BSXE_D2_ONLY(...) __VA_ARGS__
#else
#define BSXE_D2_ONLY(...)
#endif

#endif
