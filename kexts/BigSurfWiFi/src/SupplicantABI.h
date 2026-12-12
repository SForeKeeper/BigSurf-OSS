/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SUPPLICANT_ABI_H
#define BIGSURF_SUPPLICANT_ABI_H
#include <stdint.h>
/* Private privileged service API; independent of HeliPort ClientKit selectors.
 * Native little-endian fixed-width fields; no pointers, native bool or size_t.
 * Every mutating request carries the currently observed generation. */
#define BS_SUPPLICANT_CLIENT_TYPE 0x425301U
#define BS_SUPPLICANT_ABI_VERSION 1U
#define BS_SUPPLICANT_LOSS_LOCAL_REGULATORY 3U
/* IEEE 802.11 reason 1: unspecified, locally generated; NOT AP deauthentication
 * or beacon timeout. The source, not this reason, identifies regulatory loss. */
#define BS_SUPPLICANT_REGULATORY_REASON 1U
/* Owner-requested radio power off. IEEE 802.11 reason 3 (station leaving) is
 * reported as locally generated; no frame is transmitted. The source, not the
 * reason, identifies radio-off teardown. */
#define BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF 4U
#define BS_SUPPLICANT_RADIO_OFF_REASON 3U
#define BS_SUPPLICANT_MAX_FRAME 4096U
#define BS_SUPPLICANT_MAX_SCAN_BSS 128U
#define BS_SUPPLICANT_CAP_SCAN 1U
/* Authentication-frame transport alone does not promise WPA/SAE support,
 * association or controlled-port authorization. */
#define BS_SUPPLICANT_CAP_AUTH_FRAMES 2U
#define BS_SUPPLICANT_CAP_ASSOCIATION 4U
#define BS_SUPPLICANT_CAP_EAPOL 8U
#define BS_SUPPLICANT_CAP_CCMP_KEYS 16U
#define BS_SUPPLICANT_CAP_PORT 32U
#define BS_SUPPLICANT_CAP_DEAUTHENTICATE 64U
#define BS_SUPPLICANT_CAP_PMF 128U
#define BS_SUPPLICANT_CAP_RECOVERY 256U
#define BS_SUPPLICANT_CAP_SCAN_REQUEST 512U
#define BS_SUPPLICANT_CAP_THERMAL_RECOVERY 1024U
/* Selectors RADIO/RADIO_STATUS and event RADIO_OFF. Absent on older kernels;
 * older backends never request radio power and reject the unknown event. */
#define BS_SUPPLICANT_CAP_RADIO_POWER 2048U
/* Roaming within an ESS (#92). DEAUTHENTICATE flag ROAM, ASSOCIATE flag
 * REASSOCIATE and selector LINK. Older kernels reject the nonzero flags and
 * the unknown selector; older backends never set them. */
#define BS_SUPPLICANT_CAP_ROAM 4096U
/* 802.11r over-the-air: FT authentication (algorithm 2), FT AKMs and the
 * MDE/FTE elements in a reassociation. Keys stay with userspace (no PMK). */
#define BS_SUPPLICANT_CAP_FAST_TRANSITION 8192U
/* MANAGEMENT also carries Radio Measurement (5) and WNM (10) actions, plain
 * on an association without PMF, and MGMT_RX reports them (flags 0). */
#define BS_SUPPLICANT_CAP_ACTION_FRAMES 16384U
/* ROAM checks the target BSS before the local teardown. Scan frames carry
 * the preferred IE image of that same kernel BSS. */
#define BS_SUPPLICANT_CAP_BSS_SELECTION 32768U
#define BS_SUPPLICANT_CAP_ML_DISCOVERY 65536U
#define BS_SUPPLICANT_CAP_ML_ASSOC 131072U
/* ML_KEY and MLD port authorization on the accepted association. */
#define BS_SUPPLICANT_CAP_ML_KEYS 262144U
#define BS_SUPPLICANT_CAP_ML_RECONFIG 524288U
// SCAN_FRAME flags. The low 16 bits identify advertised affiliated links.
// Bits 20..23 carry the IEEE link ID of the actual reporting AP.
#define BS_SCAN_ML_REPORTER (1U << 16)
#define BS_SCAN_ML_PROFILE (1U << 17)
#define BS_SCAN_ML_REPORTING_SHIFT 20U
/* DEAUTHENTICATE flags. ROAM: as mac80211 ieee80211_mgd_auth on a new
 * authentication while associated, no frame is sent to the old AP; the
 * network link stays up for at most ROAM_HOLD_MS so IP keeps its address
 * while the owner joins another BSS of the same ESS. */
#define BS_SUPPLICANT_DEAUTH_ROAM 1U
#define BS_SUPPLICANT_ROAM_HOLD_MS 5000U
/* BS_SUPPLICANT_EVENT_SCAN_DONE flags: this bit says the firmware ended the
 * scan as aborted; no other bit is set. Scan frames the kernel dropped are
 * not reported here (an owner that tests the flags for nonzero would report
 * the scan aborted); they are counted in the registry. */
#define BS_SUPPLICANT_SCAN_DONE_ABORTED 0x80000000U
/* ASSOCIATE flags. REASSOCIATE: a Reassociation Request whose Current AP is
 * the BSS left by the last ROAM teardown of this lease. */
#define BS_SUPPLICANT_ASSOC_REASSOCIATE 1U
#define BS_SUPPLICANT_RADIO_INTENT_OFF 0U
#define BS_SUPPLICANT_RADIO_INTENT_ON 1U
/* Observed radio state. OFF is reported only after a confirmed DMA stop and key
 * erasure under OFF intent. ON means OFF intent is absent and no stop failure is
 * outstanding; firmware may still be stopped until scan/authentication starts it
 * (see firmwareRunning). A failed stop or failed ON transition is FAILED, never
 * OFF. UNKNOWN is never returned by a valid kernel. */
#define BS_SUPPLICANT_RADIO_STATE_UNKNOWN 0U
#define BS_SUPPLICANT_RADIO_STATE_ON 1U
#define BS_SUPPLICANT_RADIO_STATE_OFF 2U
#define BS_SUPPLICANT_RADIO_STATE_TRANSITIONING 3U
#define BS_SUPPLICANT_RADIO_STATE_FAILED 4U
/* This kernel does not read a hardware RF-kill line. UNKNOWN never means clear. */
#define BS_SUPPLICANT_RFKILL_UNKNOWN 0U
#define BS_SUPPLICANT_RFKILL_CLEAR 1U
#define BS_SUPPLICANT_RFKILL_BLOCKED 2U
#define BS_SUPPLICANT_MAX_SCAN_SSIDS 16U
#define BS_SUPPLICANT_MAX_SCAN_FREQUENCIES 64U
#define BS_SUPPLICANT_RECOVERY_FIRMWARE 1U
#define BS_SUPPLICANT_RECOVERY_TIMEOUT 2U
#define BS_SUPPLICANT_RECOVERY_THERMAL 3U
/* Thermal recovery keeps the upstream interface disabled for at least five
 * seconds. The kernel independently enforces this across service rebindings. */
#define BS_SUPPLICANT_THERMAL_HOLDOFF_SECONDS 5U
#define BS_SUPPLICANT_MAX_EAPOL 3968U
#define BS_SUPPLICANT_MAX_TX_FRAME 4000U
#define BS_SUPPLICANT_MAX_ASSOC_IES 2048U
#define BS_SUPPLICANT_SECURITY_OPEN 0U
#define BS_SUPPLICANT_SECURITY_RSN_CCMP 1U
#define BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF 2U
/* Capabilities describe individual implemented operations. Association does
 * not imply completed key exchange or permission to authorize the port. */
enum BSSupplicantSelector {
    BS_SUPPLICANT_STATUS=0, BS_SUPPLICANT_BIND=1, BS_SUPPLICANT_UNBIND=2,
    BS_SUPPLICANT_READ_EVENT=3, BS_SUPPLICANT_SCAN=4,
    BS_SUPPLICANT_DISCONNECT=5, BS_SUPPLICANT_IDENTITY=6,
    BS_SUPPLICANT_AUTHENTICATE=7, BS_SUPPLICANT_ASSOCIATE=8,
    BS_SUPPLICANT_EAPOL=9, BS_SUPPLICANT_KEY=10, BS_SUPPLICANT_PORT=11,
    BS_SUPPLICANT_DEAUTHENTICATE=12, BS_SUPPLICANT_MANAGEMENT=13,
    BS_SUPPLICANT_SCAN_REQUEST=14,
    /* RADIO is a lease-checked owner mutation. RADIO_STATUS needs no binding
     * or lease and has no side effects, like STATUS and IDENTITY. */
    BS_SUPPLICANT_RADIO=15, BS_SUPPLICANT_RADIO_STATUS=16,
    /* LINK is an observation like RADIO_STATUS (CAP_ROAM). */
    BS_SUPPLICANT_LINK=17,
    /* Read-only current NVM/MCC channel permissions; no lease or mutation. */
    BS_SUPPLICANT_CHANNELS=18, BS_SUPPLICANT_ROAM=19, BS_SUPPLICANT_ML_PROBE=20,
    BS_SUPPLICANT_ML_AUTH=21, BS_SUPPLICANT_ML_ASSOC=22, BS_SUPPLICANT_ML_INFO=23,
    BS_SUPPLICANT_ML_KEY=24, BS_SUPPLICANT_ML_RESTORE=25
};
#define BS_SUPPLICANT_MAX_CHANNELS 51U
#define BS_SUPPLICANT_MAX_RATES 12U
#define BS_SUPPLICANT_CHANNEL_DISABLED 1U
#define BS_SUPPLICANT_CHANNEL_NO_IR 2U
#define BS_SUPPLICANT_CHANNEL_RADAR 4U
struct BSSupplicantChannel {
    uint32_t frequency,number,flags;
};
struct BSSupplicantChannels {
    uint32_t version,size,count,sequence;
    struct BSSupplicantChannel channels[BS_SUPPLICANT_MAX_CHANNELS];
    /* Legacy rates in 100 kb/s units, from the live net80211 rate sets. */
    uint32_t rateCount2G,rateCount5G;
    uint32_t rates2G[BS_SUPPLICANT_MAX_RATES],rates5G[BS_SUPPLICANT_MAX_RATES];
};
enum BSSupplicantEventKind {
    BS_SUPPLICANT_EVENT_STATE=1, BS_SUPPLICANT_EVENT_SCAN_FRAME=2,
    BS_SUPPLICANT_EVENT_SCAN_DONE=3, BS_SUPPLICANT_EVENT_ERROR=4,
    BS_SUPPLICANT_EVENT_AUTH_FRAME=5, BS_SUPPLICANT_EVENT_AUTH_TX=6,
    BS_SUPPLICANT_EVENT_ASSOC_FRAME=7, BS_SUPPLICANT_EVENT_ASSOC_TX=8,
    BS_SUPPLICANT_EVENT_ASSOC_REQUEST_IES=9,
    BS_SUPPLICANT_EVENT_EAPOL_RX=10, BS_SUPPLICANT_EVENT_EAPOL_TX=11,
    BS_SUPPLICANT_EVENT_DISCONNECTED=12,
    BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT=13, BS_SUPPLICANT_EVENT_MGMT_RX=14,
    BS_SUPPLICANT_EVENT_MGMT_TX=15, BS_SUPPLICANT_EVENT_RECOVERY=16,
    /* Distinct event discriminator is the extension/version boundary: older
     * backends reject this unknown kind and fail closed, never reinterpret it
     * as an AP/beacon loss. No existing operation or event changes meaning. */
    BS_SUPPLICANT_EVENT_REGULATORY_LOSS=17,
    /* Same boundary rule as REGULATORY_LOSS. Published only as the first event
     * of the epoch created by an accepted RADIO OFF request. */
    BS_SUPPLICANT_EVENT_RADIO_OFF=18,
    BS_SUPPLICANT_EVENT_LINK_REMOVED=19, BS_SUPPLICANT_EVENT_LINK_SETUP=20
};
struct BSSupplicantRequest { uint32_t version, size; uint64_t generation; };
/* Zero SSIDs means passive discovery; one zero-length SSID requests active
 * wildcard probes. Named SSIDs request directed probes. Frequencies are MHz;
 * zero frequencies selects all permitted 2.4/5 GHz channels. Canonical zero
 * padding, no duplicates. NVM/MCC passive restrictions always take precedence. */
struct BSSupplicantScanSsid { uint8_t length, reserved[3], data[32]; };
struct BSSupplicantScan {
    struct BSSupplicantRequest lease;
    uint32_t ssidCount, frequencyCount, reserved[2];
    struct BSSupplicantScanSsid ssids[BS_SUPPLICANT_MAX_SCAN_SSIDS];
    uint32_t frequencies[BS_SUPPLICANT_MAX_SCAN_FREQUENCIES];
};
// A single-frequency probe of the reporting AP for up to 15 sparse link IDs.
// The IE includes its extension, control, common info and per-STA requests.
struct BSMlProbeTarget {
    uint8_t bssid[6], length, ie[67];
};
struct BSSupplicantMlProbe {
    struct BSSupplicantScan scan;
    struct BSMlProbeTarget target;
};
/* lease.size describes the 16-byte lease header; the selector has an exact
 * fixed input size. Frames are copied; no pointers cross the user boundary. */
struct BSSupplicantAuth {
    struct BSSupplicantRequest lease;
    uint64_t cookie;
    uint32_t frequency, length;
    uint8_t bssid[6], ssidLength, reserved;
    uint8_t ssid[32], frame[BS_SUPPLICANT_MAX_TX_FRAME];
};
/* AUTH_TX event: data contains this cookie, flags bit 0 is actual TX ACK. */
struct BSSupplicantTxResult { uint64_t cookie; };
/* On-channel SA Query action transmission. Kernel supplies sequence and PMF;
 * input frame has a plain 24-byte management header, no IV/MIC. Completion
 * follows actual firmware reclaim, using the same cookie/event contract. */
struct BSSupplicantManagement {
    struct BSSupplicantRequest lease;
    uint64_t cookie;
    uint32_t frequency, length;
    uint8_t frame[BS_SUPPLICANT_MAX_TX_FRAME];
};
/* EAPOL TX returns only after firmware TX completion, before a subsequent key
 * mutation can execute. EAPOL_TX reports the actual ACK asynchronously. A timeout
 * invalidates the connection; it is never replayed against a new generation. */
struct BSSupplicantEapol {
    struct BSSupplicantRequest lease;
    uint64_t cookie;
    uint32_t length, noEncrypt;
    uint8_t destination[6], reserved[2];
    uint8_t data[BS_SUPPLICANT_MAX_EAPOL];
};
/* EAPOL_RX data is this prefix followed by exactly length-8 EAPOL bytes.
 * Event flags bit 0 means CCMP MIC/replay validation succeeded; link is zero. */
struct BSSupplicantEapolRx { uint8_t source[6], reserved[2]; };
/* CCMP-128 traffic keys or BIP-CMAC-128 IGTK; never a PMK/password.
 * action 0 deletes, 1 adds. Group keys are receive-only.
 * Pairwise ID 0; GTK 0..3; IGTK 4..5 requires negotiated PMF.
 * Deletion requires zero material/PN. No pointers or unbounded key bytes. */
struct BSSupplicantKey {
    struct BSSupplicantRequest lease;
    uint32_t action, index, group, reserved;
    uint64_t receivePn;
    uint8_t peer[6], reserved2[2], material[16];
};
struct BSSupplicantPort {
    struct BSSupplicantRequest lease;
    uint32_t authorized, reserved;
};
struct BSSupplicantDeauthenticate {
    struct BSSupplicantRequest lease;
    uint32_t reason, flags;
    uint8_t peer[6], reserved2[2];
};
struct BSSupplicantRoam {
    struct BSSupplicantDeauthenticate leave;
    uint32_t frequency;
    uint8_t bssid[6], ssidLength, ssid[32], reserved;
};
/* First event of a quiesced replacement epoch after AP deauth/disassoc or
 * beacon loss or local regulatory revocation. Only this event permits automatic userspace epoch adoption;
 * ordinary STATE/ERROR events remain fatal. All old mutations are cancelled.
 * source: 0 AP deauthentication, 1 AP disassociation, 2 local beacon loss,
 * REGULATORY_LOSS uses this payload but requires source 3 and reason
 * BS_SUPPLICANT_REGULATORY_REASON. DISCONNECTED remains limited to sources 0..2.
 * RADIO_OFF uses this payload with source 4 and BS_SUPPLICANT_RADIO_OFF_REASON;
 * it follows confirmed DMA stop/key erasure and never permits automatic restart.
 * Source 3 follows confirmed DMA stop/key erasure; no over-air frame is sent.
 * With no selected AP (idle/discovery), peer and frequency are zero; the backend
 * resets the upstream interface without inventing a peer loss or firmware fault. */
struct BSSupplicantDisconnected {
    uint64_t previousGeneration;
    uint32_t reason, source;
    uint8_t peer[6], reserved[2];
};
/* First event after a runtime fault, confirmed DMA stop and key erasure.
 * Firmware is stopped, not asserted operational; a new scan/authentication
 * starts it afresh. Only the immediately preceding epoch may adopt this event.
 * Retry attempts are bounded per service lease. Old commands are never replayed.
 * No peer/frequency is invented for faults during discovery or idle operation. */
struct BSSupplicantRecovery { uint64_t previousGeneration; uint32_t reason, attempt; };
struct BSSupplicantAssociate {
    struct BSSupplicantRequest lease;
    uint64_t cookie;
    uint32_t frequency, security;
    uint8_t bssid[6], ssidLength, flags;
    uint8_t ssid[32];
    uint32_t ieLength;
    uint16_t listenInterval, reserved2;
    uint8_t ies[BS_SUPPLICANT_MAX_ASSOC_IES];
};
// The lease and cookie bind the synchronously queried result to the frame
// just delivered. Arrays are indexed by IEEE link id, including zero.
#define BS_ML_LINKS 15
struct BSMlPeer { uint8_t address[6], id, reserved; };
struct BSMlAuth { struct BSSupplicantAuth auth; struct BSMlPeer ap; };
struct BSMlCandidate { uint32_t frequency; uint8_t bssid[6]; uint16_t offset, length; uint8_t disabled, reserved; };
struct BSMlSetup {
    struct BSMlPeer ap;
    uint16_t requested, ieLength;
    struct BSMlCandidate links[BS_ML_LINKS];
    uint8_t ies[1500];
};
struct BSMlAssociate { struct BSSupplicantAssociate association; struct BSMlSetup setup; };
struct BSMlQuery { struct BSSupplicantRequest lease; uint64_t cookie; };
/* Snapshot at the RX/gate edge. A later beacon can change the setup again
 * before the service drains this event. SETUP follows it with the status
 * count/list and group key data from the verified response. */
struct BSMlChange {
    uint64_t cookie;
    uint16_t accepted, tidLinks, disabled;
    uint8_t assocLink, reserved;
};
struct BSMlRestore { struct BSMlQuery query; uint32_t linkId, frequency; uint8_t bssid[6], reserved[2]; };
/* Cookie binds a rekey to its association even when the lease survives a roam.
 * PTK uses linkId -1 and the AP MLD peer. GTK/IGTK/BIGTK use the accepted
 * IEEE link ID and indices 0..3/4..5/6..7 respectively. */
struct BSMlKey {
    struct BSSupplicantKey key;
    uint64_t cookie;
    int32_t linkId;
    uint32_t reserved;
};
struct BSMlLinkInfo { uint32_t frequency; uint8_t bssid[6], local[6]; uint16_t status, capabilities; };
struct BSMlAssociationInfo {
    struct BSMlQuery query;
    struct BSMlPeer ap;
    uint8_t localMld[6];
    uint16_t requested, accepted, aid, disabled, tidLinks, defaultMap;
    struct BSMlLinkInfo links[BS_ML_LINKS];
};
struct BSSupplicantIdentity {
    uint32_t version, size;
    uint8_t address[6], reserved[2];
    char interfaceName[16];
};
struct BSSupplicantStatus {
    uint32_t version, size;
    uint64_t generation;
    uint32_t capabilities, bound, authorized, queuedEvents;
};
/* Owner intent. OFF stops firmware in a new epoch and publishes RADIO_OFF.
 * ON (only from OFF or FAILED) reruns runtime configuration on fresh firmware
 * within that epoch; it is never implied by scan, DISCONNECT or rebinding.
 * Intent survives unbind/rebind; only a bound owner can change it. */
struct BSSupplicantRadio {
    struct BSSupplicantRequest lease;
    uint32_t intent, reserved;
};
/* failure is the bigsurf::Error of the last failed radio transition, else 0. */
struct BSSupplicantRadioStatus {
    uint32_t version, size;
    uint64_t generation;
    uint32_t intent, state, hardwareKill, firmwareRunning, bound, failure;
};
/* Current association: mac80211's beacon signal average of the AP
 * (ieee80211_rx_bss_info ewma_beacon_signal, 4 beacons before it counts);
 * signalDbm 0 while unknown. associated 0: every other field is zero. */
struct BSSupplicantLink {
    uint32_t version, size;
    uint64_t generation;
    uint32_t associated, frequency, beacons;
    int32_t signalDbm;
    uint8_t bssid[6], reserved[2];
};
// Link-scoped events carry IEEE ID plus one for a negotiated ML lease.
// Zero retains the original unspecified link, independently of IEEE ID 0.
static inline int BSLinkScopedEvent(uint32_t kind) {
    return (kind>=BS_SUPPLICANT_EVENT_AUTH_FRAME && kind<=BS_SUPPLICANT_EVENT_EAPOL_TX) ||
           (kind>=BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT && kind<=BS_SUPPLICANT_EVENT_MGMT_TX);
}
struct BSSupplicantEvent {
    uint32_t version, kind;
    uint64_t generation, sequence;
    uint32_t length, frequency, link, flags;
    int32_t signalDbm;
    uint32_t reserved;
    uint8_t data[BS_SUPPLICANT_MAX_FRAME];
};
#endif
