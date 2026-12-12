/* SPDX-License-Identifier: MIT
 * Per-spawn private Mach channel. Inherit a SEND right in an unused registered
 * port slot; restore the parent immediately after spawn and clear only that
 * child's slot at check-in. Kernel audit trailers bind the exact peer PID.
 * No named service, global IOSurface, bootstrap/auth/responsibility changes.
 */
#ifndef BVA_CAPTURE_MACH_H
#define BVA_CAPTURE_MACH_H
#include <IOSurface/IOSurface.h>
#include <sys/types.h>
typedef struct {
    mach_port_t checkin, peer, incoming;
    pid_t expected_peer;
} bva_capture_channel;
int bva_capture_parent_channel(bva_capture_channel *);
pid_t bva_capture_spawn(bva_capture_channel *, const char *, char *const *, char *const *, int, int, int);
int bva_capture_parent_connect(bva_capture_channel *, double deadline);
int bva_capture_child_connect(bva_capture_channel *, double deadline);
int bva_capture_send_surface(bva_capture_channel *, IOSurfaceRef, unsigned sequence, double deadline);
/* Caller owns both returned surface and right until consumption finishes. */
IOSurfaceRef bva_capture_receive_surface(bva_capture_channel *, unsigned sequence, double deadline, mach_port_t *right);
void bva_capture_channel_close(bva_capture_channel *);
/* Blocking wait is called only from a background worker. */
int bva_capture_wait(pid_t, int *code, int *signaled);
#endif
