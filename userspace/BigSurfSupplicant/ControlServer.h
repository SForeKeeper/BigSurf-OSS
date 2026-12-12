/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_CONTROL_SERVER_H
#define BIGSURF_CONTROL_SERVER_H
#include "ControlPolicy.h"

#define BS_CONTROL_MACH_SERVICE "org.bigsurf.wifi.control"
#define BS_CONTROL_REQUEST_KEY "request"
#define BS_CONTROL_REPLY_KEY "reply"
#define BS_CONTROL_SERVER_MAX_PEERS 16U
/* Includes both executing and dispatched-but-not-yet-executing reads. */
#define BS_CONTROL_SERVER_MAX_READS 4U
/* Eight initial tokens, one every 125 ms. Exhaustion closes the peer (no
 * error reply); malformed requests also consume tokens. Native closing peers
 * occupy a slot until libxpc finalization, bounding disconnect churn. */
#define BS_CONTROL_SERVER_RATE_BURST 8U
#define BS_CONTROL_SERVER_RATE_INTERVAL_NS 125000000ULL

typedef struct BSControlServer BSControlServer;

/* Synchronous, on a separate concurrent executor queue, never the admission or
 * console-observer queue. At most four reads and one mutation can be outstanding;
 * the executor must support concurrent reads and a concurrent mutation safely.
 * Request, authorization, reply and server are BORROWED until this call returns.
 * Do not retain their addresses or launch asynchronous work using them. Reply
 * storage is zero (including radio UNKNOWN) EXCEPT result starts UINT32_MAX;
 * executor MUST set an explicit result. Fill typed, credential-free fields only,
 * leaving reserved bytes zero. The transport owns version/size/op/id.
 *
 * Authorization precedes ALL handle resolution. Before resolving handles the
 * executor must validate broker epoch/store generation using ControlPolicy.
 * Immediately before committing each mutation it MUST call
 * BSControlServerRevalidate(server, authorization), under its own commit/state
 * serialization, and abort unless OK. The transport's post-execution check is
 * not a substitute: it cannot undo side effects. Cancellation cannot interrupt
 * an executing callback or wipe memory it is still borrowing. If authorization
 * changes before release, the server discards the payload and closes the peer,
 * rather than reporting NOT_COMMITTED after a possibly committed mutation.
 * Clients MUST treat a lost mutation reply as outcome unknown, never rollback;
 * reconnect, authorize afresh and refresh broker/store state before retrying. */
typedef void (*BSControlExecute)(void *context, BSControlServer *server,
    const struct BSControlRequest *request,
    const struct BSControlAuthorization *authorization, struct BSControlReply *reply);

struct BSControlServerConfig {
    BSControlExecute execute;
    void *executorContext;
    /* Required together for non-NULL context. Create retains once; release is
     * called once only after all callbacks/transport references have drained.
     * They must be thread-safe and nonblocking. NULL context may omit both.
     * releaseContext can run on any queue and must not wait on this server.
     * These hooks also own any state the executor uses for commit validation. */
    void (*retainContext)(void *context);
    void (*releaseContext)(void *context);
};

/* Create does not register a service, observe the console or launch anything.
 * Returns one caller-owned reference. No context ownership change on failure. */
BSControlServer *BSControlServerCreate(const struct BSControlServerConfig *config);
void BSControlServerRetain(BSControlServer *server);
/* Stop before releasing the last caller-owned reference of a started server.
 * References borrowed by execute must not be released by the executor. */
void BSControlServerRelease(BSControlServer *server);
/* Starts the fixed SYSTEM Mach-service listener and console-change observer.
 * A future supervisor supplies the MachServices registration; this API neither
 * installs launchd files nor launches a child. Clients use privileged/system
 * Mach-service lookup. A successful return means configured/resumed, not proof
 * that launchd registration or any native peer handshake succeeded. Start once.
 * Initial console sampling is asynchronous; non-root admission is unavailable
 * until it completes. Admission uses a coherent cached snapshot; workers and
 * mandatory commit checks refresh the native console off admission. Unauthorized
 * identities cannot reserve peer slots. Observed console changes retire idle
 * non-root sessions without waiting for a request; root connections may remain.
 * Closing native peers retain their slots until libxpc finalization. */
int BSControlServerStart(BSControlServer *server);
/* Idempotent synchronous admission barrier. Cancels peers/listener and drops
 * reply routes, but NEVER waits for an executor. No result is sent after this
 * barrier. Dispatched, not-yet-running request copies are cleared immediately;
 * executing copies are cleared on callback return. Outstanding callbacks retain
 * server/context until they return. Caller can use releaseContext as its final
 * drain notification after dropping its own server reference. Native observer
 * teardown is also asynchronous and retained until its OS calls finish. */
void BSControlServerStop(BSControlServer *server);
/* Thread-safe, also supports read snapshots. Rejects stopped, unauthorized or
 * changed console sessions, including observed away/back-to-same-UID changes.
 * This performs a fresh native console lookup on the separate console queue:
 * call off admission/lifecycle queues, normally from the executor immediately
 * before commit. OS lookup stalls may block the worker, never admission/Stop;
 * memory remains retained. A fresh post-execution check also runs on the worker,
 * followed by a fast cached generation/stop check at actual reply release.
 * The observer advances a coherent generation on every console notification,
 * even unchanged UID. Notification delivery and OS identity/commit races cannot
 * be made atomic by this API; native behavior requires attended verification.
 * No client supplies identity. This does not validate broker/store context or
 * perform a commit. Trusted injected snapshot callbacks must be nonblocking. */
int BSControlServerRevalidate(BSControlServer *server,
    const struct BSControlAuthorization *authorization);
#endif
