/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_CONTROL_CLIENT_H
#define BIGSURF_CONTROL_CLIENT_H
#include "ControlProtocol.h"
#include <stddef.h>
#include <stdint.h>
#include <xpc/xpc.h>

/* Unprivileged typed client for the org.bigsurf.wifi.control broker
 * (ControlProtocol version 2). Reusable by the CLI and a future HeliPort
 * adapter: no globals, one connection per BSControlClient, synchronous calls.
 *
 * Every request is laid out with ControlProtocol.h and checked with the
 * broker's own BSControlValidateRequest before it is sent. Every reply is
 * validated strictly (BSControlClientValidateReply) before it is returned.
 *
 * Broker context is explicit, never cached: STATUS and LIST accept epoch 0 for
 * discovery and return brokerEpoch/storeGeneration; pass those values to later
 * requests. Profile operations (CONNECT, SET_PRIORITY, SAVE, FORGET,
 * REPLACE_SECRET) also need the store generation from the latest LIST/STATUS.
 * Nothing is retried. A mutation whose reply is lost, late or malformed is
 * OUTCOME_UNKNOWN: it may have committed. Refresh with STATUS/LIST on a new
 * client before deciding to retry.
 *
 * Any transport, protocol or trust failure closes the client permanently
 * (later calls return BS_CONTROL_CLIENT_CLOSED without sending). Create a new
 * client to reconnect; the broker then authorizes the connection afresh.
 *
 * Not thread-safe: serialize calls on one client (use one client per thread).
 * Secrets passed to SAVE/REPLACE_SECRET are borrowed; the client's own request
 * copies are cleared before returning. libxpc's internal message copies cannot
 * be cleared by this API. */

enum BSControlClientStatus {
    /* A validated reply was received; inspect reply->result. */
    BS_CONTROL_CLIENT_REPLY = 0,
    /* Rejected locally; nothing was sent. */
    BS_CONTROL_CLIENT_INVALID_ARGUMENT = 1,
    /* The client is closed; nothing was sent. */
    BS_CONTROL_CLIENT_CLOSED = 2,
    /* A read got no valid reply (service absent, interrupted, timed out), or
     * a request could not be sent at all (allocation failure). Either way
     * nothing changed. The client is now closed. */
    BS_CONTROL_CLIENT_TRANSPORT = 3,
    /* Read only: the reply failed validation. The client is now closed. */
    BS_CONTROL_CLIENT_PROTOCOL = 4,
    /* Mutation was sent but no valid reply arrived (transport loss, timeout,
     * malformed or untrusted reply). It may or may not have taken effect. */
    BS_CONTROL_CLIENT_OUTCOME_UNKNOWN = 5,
    /* Read only: the reply came from a peer that is not root while
     * BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER is set. The client is now closed. */
    BS_CONTROL_CLIENT_UNTRUSTED_PEER = 6,
    /* REQUIRE_ROOT_PEER is set and no read has yet verified the peer on this
     * connection: mutations (and therefore secrets) are never sent. Nothing
     * was sent; issue STATUS or LIST first. */
    BS_CONTROL_CLIENT_UNVERIFIED_PEER = 7
};

enum BSControlClientFlags {
    /* Verify after the first reply that the remote EUID is 0, and refuse to
     * send any mutation before that. Set by BSControlClientCreate. */
    BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER = 1U
};

struct BSControlClientOptions {
    uint32_t flags;          /* BSControlClientFlags */
    uint32_t reserved;       /* must be zero */
    uint64_t timeoutNs;      /* per request; 0 selects the default (30 s) */
};
#define BS_CONTROL_CLIENT_DEFAULT_TIMEOUT_NS (30ULL * 1000000000ULL)
#define BS_CONTROL_CLIENT_MAX_TIMEOUT_NS (300ULL * 1000000000ULL)

typedef struct BSControlClient BSControlClient;

/* Privileged (system-domain) Mach lookup of BS_CONTROL_MACH_SERVICE with
 * REQUIRE_ROOT_PEER. options may be NULL (defaults); its flags are ORed with
 * REQUIRE_ROOT_PEER. No message is sent until the first request, so a missing
 * service shows up as BS_CONTROL_CLIENT_TRANSPORT on that request. */
BSControlClient *BSControlClientCreate(const struct BSControlClientOptions *options);
/* Uses an existing, not yet resumed connection (for example one created from
 * an XPC endpoint). Takes ownership of one reference on success only; sets the
 * event handler and resumes it. options may be NULL (no flags, default
 * timeout). */
BSControlClient *BSControlClientCreateWithConnection(xpc_connection_t connection,
    const struct BSControlClientOptions *options);
/* Cancels the connection and frees the client. NULL is ignored. */
void BSControlClientDestroy(BSControlClient *client);
int BSControlClientIsClosed(const BSControlClient *client);

/* Typed requests. reply is always written: zeroed unless the status is
 * BS_CONTROL_CLIENT_REPLY, in which case it holds the validated reply. */
int BSControlClientStatus(BSControlClient *client, uint64_t brokerEpoch, struct BSControlReply *reply);
int BSControlClientList(BSControlClient *client, uint64_t brokerEpoch, struct BSControlReply *reply);
/* snapshotId 0 takes a new snapshot (offset must be 0); later pages name the
 * returned snapshotId and its nextOffset. */
int BSControlClientScanResults(BSControlClient *client, uint64_t brokerEpoch, uint64_t snapshotId,
                               uint32_t offset, struct BSControlReply *reply);
int BSControlClientScan(BSControlClient *client, uint64_t brokerEpoch, struct BSControlReply *reply);
int BSControlClientDisconnect(BSControlClient *client, uint64_t brokerEpoch, struct BSControlReply *reply);
/* state is BS_CONTROL_RADIO_ON or BS_CONTROL_RADIO_OFF. */
int BSControlClientRadio(BSControlClient *client, uint64_t brokerEpoch, uint32_t state,
                         struct BSControlReply *reply);
int BSControlClientConnect(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                           uint64_t profileHandle, struct BSControlReply *reply);
int BSControlClientSetPriority(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                               uint64_t profileHandle, int32_t priority, struct BSControlReply *reply);
int BSControlClientForget(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                          uint64_t profileHandle, struct BSControlReply *reply);
struct BSControlClientProfile {
    uint64_t profileHandle;  /* zero creates; nonzero replaces that profile */
    uint32_t mode;           /* BSControlProfileMode */
    uint32_t hidden;         /* 0 or 1 */
    int32_t priority;        /* -999..999 */
    uint32_t ssidLength;     /* 1..32 */
    const uint8_t *ssid;
};
/* secret must be empty for OPEN and otherwise satisfy the service credential
 * rules for the mode (checked locally with the broker's validator). */
int BSControlClientSave(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                        const struct BSControlClientProfile *profile, const uint8_t *secret,
                        size_t secretLength, struct BSControlReply *reply);
/* 802.1X profile (mode BS_CONTROL_MODE_EAP_WPA2 or _WPA3). Text fields are
 * byte strings without NUL, at most BS_CONTROL_MAX_EAP_TEXT bytes. secret is
 * the EAP password, or the PKCS#12 passphrase for EAP-TLS. ca (PEM) is given
 * exactly for trust FILE; client (DER PKCS#12) exactly for EAP-TLS. The
 * broker's rules (BSEnterpriseValidateCredentials) are checked locally. */
struct BSControlClientEnterprise {
    uint32_t method, phase2, trust;
    const uint8_t *identity, *anonymous, *serverName;
    uint32_t identityLength, anonymousLength, serverNameLength;
    const uint8_t *ca, *client;
    uint32_t caLength, clientLength;
};
int BSControlClientSaveEnterprise(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                                  const struct BSControlClientProfile *profile,
                                  const struct BSControlClientEnterprise *enterprise,
                                  const uint8_t *secret, size_t secretLength, struct BSControlReply *reply);
/* profileMode is the mode reported by LIST for that handle; used only for the
 * local credential check (the broker re-checks against its own record). */
int BSControlClientReplaceSecret(BSControlClient *client, uint64_t brokerEpoch, uint64_t storeGeneration,
                                 uint64_t profileHandle, uint32_t profileMode, const uint8_t *secret,
                                 size_t secretLength, struct BSControlReply *reply);

/* Strict reply validation, exposed for adapters and tests. Checks exact size,
 * version, size field, operation, requestId, result range, epoch rules,
 * operation-specific enum ranges, canonical zero reserved/unused bytes and
 * per-operation consistency (dispositions, handles, scan paging). Copies the
 * reply into *reply on success. Returns 0 or -1 (and zeroes *reply). */
int BSControlClientValidateReply(const struct BSControlRequest *request, const void *bytes,
                                 size_t length, struct BSControlReply *reply);

/* Text helpers (never allocate). */
const char *BSControlClientStatusName(int status);
const char *BSControlResultName(uint32_t result);
const char *BSControlModeName(uint32_t mode);
/* Returns 0 and the mode for an exact store mode name ("wpa2", "sae-h2e"...). */
int BSControlModeParse(const char *name, uint32_t *mode);
/* Binary-safe SSID rendering: printable ASCII and well-formed, non-control,
 * non-bidirectional UTF-8 appear literally; quote, backslash and every other
 * byte are escaped as \" \\ \xHH. Writes a NUL-terminated string (truncated to
 * capacity) and returns the number of bytes needed excluding NUL. At most
 * 4*32+1 bytes are needed for a protocol SSID. */
size_t BSControlFormatSsid(const uint8_t *ssid, size_t length, char *text, size_t capacity);
#define BS_CONTROL_SSID_TEXT_MAX (4U * BS_CONTROL_MAX_SSID + 1U)
#endif
