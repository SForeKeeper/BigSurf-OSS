/* SPDX-License-Identifier: GPL-2.0-or-later */
/* bigsurf-btctl entry point: production IOKit boundary + BTControl core. */
#include "BTIOKit.h"
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t stopRequested;
static void on_signal(int signal) { (void)signal; stopRequested = 1; }

int main(int argc, char **argv) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    /* Interrupts end the bounded wait; the core then closes (unbinds) cleanly. */
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    const struct bsbt_io io = bsbt_iokit_boundary(&stopRequested);
    return bsbt_main(&io, argc, argv, stdout, stderr);
}
