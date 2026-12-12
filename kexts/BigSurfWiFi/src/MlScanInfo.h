// SPDX-License-Identifier: BSD-3-Clause
// Common information shared by scan RX and readers of the effective BSS IEs.
#pragma once
#include <stdint.h>
#include <stddef.h>

struct BSMlScanInfo {
    uint8_t address[6], linkId, hasEml;
    uint16_t eml;
    uint8_t mldId, hasMldId;
};

// ieee80211_mle_size_ok and ieee80211_mle_get_eml_cap. The length includes
// the common length octet. Fields added by later revisions follow these.
static inline int BSMlReadCommon(const uint8_t *p, size_t length, struct BSMlScanInfo *info) {
    if (length < 3) return 0;
    unsigned control = p[0] | ((unsigned)p[1] << 8);
    if ((control & 0x137) != 0x130) return 0;
    unsigned emlOffset = 9 + ((control & 0x40) ? 2 : 0);
    unsigned idOffset = emlOffset + ((control & 0x80) ? 2 : 0) + 2;
    unsigned required = idOffset + !!(control & 0x200) + ((control & 0x400) ? 2 : 0) + !!(control & 0x800);
    if (p[2] < required || (size_t)p[2] + 2 > length || (p[3] & 1)) return 0;
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i) any |= p[3+i];
    if (!any || (p[9]&15)==15) return 0;
    for (unsigned i = 0; i < 6; ++i) info->address[i] = p[3+i];
    info->linkId = p[9] & 15;
    const uint8_t *common = p + 2;
    info->hasEml = !!(control & 0x80);
    info->eml = info->hasEml ? (uint16_t)(common[emlOffset] | ((unsigned)common[emlOffset+1] << 8)) : 0;
    info->hasMldId = !!(control & 0x200);
    info->mldId = info->hasMldId ? common[idOffset] : 0;
    return 1;
}

// Only the common part identifies the BSS. Per-STA profiles can continue
// into Fragment elements, whereas the common part fits in the leading IE.
static inline int BSMlBssInfo(const uint8_t *ies, size_t length, struct BSMlScanInfo *info) {
    unsigned index=0;
    for (size_t pos=0;pos<length;) {
        if (length-pos<2 || ies[pos+1]>length-pos-2) return 0;
        if (ies[pos]==85 && ies[pos+1]) index=ies[pos+2];
        pos+=2+ies[pos+1];
    }
    for (size_t pos = 0; pos + 2 <= length;) {
        const uint8_t *e = ies + pos;
        if (e[1] > length - pos - 2) return 0;
        if (e[0] == 255 && e[1] && e[2] == 107 && BSMlReadCommon(e+3, e[1]-1, info) &&
            (!info->mldId || info->mldId==index))
            return 1;
        pos += 2 + e[1];
    }
    return 0;
}
