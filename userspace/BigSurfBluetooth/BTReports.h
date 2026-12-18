/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Discovery-event parsing for bigsurf-btctl radio smoke tests: LE Advertising
 * Report (LE Meta 0x02), LE Extended Advertising Report (LE Meta 0x0d),
 * Inquiry Result (0x02), Inquiry Result with RSSI (0x22), Extended Inquiry
 * Result (0x2f) and Inquiry Complete (0x01). Pure code, no I/O.
 *
 * Layouts and malformed-report handling follow Linux include/net/bluetooth/hci.h
 * and net/bluetooth/hci_event.c (hci_le_adv_report_evt, hci_le_ext_adv_report_evt,
 * hci_inquiry_result_evt, hci_inquiry_result_with_rssi_evt,
 * hci_extended_inquiry_result_evt): a report that does not fit the event ends
 * parsing of that event; reports parsed before it are kept.
 */
#ifndef BIGSURF_BT_REPORTS_H
#define BIGSURF_BT_REPORTS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BSBT_MAX_PEERS 64u
#define BSBT_NAME_MAX 248u            /* Write Local Name / EIR name maximum */
#define BSBT_LEGACY_ADV_MAX 31u       /* HCI_MAX_AD_LENGTH */
#define BSBT_RSSI_UNAVAILABLE 127

enum { BSBT_PEER_LE = 0, BSBT_PEER_BREDR = 1 };

struct bsbt_peer {
    uint8_t kind, addrType, addr[6];
    int8_t rssi;
    uint8_t hasRssi, hasName, nameComplete, hasClass;
    uint16_t legacyTypes;   /* bit n: legacy advertising event type n (0..4) */
    uint16_t extTypes;      /* OR of extended report event_type & 0x7f */
    uint32_t reports, classOfDevice;
    size_t nameLength;
    uint8_t name[BSBT_NAME_MAX];
};

struct bsbt_scan {
    struct bsbt_peer peers[BSBT_MAX_PEERS];
    unsigned count, reports, legacyReports, extReports, malformed, droppedPeers;
    int inquiryComplete;
    uint8_t inquiryStatus;
};

/*
 * Consumes one HCI event (header included, length already framed by the
 * kernel/bridge). Returns 0 if it is not a discovery event, 1 if it was
 * parsed, -1 if it was a discovery event with a malformed report (counted in
 * scan->malformed; earlier reports of the same event are kept).
 */
int bsbt_scan_event(struct bsbt_scan *scan, const uint8_t *event, size_t length);

/* Finds the Complete (0x09) or, failing that, Shortened (0x08) Local Name AD
 * element. Parsing stops at a zero length or an element that overruns the
 * data, as in Linux eir_get_data. Returns 1 if a name was found. */
int bsbt_ad_find_name(const uint8_t *data, size_t length, const uint8_t **name, size_t *nameLength, int *complete);

/* "AA:BB:CC:DD:EE:FF" from a little-endian HCI BD_ADDR. */
void bsbt_format_addr(const uint8_t addr[6], char out[18]);
const char *bsbt_le_addr_type_name(uint8_t type);
const char *bsbt_legacy_adv_type_name(unsigned type);

#ifdef __cplusplus
}
#endif
#endif
