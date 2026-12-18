/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_WIFI_CLI_H
#define BIGSURF_WIFI_CLI_H
#include "ControlClient.h"
#include <stdio.h>

/* bigsurf-wifi command entry, separated from main() so tests can drive it
 * in-process. Exit codes: */
enum BSWifiCliExit {
    BS_WIFI_EXIT_OK = 0,
    BS_WIFI_EXIT_REFUSED = 1,      /* the broker (or a local check) definitely did not do it */
    BS_WIFI_EXIT_USAGE = 2,
    BS_WIFI_EXIT_UNAVAILABLE = 3,  /* no broker reply to a read; nothing changed */
    BS_WIFI_EXIT_UNKNOWN = 4,      /* a mutation's outcome is unknown */
    BS_WIFI_EXIT_PROTOCOL = 5      /* malformed or untrusted broker reply */
};

struct BSWifiCliEnvironment {
    FILE *out, *err;
    /* Secrets come only from here: a terminal (read with echo disabled via
     * readpassphrase on /dev/tty) or, when not a terminal, exact bytes to EOF
     * with one trailing newline removed. Never argv or the environment. */
    int secretDescriptor;
    /* Returns a new client per invocation (production: BSControlClientCreate).
     * The CLI destroys it before returning. */
    BSControlClient *(*connect)(void *context);
    void *context;
    /* Scan polling bounds; zero selects the defaults (500 ms, 20 polls). */
    unsigned pollIntervalMs, pollLimit;
};
int BSWifiCliRun(int argc, char **argv, const struct BSWifiCliEnvironment *environment);
#endif
