/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_BROKER_EXECUTOR_H
#define BIGSURF_BROKER_EXECUTOR_H
#include "ControlServer.h"
#include "ProfileStore.h"
#include "SupplicantControl.h"

/* Operation executor for the WiFi broker (ControlProtocol v2).
 *
 * BSBrokerExecute is the BSControlExecute callback. It honours the contract in
 * ControlServer.h: request/authorization/reply/server are borrowed for the
 * call only, every reply gets an explicit result, ControlPolicy context
 * validation (broker epoch, expected store generation) runs under the
 * executor's serialization BEFORE any handle is resolved, and
 * BSControlServerRevalidate runs immediately before every commit (inside
 * BSProfileStoreApply's beforePublish hook for profile writes; directly before
 * the supplicant command or respawn otherwise). Reads may run concurrently
 * with each other and with the one mutation.
 *
 * wpa_supplicant remains the only authentication owner. The executor reaches
 * it only through the typed, allowlisted SupplicantControl operations exposed
 * by the backend below; no request text is forwarded. Replies never carry
 * credentials, private profile/credential IDs, filenames or upstream text.
 *
 * Join intent (in memory, reset to AUTOMATIC at every daemon start):
 *   AUTOMATIC  every profile enabled; upstream joins by priority/visibility.
 *   SELECTED   after CONNECT: only that profile is enabled (SELECT_NETWORK at
 *              runtime; re-rendered the same way for every later RECONFIGURE
 *              or explicit respawn). Forgetting it switches to NONE.
 *   NONE       after DISCONNECT: every profile is rendered disabled=1, so a
 *              later RECONFIGURE or respawn does not join until CONNECT.
 *
 * Applying a committed profile change re-renders station.conf with the current
 * intent and sends RECONFIGURE. Upstream RECONFIGURE deauthenticates the
 * current network before reloading (wpa_supplicant_reload_configuration), so
 * any applied profile write briefly drops an existing link. Superseded
 * credential revisions are retired only after the runtime no longer
 * references them: a successful RECONFIGURE, or a reaped child observed
 * before the next mutation.
 *
 * Profile handles are HMAC-SHA256(per-installation key, private profile ID),
 * truncated to 64 nonzero bits (BSProfileStoreHandleKey). They are stable for
 * a saved profile across broker restarts and reinstalls that keep the store,
 * reveal nothing about the ID, and are never authorization: every request
 * still names the current brokerEpoch (random per start).
 *
 * Driver lease loss. The supervised supplicant owns the kernel lease. When the
 * kernel reports a terminal fault, the backend closes its lease for good and
 * reports EVENT_INTERFACE_DISABLED upstream, so the child stays alive but can
 * do nothing. The executor treats "child RUNNING, its control interface
 * answers with wpa_state INTERFACE_DISABLED, and the kernel observer reports
 * no bound owner" as a terminal lease loss. (Radio OFF and quiesced recovery
 * resets also show INTERFACE_DISABLED, but keep the lease bound; upstream
 * opens its control interface only after the driver bound.) While it holds:
 *   STATUS     serviceState FAILED and lastError DRIVER_FAILED (the kernel
 *              published a terminal recovery state or an exhausted recovery
 *              budget) or DRIVER_LEASE_LOST (any other cause).
 *   CONNECT, SCAN, RADIO   UNAVAILABLE, NOT_COMMITTED; nothing is sent.
 *   profile writes         committed, NOT applied (no RECONFIGURE).
 * Recovery (BSBrokerExecutorCheckLease, driven about once a second by the
 * daemon): the first loss, and any loss at least
 * BS_BROKER_LEASE_RESTART_INTERVAL_NS after the previous automatic restart,
 * replaces the child once (stop, reap, spawn: the fresh bind resets the
 * kernel recovery budget). Any other loss only stops the child, so STATUS
 * reports FAILED with the lease error and nothing restarts by itself; an
 * authorized CONNECT (respawn into that selection) or RADIO ON (respawn with
 * the current intent, when the kernel intent is already ON) then starts
 * exactly one new child per request. This bounds automatic restarts to one
 * per ten minutes and never loops. The error stays as lastError history
 * until the next CONNECTED event or explicit respawn. */

/* Kernel observation through an unbound observer connection (never binds). */
struct BSBrokerDriverObservation {
    uint32_t capabilities, bound, authorized;
    uint64_t generation;
    /* RADIO_STATUS (BS_SUPPLICANT_CAP_RADIO_POWER only); radioValid=0 when the
     * capability is absent or the read failed. Raw BS_SUPPLICANT_RADIO_*. */
    uint32_t radioValid, radioIntent, radioState;
    /* Lease-health history the kernel publishes as BigSurfWiFi IORegistry
     * properties (healthValid=0 when not read). They persist across rebinds,
     * so they only classify an observed lease loss, never detect one:
     * registryBound SupplicantBound, runtimeFailure RuntimeFailure
     * (bigsurf::Error, 0 when absent), recoveryExhausted
     * RecoveryBudgetExhausted, recoveryFailed RecoveryState "failed" or
     * "failed-dma-quarantined". */
    uint32_t healthValid, registryBound, runtimeFailure, recoveryExhausted, recoveryFailed;
};
/* Minimum spacing between automatic lease-loss restarts. */
#define BS_BROKER_LEASE_RESTART_INTERVAL_NS (600ULL*1000ULL*1000ULL*1000ULL)
/* Join intent. A CONNECT selects one profile (SELECT_NETWORK disables the
 * others). After this many NETWORK-NOT-FOUND scans in a row, or when the
 * selected profile is forgotten, the broker returns to automatic join of every
 * saved profile; DISCONNECT alone leaves no automatic join. */
#define BS_BROKER_SELECTION_MISSES 3U

enum BSBrokerChildState {
    BS_BROKER_CHILD_NONE=0,     /* never started */
    BS_BROKER_CHILD_RUNNING,
    BS_BROKER_CHILD_STOPPING,
    BS_BROKER_CHILD_EXITED      /* reaped (or lost); explicit CONNECT respawns */
};

/* Production wires these to SupplicantControl on its own serial queue, the
 * supervisor on the lifecycle queue and a mutex-guarded observer connection.
 * All callbacks must be thread-safe; the executor calls them without holding
 * its state lock (it may hold its commit lock). context lives until release. */
struct BSBrokerBackend {
    void *context;
    enum BSControlOutcome (*mutate)(void *context, enum BSControlMutation operation, uint32_t networkId);
    enum BSControlOutcome (*status)(void *context, struct BSControlStatus *status);
    enum BSControlOutcome (*networkMap)(void *context, struct BSControlNetworkMap *map);
    enum BSControlOutcome (*bss)(void *context, int first, uint32_t previousId, struct BSControlBss *bss);
    /* 0 with a fresh observation, -1 when unavailable. */
    int (*observe)(void *context, struct BSBrokerDriverObservation *observation);
    enum BSBrokerChildState (*childState)(void *context);
    /* Explicit restart of an EXITED/NONE child after config was written.
     * 0 when a child was spawned. Must refuse during shutdown. */
    int (*respawn)(void *context);
    /* Atomically replace station.conf with credential-free text. */
    int (*writeConfig)(void *context, const char *text);
    uint64_t (*clockNs)(void *context);
    void (*release)(void *context); /* optional, at final executor release */
    /* Optional: stop the RUNNING child after a terminal lease loss and, when
     * respawn is nonzero, spawn its single replacement once it is reaped.
     * error is the BS_CONTROL_ERROR_* recorded; observation is for numeric
     * diagnostics only. 0 when the stop was initiated. */
    int (*replaceChild)(void *context, int respawn, uint32_t error,
                        const struct BSBrokerDriverObservation *observation);
};

typedef struct BSBrokerExecutor BSBrokerExecutor;

/* Takes ownership of an open profile store (moved; *store is reset to closed)
 * and of backend->context on success only. document must be the store's
 * current canonical load; handleKey is that store's BSProfileStoreHandleKey
 * (copied, cleared at release). Epoch is random and nonzero per creation.
 * Returns one reference. */
BSBrokerExecutor *BSBrokerExecutorCreate(const char *root, struct BSProfileStore *store,
    const struct BSProfileDocument *document, const unsigned char handleKey[BS_PROFILE_HANDLE_KEY_BYTES],
    const struct BSBrokerBackend *backend);
void BSBrokerExecutorRetain(void *executor);
void BSBrokerExecutorRelease(void *executor);
uint64_t BSBrokerExecutorEpoch(const BSBrokerExecutor *executor);
/* Refuse further mutations (STATUS reports STOPPING). Idempotent. */
void BSBrokerExecutorShutdown(BSBrokerExecutor *executor);
/* From the monitor handler: classify an upstream event. Text is parsed here
 * and never retained. */
void BSBrokerExecutorNoteEvent(BSBrokerExecutor *executor, const struct BSControlEvent *event);
/* From the lifecycle queue after a reap. A recorded lease error is kept as
 * lastError; otherwise the exit itself is. */
void BSBrokerExecutorNoteChildExit(BSBrokerExecutor *executor);
/* Lease-loss policy step (see above), and with the lease held the end of a
 * selection that BS_BROKER_SELECTION_MISSES scans did not find. Serialized with mutations; calls the
 * backend's status/observe/replaceChild, so never call it from the control
 * or lifecycle queue. */
void BSBrokerExecutorCheckLease(BSBrokerExecutor *executor);

/* The BSControlExecute callback; executorContext is the BSBrokerExecutor. */
void BSBrokerExecute(void *context, BSControlServer *server, const struct BSControlRequest *request,
                     const struct BSControlAuthorization *authorization, struct BSControlReply *reply);

/* Exposed for tests: upstream BSS flags text to BS_CONTROL_SECURITY_* bits.
 * PMF bits are never set: flags text does not carry MFPC/MFPR. */
uint32_t BSBrokerSecurityBits(const char *flags);
#endif
