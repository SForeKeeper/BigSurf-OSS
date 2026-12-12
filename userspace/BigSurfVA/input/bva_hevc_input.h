/* SPDX-License-Identifier: MIT
 * Opt-in hooks in the existing libva-utils hevcencode, not a second encoder.
 */
#ifndef BIGSURF_VA_HEVC_INPUT_H
#define BIGSURF_VA_HEVC_INPUT_H
#include <stdio.h>
#include <va/va.h>
int bva_hevc_enabled(void);
/* Called at main entry BEFORE VA startup. Private Mach check-in preserves the
 * original bootstrap and receives one non-global snapshot send right. */
void bva_hevc_prepare(void);
/* File mode: one NV12 frame, page-multiple allocation, aligned encode size.
 * IOSurface mode: private Mach right, snapshot ID metadata and completion FD
 * (one byte 1 means producer finished). No ID lookup or global fallback.
 * Producer must hold the snapshot immutable until process exits.
 */
void bva_hevc_setup(VADisplay, VASurfaceID *, unsigned, unsigned, unsigned,
                    FILE *, unsigned, unsigned, int);
void bva_hevc_close(void);
void bva_hevc_note_upload(void);
#endif
