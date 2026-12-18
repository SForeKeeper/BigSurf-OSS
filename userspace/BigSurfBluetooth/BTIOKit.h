/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BIGSURF_BT_IOKIT_H
#define BIGSURF_BT_IOKIT_H
#include "BTControl.h"
#include <signal.h>
#include <mach/port.h>
/* stop is polled between bounded waits (SIGINT/SIGTERM). */
struct bsbt_io bsbt_iokit_boundary(volatile sig_atomic_t *stop);
/* Borrowed receive right after map_queue; cancel any dispatch receive source
 * and await its cancellation handler before close releases this right. */
mach_port_t bsbt_iokit_notification_port(const struct bsbt_io *io);
/* Consume at most 64 wakeups without waiting. Contents are never interpreted.
 * Returns the wakeup count, or -1 for an invalid/failed receive right. */
int bsbt_iokit_drain_notifications(mach_port_t port);
#endif
