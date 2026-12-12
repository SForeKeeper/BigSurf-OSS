/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_CONTROL_POLICY_H
#define BIGSURF_CONTROL_POLICY_H
#include "ControlProtocol.h"
#include <stddef.h>
#include <sys/types.h>

/* Return 0 with a non-root active console UID, or -1 when unavailable.
 * Always supply the broker's console generation when observable. A nonzero
 * generation must advance on each console-session change, including an
 * away-and-back switch to the same UID. Read both values as one snapshot.
 * This callback is broker-owned, never client-provided. */
typedef int (*BSControlConsoleLookup)(void *context, uid_t *consoleUid,
                                    uint64_t *consoleGeneration);
struct BSControlAuthorization {
    uid_t peerUid;       /* transport/audit token only; never packet-derived */
    uid_t consoleUid;    /* console snapshot; zero means unavailable at start */
    uint32_t operation;
    uint32_t valid;
    uint32_t consoleAvailable;
    uint32_t reserved;
    uint64_t consoleGeneration;
};
int BSControlValidateRequest(const void *packet, size_t length);
/* Call with broker-owned current values under operation serialization, after
 * authorization and before handle resolution/commit. This does not authorize. */
int BSControlValidateContext(const void *packet, size_t length,
                             uint64_t brokerEpoch, uint64_t storeGeneration);
/* Adds final credential validation. For REPLACE_SECRET, resolvedProfileMode
 * must come from the broker's resolved handle, never from the request. */
int BSControlValidateRequestCredential(const void *packet, size_t length,
                                       uint32_t resolvedProfileMode);
/* The 802.1X metadata of a SAVE for mode 6 or 7, as the store keeps it.
 * Returns 0 only for a request whose enterprise fields are valid. */
struct BSEnterpriseProfile;
int BSControlEnterpriseFromSave(const struct BSControlRequest *request,
                                struct BSEnterpriseProfile *enterprise);
int BSControlAuthorize(uid_t trustedPeerUid, uint32_t operation,
                       BSControlConsoleLookup lookup, void *context,
                       struct BSControlAuthorization *authorization);
/* Call immediately before committing a mutation. Rejects a changed console
 * and rechecks the peer against the current console. */
int BSControlRevalidateMutation(const struct BSControlAuthorization *authorization,
                               BSControlConsoleLookup lookup, void *context);
int BSControlOperationIsMutation(uint32_t operation);
#endif
