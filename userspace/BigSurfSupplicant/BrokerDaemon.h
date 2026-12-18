/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_BROKER_DAEMON_H
#define BIGSURF_BROKER_DAEMON_H
#include "BrokerExecutor.h"
#include "ServiceRuntime.h"

/* Long-lived root broker: one supervised wpa_supplicant child plus the typed
 * XPC control server. Queues:
 *   lifecycle  supervisor (spawn, proc-exit source, SIGKILL timer, reaping)
 *   control    SupplicantControl command and monitor connections
 *   executor   ControlServer's concurrent worker queue (BrokerExecutor)
 *   main       SIGTERM dispatch source only
 *   lease      BSBrokerExecutorCheckLease, about once a second
 * Nothing in the process calls wait()/waitpid(-1); only the supervisor reaps
 * its own child. A child exit is reported in STATUS and never restarted
 * automatically: an authorized CONNECT or a service restart spawns again.
 * The one exception is a terminal driver lease loss (BrokerExecutor.h): the
 * executor may replace a live but lease-less child at most once per ten
 * minutes (SIGTERM, reap, then one spawn on the lifecycle queue); otherwise
 * it only stops it. The broker loads or creates the per-installation profile
 * handle key (BSProfileStoreHandleKey) before serving; a key that violates
 * the private-file policy is a startup failure (78).
 * SIGTERM stops admission, stops the child (SIGTERM, SIGKILL after 5 s, reap
 * bound 2 s), waits at most 1 s for in-flight executor work and exits 0. */

struct BSBrokerDaemonHooks {
    void *context;
    /* Create and start the control server; NULL on failure. */
    BSControlServer *(*startServer)(void *context, const struct BSControlServerConfig *config);
    /* Unbound kernel observation (production: IOKit observer connection). */
    int (*observe)(void *context, struct BSBrokerDriverObservation *observation);
    /* Optional: called once on the main queue when the broker is serving. */
    void (*ready)(void *context, BSControlServer *server, BSBrokerExecutor *executor);
};

/* Prepared runtime (BSServicePrepare) and validated interface name. Returns
 * an exit status only on startup failure (78 store or handle key, 71 child, 69 server);
 * otherwise runs dispatch_main and exits from the SIGTERM handler. */
int BSBrokerRunWithHooks(struct BSServiceRuntime *runtime, const char *interfaceName,
                         const struct BSBrokerDaemonHooks *hooks);
/* Production hooks: native Mach-service ControlServer and IOKit observer. */
int BSBrokerRun(struct BSServiceRuntime *runtime, const char *interfaceName);
#endif
