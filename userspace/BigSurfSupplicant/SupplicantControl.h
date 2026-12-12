/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SUPPLICANT_CONTROL_H
#define BIGSURF_SUPPLICANT_CONTROL_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Internal wpa_supplicant control adapter for the WiFi broker.
 *
 * Outcome and mutation enumerators use the BS_WPA_ prefix so this header can
 * be included together with ControlProtocol.h (whose BS_CONTROL_ACCEPTED,
 * BS_CONTROL_UNAVAILABLE, BS_CONTROL_INVALID, BS_CONTROL_OUTCOME_UNKNOWN and
 * BS_CONTROL_DISCONNECT mean protocol dispositions/results/operations).
 *
 * Transport: the pinned upstream wpa_ctrl client library (wpa_ctrl_open2,
 * wpa_ctrl_request, wpa_ctrl_attach/detach, wpa_ctrl_pending, wpa_ctrl_recv,
 * wpa_ctrl_get_fd, wpa_ctrl_close) over the supplicant's per-interface Unix
 * datagram socket <root>/runtime/control/<interface>. No custom protocol and
 * no wpa_cli subprocess.
 *
 * Allowlist: every command text is a fixed string built inside this module;
 * callers choose an operation and, where needed, an integer ID in
 * 0..BS_CONTROL_ID_MAX. Only STATUS, LIST_NETWORKS, GET_NETWORK <id> id_str,
 * SELECT_NETWORK <id>, ENABLE_NETWORK all, DISCONNECT, RECONFIGURE,
 * SCAN TYPE=ONLY, SET radio_disabled 1, SET radio_disabled 0, BSS FIRST MASK=1c87,
 * BSS NEXT-<id> (command connection) and ATTACH/DETACH plus event receive
 * (separate monitor connection) are possible. The two radio commands are the
 * only SET forms: fixed literals that reach the BigSurf backend's
 * radio_disable. FLUSH is deliberately absent: upstream FLUSH calls
 * radio_disable(0) and would silently turn an owner's OFF back on. No other
 * SET, no GET of credentials, SAVE_CONFIG or arbitrary strings. Nothing here reads or returns secret material; replies are
 * parsed into the typed structures below and raw reply bytes never leave this
 * module. Event text is retained bounded and INTERNAL ONLY (diagnostics inside
 * the broker; never forward it to XPC clients or UI).
 *
 * Outcomes:
 *   ACCEPTED        mutation: supplicant replied exactly "OK\n" (the request
 *                   was accepted; it NEVER means associated or connected).
 *                   query: a well-formed reply was parsed.
 *   REJECTED        definite refusal: "FAIL\n", "FAIL-BUSY\n" or
 *                   "UNKNOWN COMMAND\n". Nothing was changed by this request.
 *   UNAVAILABLE     no request reached a server (socket path invalid or
 *                   absent, connection could not be opened), or a query's
 *                   transport failed. Mutations never report this after send.
 *   OUTCOME_UNKNOWN timeout, transport failure after a mutation may have been
 *                   sent, or a malformed reply to a mutation. The mutation may
 *                   or may not have taken effect; re-read STATUS. It is never
 *                   retried automatically.
 *   MALFORMED       a query reply was oversized/truncated, empty or failed
 *                   strict parsing. No state change is implied.
 *   INVALID         caller error (NULL, unknown operation, ID out of range).
 *   END             BSS iteration: upstream sent an empty reply. Upstream uses
 *                   the same empty reply when an entry does not fit its
 *                   4096-byte buffer, so END is not proof of a complete list.
 *   NO_EVENT        monitor: nothing pending.
 *
 * Connection discipline: after OUTCOME_UNKNOWN, MALFORMED or any transport
 * error the command connection is closed and discarded (upstream unlinks its
 * client socket), so a late reply cannot answer a later command. The next
 * call opens a fresh connection with a new client address. A datagram found
 * pending on the command connection before a send is treated the same way.
 *
 * Blocking bounds come only from upstream wpa_ctrl_request (2.12, staged
 * source): the send phase retries EAGAIN/EBUSY/EWOULDBLOCK with 1-second
 * sleeps until more than 5 seconds have elapsed (other send errors fail at
 * once); then it waits for the reply with select() against a fixed deadline
 * 10 seconds after the send. EINTR and skipped unsolicited ('<'/"IFNAME=")
 * datagrams do not extend that deadline. Time is measured with os_get_reltime
 * (mach_absolute_time on Darwin), which does not advance while the system is
 * asleep, so wall-clock duration can exceed ~16 seconds across sleep. This
 * adapter adds no deadline of its own. BSSupplicantControlNetworkMap issues
 * 1 + N such requests. Monitor receive never blocks (pending check first).
 *
 * Serialization and lifetime: an object is not internally synchronized. All
 * calls on one object, including Close, must be serialized by the caller (one
 * serial queue or thread; may migrate with caller-provided ordering). Close
 * never waits for or interrupts a call in progress, so the caller must not
 * Close while any call on that object is executing. Upstream wpa_ctrl_open2
 * uses an unsynchronized process-wide counter; this module serializes its own
 * opens with a process-wide mutex, and no other code in the process may call
 * wpa_ctrl_open/open2 concurrently. Use a queue other than the supervisor's:
 * a request may block for the upstream bounds above.
 *
 * Datagram size on Darwin: Unix datagram sockets default to SO_SNDBUF 2048
 * (net.local.dgram.maxdgram) and SO_RCVBUF 4096. This adapter raises its own
 * sockets' SO_RCVBUF to BS_CONTROL_SOCKET_RECEIVE_BUFFER. Upstream
 * wpa_supplicant 2.12 never raises its control socket's SO_SNDBUF, so unless
 * the supplicant integration does, any reply or event longer than 2048 bytes
 * fails in the supplicant's sendto (EMSGSIZE) and the request here ends as a
 * 10-second timeout (OUTCOME_UNKNOWN), or the event is silently lost.
 *
 * File descriptors: each connection is one datagram socket bound under
 * <root>/runtime/client and connected to the supplicant. The adapter sets
 * FD_CLOEXEC after upstream creates it; a fork+exec racing on another thread
 * between those two steps could still inherit it. Descriptors must be below
 * FD_SETSIZE because upstream uses select(); otherwise opening fails. */

#define BS_CONTROL_RESPONSE_MAX 4096U /* upstream non-BSS ctrl_iface reply_size */
#define BS_CONTROL_BSS_RESPONSE_MAX 12288U /* BSS includes hex-encoded frame IEs */
#define BS_CONTROL_EVENT_MAX 4096U
#define BS_CONTROL_SOCKET_RECEIVE_BUFFER 65536
#define BS_CONTROL_NETWORKS_MAX 32U
#define BS_CONTROL_ID_MAX 2147483647U /* upstream parses IDs with atoi() */
#define BS_CONTROL_SSID_MAX 32U
#define BS_CONTROL_ID_STRING_MAX 64U
#define BS_CONTROL_BSS_FLAGS_MAX 255U

enum BSControlOutcome {
    BS_WPA_ACCEPTED = 1,
    BS_WPA_REJECTED,
    BS_WPA_UNAVAILABLE,
    BS_WPA_OUTCOME_UNKNOWN,
    BS_WPA_MALFORMED,
    BS_WPA_INVALID,
    BS_WPA_END,
    BS_WPA_NO_EVENT
};

/* State-changing operations with an "OK\n"/"FAIL..." reply. */
enum BSControlMutation {
    BS_WPA_SELECT_NETWORK = 1, /* SELECT_NETWORK <networkId> */
    BS_WPA_ENABLE_NETWORK_ALL, /* ENABLE_NETWORK all */
    BS_WPA_DISCONNECT,         /* DISCONNECT */
    BS_WPA_RECONFIGURE,        /* RECONFIGURE: network IDs may change */
    BS_WPA_SCAN_ONLY,          /* SCAN TYPE=ONLY */
    /* Radio power through upstream radio_disable. ACCEPTED means upstream's
     * driver call returned success; for OFF the BigSurf backend returns only
     * after adopting the confirmed RADIO_OFF epoch. Confirm the result with the
     * kernel's unbound RADIO_STATUS observation, never from this reply. */
    BS_WPA_RADIO_DISABLE,      /* SET radio_disabled 1 */
    BS_WPA_RADIO_ENABLE        /* SET radio_disabled 0 */
};

enum BSControlState {
    BS_CONTROL_STATE_DISCONNECTED = 0, BS_CONTROL_STATE_INTERFACE_DISABLED,
    BS_CONTROL_STATE_INACTIVE, BS_CONTROL_STATE_SCANNING,
    BS_CONTROL_STATE_AUTHENTICATING, BS_CONTROL_STATE_ASSOCIATING,
    BS_CONTROL_STATE_ASSOCIATED, BS_CONTROL_STATE_4WAY_HANDSHAKE,
    BS_CONTROL_STATE_GROUP_HANDSHAKE, BS_CONTROL_STATE_COMPLETED
};
/* Upstream's "UNKNOWN" (or any other wpa_state text) is MALFORMED. */

/* STATUS subset. bssid/freq are present exactly when state >= ASSOCIATED;
 * ssid and networkId appear together; idString requires networkId. The SSID
 * is the raw octet string decoded from upstream's printf_encode form. */
struct BSControlStatus {
    enum BSControlState state;
    unsigned hasBssid, hasFrequency, hasSsid, hasNetworkId, hasIdString;
    uint8_t bssid[6];
    uint32_t frequency;
    uint8_t ssid[BS_CONTROL_SSID_MAX];
    size_t ssidLength;
    uint32_t networkId;
    char idString[BS_CONTROL_ID_STRING_MAX + 1];
};

#define BS_CONTROL_NETWORK_CURRENT 0x1U
#define BS_CONTROL_NETWORK_DISABLED 0x2U
#define BS_CONTROL_NETWORK_TEMP_DISABLED 0x4U
#define BS_CONTROL_NETWORK_P2P_PERSISTENT 0x8U
struct BSControlNetwork {
    uint32_t id;
    unsigned flags;
    unsigned anyBssid; /* 0: bssid holds a configured BSSID */
    uint8_t bssid[6];
    uint8_t ssid[BS_CONTROL_SSID_MAX];
    size_t ssidLength;
};
struct BSControlNetworkList {
    unsigned count;
    struct BSControlNetwork entries[BS_CONTROL_NETWORKS_MAX];
};

/* Network ID <-> id_str mapping. hasIdString=0 means GET_NETWORK replied FAIL
 * (no id_str or the network vanished). Non-empty id_str values are unique. */
struct BSControlNetworkMapEntry {
    uint32_t id;
    unsigned flags;
    unsigned hasIdString;
    char idString[BS_CONTROL_ID_STRING_MAX + 1];
};
struct BSControlNetworkMap {
    unsigned count;
    struct BSControlNetworkMapEntry entries[BS_CONTROL_NETWORKS_MAX];
};

struct BSControlBss {
    uint32_t id;
    uint8_t bssid[6];
    unsigned hasFrequency, hasLevel, hasSsid;
    uint32_t frequency;
    int32_t level;
    uint8_t ssid[BS_CONTROL_SSID_MAX];
    size_t ssidLength;
    uint8_t mld[6],linkId,hasEml,hasEht,hasRsn,hasMl;
    uint16_t eml;
    char flags[BS_CONTROL_BSS_FLAGS_MAX + 1]; /* printable, e.g. "[ESS]" */
};

enum BSControlEventKind {
    BS_CONTROL_EVENT_OTHER = 0,
    BS_CONTROL_EVENT_CONNECTED,
    BS_CONTROL_EVENT_DISCONNECTED,
    BS_CONTROL_EVENT_SCAN_STARTED,
    BS_CONTROL_EVENT_SCAN_RESULTS,
    BS_CONTROL_EVENT_SCAN_FAILED,
    BS_CONTROL_EVENT_ASSOC_REJECT,
    BS_CONTROL_EVENT_AUTH_REJECT,
    BS_CONTROL_EVENT_SSID_TEMP_DISABLED,
    BS_CONTROL_EVENT_NETWORK_NOT_FOUND,
    BS_CONTROL_EVENT_TERMINATING,
    BS_CONTROL_EVENT_EAP_FAILURE,
    BS_CONTROL_EVENT_EAP_CERT_ERROR
};
/* text excludes upstream's "<priority>" prefix and is NUL-terminated.
 * INTERNAL ONLY: never forward text to clients. */
struct BSControlEvent {
    enum BSControlEventKind kind;
    unsigned priority;
    size_t length;
    char text[BS_CONTROL_EVENT_MAX + 1];
};

struct BSSupplicantControl;

/* trustedRoot: the installation root (BSServiceRootValid); interfaceName:
 * BSServiceInterfaceValid. Validates <root>/runtime and <root>/runtime/control
 * with BSSecretOpen (owner-private 0700, no symlinks, no ACL grants, ancestors
 * owned by root/euid and not group/other writable), creates
 * <root>/runtime/client (0700) if absent and validates it the same way,
 * requires the control socket to be a single-link socket owned by the euid,
 * with no other-access or special bits and no ACL grants (upstream chmods it
 * 0770; the 0700 parent is the boundary), and requires both the control path
 * and the worst-case upstream client path <client>/wpa_ctrl_<int>-<int> to fit
 * sockaddr_un. Opens the command connection. Returns 0 or -1 (*control NULL).
 * Never sends a command. */
int BSSupplicantControlOpen(const char *trustedRoot, const char *interfaceName,
                            struct BSSupplicantControl **control);
/* Closes both connections (no DETACH is sent) and frees. NULL is harmless. */
void BSSupplicantControlClose(struct BSSupplicantControl *control);

enum BSControlOutcome BSSupplicantControlMutate(struct BSSupplicantControl *control,
    enum BSControlMutation operation, uint32_t networkId);
enum BSControlOutcome BSSupplicantControlStatus(struct BSSupplicantControl *control,
    struct BSControlStatus *status);
enum BSControlOutcome BSSupplicantControlListNetworks(struct BSSupplicantControl *control,
    struct BSControlNetworkList *networks);
/* REJECTED: no such network or no id_str. */
enum BSControlOutcome BSSupplicantControlNetworkIdString(struct BSSupplicantControl *control,
    uint32_t networkId, char idString[BS_CONTROL_ID_STRING_MAX + 1]);
/* LIST_NETWORKS followed by GET_NETWORK <id> id_str for each entry. Not
 * atomic: a concurrent RECONFIGURE can renumber networks between requests. */
enum BSControlOutcome BSSupplicantControlNetworkMap(struct BSSupplicantControl *control,
    struct BSControlNetworkMap *map);
/* first != 0: BSS FIRST; otherwise BSS NEXT-<previousId> MASK=1c87. */
enum BSControlOutcome BSSupplicantControlBss(struct BSSupplicantControl *control,
    int first, uint32_t previousId, struct BSControlBss *bss);

/* Monitor connection, distinct from the command connection. Attach opens it
 * and sends ATTACH via wpa_ctrl_attach (ACCEPTED, OUTCOME_UNKNOWN on timeout,
 * UNAVAILABLE otherwise: upstream folds FAIL and I/O errors into -1). On any
 * failure the monitor is closed. Attach while attached is REJECTED locally.
 * Detach sends DETACH, then always closes the monitor (queued events are
 * dropped). Detach while detached is REJECTED locally. */
enum BSControlOutcome BSSupplicantControlAttach(struct BSSupplicantControl *control);
enum BSControlOutcome BSSupplicantControlDetach(struct BSSupplicantControl *control);
/* Nonblocking: NO_EVENT if nothing is pending; ACCEPTED with one event;
 * MALFORMED for an oversized or invalid datagram (consumed and dropped;
 * monitor stays usable); UNAVAILABLE if not attached or receive failed (the
 * monitor is then closed). Drain promptly: upstream detaches monitors whose
 * socket buffer stays full. */
enum BSControlOutcome BSSupplicantControlReceiveEvent(struct BSSupplicantControl *control,
    struct BSControlEvent *event);
/* Monitor descriptor for readiness (kqueue/dispatch read source) or -1. It is
 * borrowed: never read, write or close it; invalid after Detach/Close/failed
 * ReceiveEvent. */
int BSSupplicantControlMonitorDescriptor(const struct BSSupplicantControl *control);

/* Lookups in a map; return 0 if found, -1 otherwise. */
int BSControlNetworkMapFindId(const struct BSControlNetworkMap *map, const char *idString,
                              uint32_t *networkId);
const char *BSControlNetworkMapFindIdString(const struct BSControlNetworkMap *map,
                                            uint32_t networkId);

/* Strict parsers over a reply of exactly length bytes (no NUL required).
 * Exposed for boundary tests; return 0 or -1 (output cleared). */
int BSControlParseStatus(const char *reply, size_t length, struct BSControlStatus *status);
int BSControlParseNetworkList(const char *reply, size_t length, struct BSControlNetworkList *list);
int BSControlParseIdString(const char *reply, size_t length,
                           char idString[BS_CONTROL_ID_STRING_MAX + 1]);
int BSControlParseBss(const char *reply, size_t length, struct BSControlBss *bss);
int BSControlParseEvent(const char *datagram, size_t length, struct BSControlEvent *event);
/* Decode upstream printf_encode() SSID text strictly (only the escapes it
 * emits: \\ \" \e \n \r \t \xHH lowercase; '"' and '\\' must be escaped). */
int BSControlDecodeSsid(const char *text, size_t length, uint8_t ssid[BS_CONTROL_SSID_MAX],
                        size_t *ssidLength);

#ifdef BS_SUPPLICANT_CONTROL_TESTING
/* Test-only boundary injection; absent from production builds. Pass NULL to
 * restore the upstream functions. Not synchronized. */
struct wpa_ctrl;
struct BSControlTransport {
    struct wpa_ctrl *(*open2)(const char *ctrlPath, const char *clientPath);
    void (*close)(struct wpa_ctrl *ctrl);
    int (*request)(struct wpa_ctrl *ctrl, const char *command, size_t commandLength,
                   char *reply, size_t *replyLength, void (*callback)(char *, size_t));
    int (*attach)(struct wpa_ctrl *ctrl);
    int (*detach)(struct wpa_ctrl *ctrl);
    int (*receive)(struct wpa_ctrl *ctrl, char *reply, size_t *replyLength);
    int (*pending)(struct wpa_ctrl *ctrl);
    int (*descriptor)(struct wpa_ctrl *ctrl);
};
void BSSupplicantControlSetTransportForTesting(const struct BSControlTransport *transport);
#endif

#ifdef __cplusplus
}
#endif
#endif
