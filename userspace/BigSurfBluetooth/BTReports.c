/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Discovery-event parsing for bigsurf-btctl; see BTReports.h for the Linux sources. */
#include "BTReports.h"
#include <stdio.h>
#include <string.h>

#define EV_INQUIRY_COMPLETE 0x01u
#define EV_INQUIRY_RESULT 0x02u
#define EV_INQUIRY_RESULT_RSSI 0x22u
#define EV_EXT_INQUIRY_RESULT 0x2fu
#define EV_LE_META 0x3eu
#define LE_ADVERTISING_REPORT 0x02u
#define LE_EXT_ADV_REPORT 0x0du

#define INQUIRY_INFO_SIZE 14u            /* struct inquiry_info */
#define INQUIRY_RSSI_SIZE 14u            /* struct inquiry_info_rssi */
#define INQUIRY_RSSI_PSCAN_SIZE 15u      /* struct inquiry_info_rssi_pscan */
#define EXT_INQUIRY_SIZE 254u            /* struct extended_inquiry_info */
#define LE_ADV_INFO_SIZE 9u              /* struct hci_ev_le_advertising_info, without data/rssi */
#define LE_EXT_ADV_INFO_SIZE 24u         /* struct hci_ev_le_ext_adv_info, without data */

int bsbt_ad_find_name(const uint8_t *data, size_t length, const uint8_t **name, size_t *nameLength, int *complete) {
    const uint8_t *shortName = NULL;
    size_t shortLength = 0;
    size_t i = 0;
    while (i < length) {
        const size_t field = data[i];
        if (!field || field > length - i - 1) break; /* end of significant part, or overrun */
        const uint8_t type = data[i + 1];
        if (type == 0x09) {
            *name = data + i + 2;
            *nameLength = field - 1;
            *complete = 1;
            return 1;
        }
        if (type == 0x08 && !shortName) {
            shortName = data + i + 2;
            shortLength = field - 1;
        }
        i += field + 1;
    }
    if (!shortName) return 0;
    *name = shortName;
    *nameLength = shortLength;
    *complete = 0;
    return 1;
}

void bsbt_format_addr(const uint8_t addr[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

const char *bsbt_le_addr_type_name(uint8_t type) {
    switch (type) {
    case 0x00: return "public";
    case 0x01: return "random";
    case 0x02: return "public-identity";
    case 0x03: return "random-identity";
    case 0xff: return "anonymous";
    default: return "unknown";
    }
}

const char *bsbt_legacy_adv_type_name(unsigned type) {
    static const char *const names[] = {"adv_ind", "adv_direct_ind", "adv_scan_ind", "adv_nonconn_ind", "scan_rsp"};
    return type < sizeof(names) / sizeof(names[0]) ? names[type] : "unknown";
}

static struct bsbt_peer *peer_for(struct bsbt_scan *scan, uint8_t kind, uint8_t addrType, const uint8_t *addr) {
    for (unsigned i = 0; i < scan->count; ++i) {
        struct bsbt_peer *p = &scan->peers[i];
        if (p->kind == kind && p->addrType == addrType && !memcmp(p->addr, addr, 6)) return p;
    }
    if (scan->count >= BSBT_MAX_PEERS) { ++scan->droppedPeers; return NULL; }
    struct bsbt_peer *p = &scan->peers[scan->count++];
    memset(p, 0, sizeof(*p));
    p->kind = kind;
    p->addrType = addrType;
    memcpy(p->addr, addr, 6);
    return p;
}

static void note_rssi(struct bsbt_peer *p, int8_t rssi) {
    if (rssi == BSBT_RSSI_UNAVAILABLE) return;
    p->rssi = rssi;
    p->hasRssi = 1;
}

/* A complete name replaces anything; a shortened one never replaces a complete one. */
static void note_data(struct bsbt_peer *p, const uint8_t *data, size_t length) {
    const uint8_t *name = NULL;
    size_t nameLength = 0;
    int complete = 0;
    if (!bsbt_ad_find_name(data, length, &name, &nameLength, &complete)) return;
    if (p->hasName && p->nameComplete && !complete) return;
    if (nameLength > BSBT_NAME_MAX) nameLength = BSBT_NAME_MAX;
    memcpy(p->name, name, nameLength);
    p->nameLength = nameLength;
    p->hasName = 1;
    p->nameComplete = (uint8_t)complete;
}

static uint32_t class_at(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16; }

static int le_adv_report(struct bsbt_scan *scan, const uint8_t *b, size_t n) {
    if (!n) return -1;
    unsigned num = b[0];
    size_t at = 1;
    while (num--) {
        if (n - at < LE_ADV_INFO_SIZE) return -1;
        const uint8_t *info = b + at;
        const size_t dataLength = info[8];
        if (n - at - LE_ADV_INFO_SIZE < dataLength + 1) return -1; /* data + rssi */
        if (dataLength > BSBT_LEGACY_ADV_MAX) return -1;            /* "Dropping invalid advertising data" */
        at += LE_ADV_INFO_SIZE + dataLength + 1;
        ++scan->reports;
        ++scan->legacyReports;
        struct bsbt_peer *p = peer_for(scan, BSBT_PEER_LE, info[1], info + 2);
        if (!p) continue;
        ++p->reports;
        if (info[0] < 16) p->legacyTypes |= (uint16_t)(1u << info[0]);
        note_rssi(p, (int8_t)info[LE_ADV_INFO_SIZE + dataLength]);
        note_data(p, info + LE_ADV_INFO_SIZE, dataLength);
    }
    return 1;
}

static int le_ext_adv_report(struct bsbt_scan *scan, const uint8_t *b, size_t n) {
    if (!n) return -1;
    unsigned num = b[0];
    size_t at = 1;
    while (num--) {
        if (n - at < LE_EXT_ADV_INFO_SIZE) return -1;
        const uint8_t *info = b + at;
        const size_t dataLength = info[23];
        if (n - at - LE_EXT_ADV_INFO_SIZE < dataLength) return -1;
        at += LE_EXT_ADV_INFO_SIZE + dataLength;
        ++scan->reports;
        ++scan->extReports;
        struct bsbt_peer *p = peer_for(scan, BSBT_PEER_LE, info[2], info + 3);
        if (!p) continue;
        ++p->reports;
        p->extTypes |= (uint16_t)((info[0] | info[1] << 8) & 0x7f);
        note_rssi(p, (int8_t)info[13]);
        note_data(p, info + LE_EXT_ADV_INFO_SIZE, dataLength);
    }
    return 1;
}

static void inquiry_peer(struct bsbt_scan *scan, const uint8_t *addr, const uint8_t *cls, const int8_t *rssi,
                         const uint8_t *eir, size_t eirLength) {
    ++scan->reports;
    struct bsbt_peer *p = peer_for(scan, BSBT_PEER_BREDR, 0, addr);
    if (!p) return;
    ++p->reports;
    p->classOfDevice = class_at(cls);
    p->hasClass = 1;
    if (rssi) note_rssi(p, *rssi);
    if (eir) note_data(p, eir, eirLength);
}

int bsbt_scan_event(struct bsbt_scan *scan, const uint8_t *e, size_t length) {
    if (!scan || !e || length < 2 || (size_t)e[1] + 2 != length) return 0;
    const uint8_t code = e[0];
    const uint8_t *b = e + 2;
    const size_t n = e[1];
    int rc = 1;
    switch (code) {
    case EV_INQUIRY_COMPLETE:
        if (n != 1) { rc = -1; break; }
        scan->inquiryComplete = 1;
        scan->inquiryStatus = b[0];
        break;
    case EV_INQUIRY_RESULT: { /* Linux pulls num * sizeof(inquiry_info): at least that much. */
        if (!n) { rc = -1; break; }
        const unsigned num = b[0];
        if (n - 1 < (size_t)num * INQUIRY_INFO_SIZE) { rc = -1; break; }
        for (unsigned i = 0; i < num; ++i) {
            const uint8_t *info = b + 1 + i * INQUIRY_INFO_SIZE;
            inquiry_peer(scan, info, info + 9, NULL, NULL, 0);
        }
        break;
    }
    case EV_INQUIRY_RESULT_RSSI: { /* Linux accepts exactly num*15 (pscan) or num*14 bytes. */
        if (!n) { rc = -1; break; }
        const unsigned num = b[0];
        if (!num) break;
        size_t size = 0;
        if (n - 1 == (size_t)num * INQUIRY_RSSI_PSCAN_SIZE) size = INQUIRY_RSSI_PSCAN_SIZE;
        else if (n - 1 == (size_t)num * INQUIRY_RSSI_SIZE) size = INQUIRY_RSSI_SIZE;
        else { rc = -1; break; }
        for (unsigned i = 0; i < num; ++i) {
            const uint8_t *info = b + 1 + i * size;
            const size_t cls = size == INQUIRY_RSSI_PSCAN_SIZE ? 9 : 8;
            const int8_t rssi = (int8_t)info[size - 1];
            inquiry_peer(scan, info, info + cls, &rssi, NULL, 0);
        }
        break;
    }
    case EV_EXT_INQUIRY_RESULT: { /* Linux pulls num * sizeof(extended_inquiry_info). */
        if (!n) { rc = -1; break; }
        const unsigned num = b[0];
        if (n - 1 < (size_t)num * EXT_INQUIRY_SIZE) { rc = -1; break; }
        for (unsigned i = 0; i < num; ++i) {
            const uint8_t *info = b + 1 + i * EXT_INQUIRY_SIZE;
            const int8_t rssi = (int8_t)info[13];
            inquiry_peer(scan, info, info + 8, &rssi, info + 14, EXT_INQUIRY_SIZE - 14);
        }
        break;
    }
    case EV_LE_META:
        if (!n) return 0;
        if (b[0] == LE_ADVERTISING_REPORT) rc = le_adv_report(scan, b + 1, n - 1);
        else if (b[0] == LE_EXT_ADV_REPORT) rc = le_ext_adv_report(scan, b + 1, n - 1);
        else return 0;
        break;
    default:
        return 0;
    }
    if (rc < 0) ++scan->malformed;
    return rc;
}
