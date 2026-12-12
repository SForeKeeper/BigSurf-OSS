/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_CONTROL_SERVER_FIXTURE_H
#define BIGSURF_CONTROL_SERVER_FIXTURE_H
#ifndef BS_CONTROL_SERVER_TESTING
#error "Host fixture requires BS_CONTROL_SERVER_TESTING; never ship these seams"
#endif
#include "../ControlServer.h"
#include <xpc/xpc.h>
/* Trusted host-only transport boundaries. No identity is added to the wire.
 * Callbacks (except console/clock/cleared/freshConsole) run on admission;
 * console, clock and cleared must be thread-safe and nonblocking. No callback may
 * synchronously re-enter fixture APIs. Context lives through final server
 * release (normally owned by the executor's retain/release hooks). */
struct BSControlServerFixture {
    void *context;
    uid_t (*euid)(void *context, void *trustedPeer);
    BSControlConsoleLookup console;
    uint64_t (*clockNs)(void *context);
    xpc_object_t (*makeReply)(void *context, xpc_object_t inbound);
    void (*sendReply)(void *context, void *trustedPeer, xpc_object_t reply);
    /* Observe owned memory AFTER BSSecretClear, before reuse/free. */
    void (*cleared)(void *context, const void *bytes, size_t length);
    void (*completed)(void *context);
    /* Optional potentially blocking provider refresh on consoleQueue, invoked
     * by public worker revalidation, never admission/completion/Stop. */
    void (*freshConsole)(void *context);
    /* Optional, with console NULL: run the server's real console cache,
     * notification and self-healing logic on top of this sampler (in place
     * of SCDynamicStoreCopyConsoleUser). Writes the console user's uid and
     * name (empty when there is none) and returns 0, or -1 when the store has
     * no console record. Runs on the console queue; must be thread-safe. */
    int (*sampleConsole)(void *context, uid_t *uid, char *name, size_t capacity);
};
struct BSControlServerFixtureCounts { unsigned peers, reads, mutations; };
BSControlServer *BSControlServerFixtureCreate(const struct BSControlServerConfig *,
    const struct BSControlServerFixture *);
uint64_t BSControlServerFixtureOpen(BSControlServer *, void *trustedPeer);
/* Native connection admission: like Open, but a refused non-root peer first
 * gets one fresh console sample and retry (as the native listener does), and
 * a still refused peer gets the typed refusal reply to firstMessage through
 * sendReply. Returns the peer identifier (the caller then submits
 * firstMessage) or 0 when refused. */
uint64_t BSControlServerFixtureAccept(BSControlServer *, void *trustedPeer, xpc_object_t firstMessage);
/* sampleConsole mode: deliver a console-change notification. */
void BSControlServerFixtureConsoleNotify(BSControlServer *);
void BSControlServerFixtureSubmit(BSControlServer *, uint64_t peer, xpc_object_t);
void BSControlServerFixtureClose(BSControlServer *, uint64_t peer);
/* After changing the trusted snapshot, emulate native observer retirement of
 * idle peers, without injecting a request or native console registration. */
void BSControlServerFixtureConsoleChanged(BSControlServer *);
/* Deterministic dispatched-but-not-running cancellation. Stop resumes it. */
void BSControlServerFixturePauseExecutor(BSControlServer *, int paused);
struct BSControlServerFixtureCounts BSControlServerFixtureCounts(BSControlServer *);
#endif
