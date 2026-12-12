/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_CONTROL_PROTOCOL_H
#define BIGSURF_CONTROL_PROTOCOL_H
#include <stdint.h>
#include "SecretStore.h"

// Version 4 adds affiliated-link data to scan snapshot entries.
#define BS_CONTROL_VERSION 4U
#define BS_CONTROL_MAX_PACKET 20480U
#define BS_CONTROL_MAX_PROFILES 32U
#define BS_CONTROL_MAX_SCAN_RESULTS 32U
#define BS_CONTROL_MAX_SCAN_SNAPSHOT 128U
#define BS_CONTROL_SCAN_END UINT32_MAX
#define BS_CONTROL_MAX_SSID 32U
#define BS_CONTROL_MAX_SECRET BS_SECRET_MAX
#define BS_CONTROL_MAX_EAP_TEXT 64U   /* BS_ENTERPRISE_TEXT_MAX */
#define BS_CONTROL_MAX_EAP_FILE 8192U /* BS_ENTERPRISE_FILE_MAX */
#define BS_CONTROL_PROFILE_HANDLE_NONE 0ULL

enum BSControlOperation {
    BS_CONTROL_STATUS=1, BS_CONTROL_LIST=2, BS_CONTROL_SCAN=3,
    BS_CONTROL_CONNECT=4, BS_CONTROL_DISCONNECT=5, BS_CONTROL_RADIO=6,
    BS_CONTROL_SET_PRIORITY=7, BS_CONTROL_SAVE=8, BS_CONTROL_FORGET=9,
    BS_CONTROL_REPLACE_SECRET=10, BS_CONTROL_SCAN_RESULTS=11
};
enum BSControlProfileMode {
    BS_CONTROL_MODE_OPEN=0, BS_CONTROL_MODE_WPA2=1, BS_CONTROL_MODE_SAE=2,
    BS_CONTROL_MODE_TRANSITION=3, BS_CONTROL_MODE_SAE_H2E=4,
    BS_CONTROL_MODE_TRANSITION_H2E=5,
    /* 802.1X: WPA2/WPA3-Enterprise with PMF optional, and with PMF required. */
    BS_CONTROL_MODE_EAP_WPA2=6, BS_CONTROL_MODE_EAP_WPA3=7
};
#define BS_CONTROL_MODE_LAST BS_CONTROL_MODE_EAP_WPA3
#define BS_CONTROL_MODES_ALL 0xFFU
/* SAVE fields for modes 6 and 7, mirroring BSEnterpriseProfile. */
enum BSControlEapMethod { BS_CONTROL_EAP_PEAP=1, BS_CONTROL_EAP_TTLS=2, BS_CONTROL_EAP_TLS=3 };
enum BSControlEapPhase2 { BS_CONTROL_EAP_PHASE2_NONE=0, BS_CONTROL_EAP_PHASE2_MSCHAPV2=1, BS_CONTROL_EAP_PHASE2_PAP=2 };
/* NONE is only the user's explicit choice not to validate the server. */
enum BSControlEapTrust { BS_CONTROL_EAP_CA_NONE=0, BS_CONTROL_EAP_CA_FILE=1, BS_CONTROL_EAP_CA_SYSTEM=2 };
/* Requests permit only OFF/ON. UNKNOWN/UNSUPPORTED are observations, not OFF. */
enum BSControlRadioState {
    BS_CONTROL_RADIO_UNKNOWN=0, BS_CONTROL_RADIO_OFF=1,
    BS_CONTROL_RADIO_ON=2, BS_CONTROL_RADIO_UNSUPPORTED=3
};
enum BSControlSecurityBits {
    BS_CONTROL_SECURITY_OPEN=1U, BS_CONTROL_SECURITY_WPA2=2U,
    BS_CONTROL_SECURITY_SAE=4U, BS_CONTROL_SECURITY_WEP=8U,
    BS_CONTROL_SECURITY_ENTERPRISE=16U, BS_CONTROL_SECURITY_WPA1=32U,
    BS_CONTROL_SECURITY_UNKNOWN=64U, BS_CONTROL_SECURITY_PMF_CAPABLE=128U,
    BS_CONTROL_SECURITY_PMF_REQUIRED=256U, BS_CONTROL_SECURITY_OWE=512U,
    BS_CONTROL_SECURITY_UNSUPPORTED_AKM=1024U
};
enum BSControlResult {
    BS_CONTROL_OK=0, BS_CONTROL_INVALID=1, BS_CONTROL_DENIED=2,
    BS_CONTROL_UNAVAILABLE=3, BS_CONTROL_STALE_CONSOLE=4,
    BS_CONTROL_NOT_FOUND=5, BS_CONTROL_FAILED=6, BS_CONTROL_UNSUPPORTED=7,
    BS_CONTROL_BUSY=8, BS_CONTROL_CONFLICT=9, BS_CONTROL_STALE_EPOCH=10,
    BS_CONTROL_TIMEOUT=11, BS_CONTROL_OUTCOME_UNKNOWN=12
};
enum BSControlServiceState {
    BS_CONTROL_SERVICE_UNAVAILABLE=0, BS_CONTROL_SERVICE_STARTING=1,
    BS_CONTROL_SERVICE_READY=2, BS_CONTROL_SERVICE_FAILED=3,
    BS_CONTROL_SERVICE_STOPPING=4
};
enum BSControlPhase {
    BS_CONTROL_PHASE_UNKNOWN=0, BS_CONTROL_PHASE_DISCONNECTED=1,
    BS_CONTROL_PHASE_SCANNING=2, BS_CONTROL_PHASE_AUTHENTICATING=3,
    BS_CONTROL_PHASE_ASSOCIATING=4, BS_CONTROL_PHASE_FOUR_WAY=5,
    BS_CONTROL_PHASE_GROUP_KEY=6, BS_CONTROL_PHASE_COMPLETED=7
};
enum BSControlError {
    BS_CONTROL_ERROR_NONE=0, BS_CONTROL_ERROR_BACKEND_UNAVAILABLE=1,
    BS_CONTROL_ERROR_AUTH_REJECTED=2, BS_CONTROL_ERROR_ASSOC_REJECTED=3,
    BS_CONTROL_ERROR_NETWORK_NOT_FOUND=4, BS_CONTROL_ERROR_CREDENTIAL_REJECTED=5,
    BS_CONTROL_ERROR_UNKNOWN=6, BS_CONTROL_ERROR_STORE=7,
    BS_CONTROL_ERROR_APPLICATION=8, BS_CONTROL_ERROR_CHILD_EXIT=9,
    /* Terminal: the supplicant lost its kernel driver lease (the backend
     * disabled the interface). DRIVER_FAILED when the kernel also published a
     * terminal recovery state or an exhausted recovery budget. Recovery is the
     * broker's bounded child replacement (BrokerExecutor.h). */
    BS_CONTROL_ERROR_DRIVER_LEASE_LOST=10, BS_CONTROL_ERROR_DRIVER_FAILED=11,
    /* 802.1X: the authentication server's certificate failed the profile's
     * trust anchors or server name (upstream EAP-TLS-CERT-ERROR). */
    BS_CONTROL_ERROR_SERVER_UNTRUSTED=12
};
#define BS_CONTROL_ERROR_LAST BS_CONTROL_ERROR_SERVER_UNTRUSTED
enum BSControlObservationFlags {
    BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH=1U,
    BS_CONTROL_OBSERVATION_KERNEL_FRESH=2U
};
enum BSControlScanState {
    BS_CONTROL_SCAN_IDLE=0, BS_CONTROL_SCAN_RUNNING=1,
    BS_CONTROL_SCAN_READY=2, BS_CONTROL_SCAN_FAILED=3
};
enum BSControlScanFlags {
    BS_CONTROL_SCAN_COMPLETE=1U, BS_CONTROL_SCAN_TRUNCATED=2U
};
enum BSControlDisposition {
    BS_CONTROL_NOT_COMMITTED=0,
    BS_CONTROL_ACCEPTED=1, /* asynchronous command accepted, not connected */
    BS_CONTROL_COMMITTED_APPLIED=2,
    BS_CONTROL_COMMITTED_NOT_APPLIED=3,
    BS_CONTROL_PERSISTENCE_INDETERMINATE=4
};

/* Fixed-size, native-endian local IPC. Require exact size/version and canonical
 * zero padding. No peer identity is supplied by the packet. Handles are opaque
 * identifiers, not authorization capabilities. A saved profile keeps its
 * handle across broker restarts (keyed per installation; it reveals nothing
 * about private IDs), but every request still names the current brokerEpoch.
 * STATUS/LIST may use epoch 0 for discovery. All other requests name an epoch.
 * Profile operations compare expectedStoreGeneration under serialization;
 * other operations require that field to be zero. */
struct BSControlRequest {
    uint32_t version, size;
    uint32_t operation, flags;
    uint64_t requestId, brokerEpoch, expectedStoreGeneration;
    union {
        struct { uint32_t reserved; } read;
        struct { uint64_t profileHandle; uint32_t reserved[2]; } profile;
        struct { uint64_t profileHandle; int32_t priority; uint32_t reserved; } priority;
        struct { uint32_t state, reserved; } radio;
        struct {
            /* Zero snapshotId selects the latest snapshot, at offset zero.
             * Subsequent pages name the returned snapshot, never mix scans. */
            uint64_t snapshotId;
            uint32_t offset, reserved;
        } scanResults;
        struct {
            uint64_t profileHandle; /* zero creates; nonzero replaces */
            uint32_t mode, hidden;
            int32_t priority;
            uint8_t ssidLength, reserved0[3];
            uint8_t ssid[BS_CONTROL_MAX_SSID];
            uint32_t secretLength, reserved1;
            uint8_t secret[BS_CONTROL_MAX_SECRET];
            /* Modes 6 and 7 only, all zero otherwise. secret is the EAP
             * password, or the PKCS#12 passphrase for EAP-TLS; ca holds PEM
             * trust anchors exactly when trust is FILE; client a DER PKCS#12
             * exactly for EAP-TLS. Text fields carry no NUL. */
            uint8_t method, phase2, trust, identityLength;
            uint8_t anonymousLength, serverNameLength, reserved2[2];
            uint8_t identity[BS_CONTROL_MAX_EAP_TEXT], anonymous[BS_CONTROL_MAX_EAP_TEXT];
            uint8_t serverName[BS_CONTROL_MAX_EAP_TEXT];
            uint32_t caLength, clientLength;
            uint8_t ca[BS_CONTROL_MAX_EAP_FILE], client[BS_CONTROL_MAX_EAP_FILE];
        } save;
        struct {
            uint64_t profileHandle;
            uint32_t secretLength, reserved;
            uint8_t secret[BS_CONTROL_MAX_SECRET];
        } replaceSecret;
    } body;
};

/* Replies never contain credentials, private filenames or raw upstream text.
 * LIST and SCAN_RESULTS are snapshots, not authority to mutate later. */
struct BSControlProfile {
    uint64_t profileHandle;
    uint32_t mode, hidden;
    int32_t priority;
    uint8_t ssidLength, reserved[7];
    uint8_t ssid[BS_CONTROL_MAX_SSID];
    uint32_t reservedTail;
};
// Zero mlFlags denotes an ordinary BSS. MLD address and link ID together
// identify an affiliate even when two AP MLDs advertise the same SSID.
#define BS_BSS_ML 1U
#define BS_BSS_EML 2U
#define BS_BSS_EHT 4U
#define BS_BSS_RSN 8U
struct BSControlBSS {
    uint8_t bssid[6], reserved0[2];
    uint32_t frequencyMHz;
    int32_t rssiDbm;
    uint32_t securityBits;
    uint8_t ssidLength, reserved1[3];
    uint8_t ssid[BS_CONTROL_MAX_SSID];
    uint8_t mld[6],linkId,mlFlags;
    uint16_t eml,reservedMl;
};
struct BSControlReply {
    uint32_t version, size;
    uint32_t result, operation;
    uint64_t requestId, brokerEpoch, storeGeneration;
    union {
        struct {
            /* Operation bit N corresponds to enum BSControlOperation N.
             * Advertise implemented operations only, not this header's scope. */
            uint64_t supportedOperations;
            uint64_t currentProfileHandle, targetProfileHandle;
            uint64_t kernelGeneration, observedAtMonotonicNs;
            uint32_t serviceState, phase, portAuthorized, observationFlags;
            uint32_t radioState, requestedRadioState, lastError, frequencyMHz;
            uint32_t supportedProfileModes, hiddenProfilesSupported;
            uint8_t bssid[6], reserved0[2];
            uint8_t ssidLength, reserved1[7];
            uint8_t ssid[BS_CONTROL_MAX_SSID];
            /* COMPLETED alone is not authorization; stale observations do not
             * assert a connected link. This is not DHCP/Internet status. */
        } status;
        struct {
            uint32_t count, reserved;
            struct BSControlProfile entries[BS_CONTROL_MAX_PROFILES];
        } list;
        struct {
            uint64_t snapshotId, observedAtMonotonicNs;
            uint32_t ageMs, totalCount, offset, count;
            uint32_t nextOffset, state, flags, reserved;
            struct BSControlBSS entries[BS_CONTROL_MAX_SCAN_RESULTS];
        } scan;
        struct {
            uint64_t profileHandle; /* SAVE returns the resolved handle */
            uint32_t disposition, reserved;
        } mutation;
    } body;
};

#if defined(__cplusplus)
#define BS_CONTROL_ASSERT static_assert
#else
#define BS_CONTROL_ASSERT _Static_assert
#endif
BS_CONTROL_ASSERT(sizeof(struct BSControlRequest)==17720,"request wire size changed");
BS_CONTROL_ASSERT(sizeof(struct BSControlRequest)<=BS_CONTROL_MAX_PACKET,"control request exceeds packet bound");
BS_CONTROL_ASSERT(sizeof(struct BSControlProfile)==64,"profile wire size changed");
BS_CONTROL_ASSERT(sizeof(struct BSControlBSS)==68,"BSS wire size changed");
BS_CONTROL_ASSERT(sizeof(struct BSControlReply)==2264,"reply wire size changed");
BS_CONTROL_ASSERT(sizeof(struct BSControlReply)<=BS_CONTROL_MAX_PACKET,"control reply exceeds packet bound");
#undef BS_CONTROL_ASSERT
#endif
