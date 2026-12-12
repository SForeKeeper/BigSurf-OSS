// SPDX-License-Identifier: GPL-2.0-or-later
/* Where the bridge's serial controller queue is blocked.
 *
 * The queue runs every IOUSBHostControllerInterface command, doorbell and
 * transfer completion. While one call on it does not return, the kernel's
 * commands go unanswered and AppleUSBUserHCI raises a command-timeout
 * exception 2 s later. The queue marks the handler it is running and, inside
 * it, the kernel-crossing call it is in; a watchdog on another queue reads
 * the marks and names both once per stall. A stall with no call marked was
 * in the bridge's own code (for example a log write).
 *
 * One writer (the controller queue) and one reader (the watchdog). Each slot
 * is a sequence lock: odd while inside, so a reader never pairs one entry's
 * site with another entry's start time. */
#ifndef BTUSB_STALL_H
#define BTUSB_STALL_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define BTUSB_STALL_REPORT_MS 1000u

struct btusb_stall_slot {
    _Atomic uint64_t seq;
    _Atomic uint64_t at;
    _Atomic(const char *) site;
};
struct btusb_stall {
    struct btusb_stall_slot handler, call;
    /* Reader-only: the handler entry already reported and its site. */
    uint64_t reportedSeq;
    const char *reportedSite;
    uint64_t reportedAt;
};

/* Controller queue. Sites are string literals. A nested enter on a slot
 * already inside is ignored, so only the outermost call is timed. */
void btusb_stall_enter_handler(struct btusb_stall *s, const char *site, uint64_t nowMs);
void btusb_stall_leave_handler(struct btusb_stall *s);
void btusb_stall_enter_call(struct btusb_stall *s, const char *site, uint64_t nowMs);
void btusb_stall_leave_call(struct btusb_stall *s);

/* Watchdog. Returns 1 and fills line once per handler entry that has run
 * thresholdMs or longer: "core stalled N ms in <handler>: <call> for M ms"
 * or "...: no kernel call marked". Once that entry has left, returns 1 once
 * more with "core stall ended after about N ms in <handler>". */
int btusb_stall_check(struct btusb_stall *s, uint64_t nowMs, unsigned thresholdMs, char *line, size_t capacity);
#endif
