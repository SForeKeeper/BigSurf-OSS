// SPDX-License-Identifier: MIT
#pragma once
// #604 (Night Shift), behind bigsurf-gamma=1: IOGraphics' gamma tables and the accelerator's post-gamma tables to
// the KMS bridge (contract version 6 `gamma`), for the panel's framebuffer and the head framebuffers alike.
//
// IOFramebuffer::open reads IOFBGammaWidth and IOFBGammaCount into its private gamma format (25G241 IOGraphics
// open 0x1a574-0x1a5ee); updateGammaTable converts every client table to that format (to 16 bits and 1024 entries
// with these values; it adopts the first table's own count when none is published) and calls the driver's
// setGammaTable, the variant with syncToVBL (vtable 0x888) or the older one (0xa20). extSetGammaTable admits up to
// 3 channels, 1024 entries and 16 bits. CoreDisplay sends 3 channels (set_device_transfer_callback ->
// _IOFBSetGamma). Like Apple's ICL framebuffer, which takes 3 channels of 256 or 1024 entries at most 16 bits wide,
// these take only the format they publish, 3 x 1024 x 16, red then green then blue; anything else is a bad
// argument. Each accepted call is one KmsHead::gamma, which queues the bridge's colour commit and returns.
#include <PostGamma.hpp>
#include "KmsHead.hpp"

namespace BigSurfDisplay {

constexpr uint32_t kGammaWidth = 16;
static_assert(bsaccel::kGammaEntries == kBsxeKmsGammaEntries, "one table size across the accelerator and the bridge");

// A framebuffer's gamma: what it did with tables (published as "BigSurfGamma") and the last table it took, which
// it sends again after a bind (resend): IOGraphics sends a table when the display opens and when a client changes
// it, and a head bound later (a sink plugged in after login) would otherwise scan out without it. Linux keeps the
// table in the CRTC state across modesets the same way. Every member is used on the framebuffer's gate.
struct GammaState {
    uint32_t ok = 0, refused = 0, failed = 0, off = 0, resent = 0;   // refused: bad argument; failed: the bridge's
    uint32_t tables = 0, requests = 0;   // calls from IOGraphics (setGammaTable) and from the accelerator (selector)
    uint32_t entries = 0;                                              // of the last accepted table (0: off)
    IOReturn last = kIOReturnSuccess;
    bool have = false;                                                 // table/entries hold a table to resend
    uint16_t table[3 * kBsxeKmsGammaEntries]{};

    IOReturn apply(KmsHead &kms, const uint16_t *lut, uint32_t count) {
        have = true; entries = count;
        if (count) memcpy(table, lut, sizeof(table));
        if (!count) ++off;
        return note(kms.gamma(count ? table : nullptr, count));
    }
    // After a successful bind: the table again, when there is one and the bridge takes tables (version 6).
    void resend(KmsHead &kms) {
        if (!have || kms.version() < 6) return;
        ++resent;
        note(kms.gamma(entries ? table : nullptr, entries));
    }
    IOReturn note(IOReturn result) {
        last = result;
        if (result == kIOReturnSuccess) ++ok; else ++failed;
        return result;
    }
};

struct GammaArgs { UInt32 channels, count, width; const void *data; };   // setGammaTable's, through a gate

inline bool gammaTableArgs(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, const void *data) {
    return channelCount == 3 && dataCount == kBsxeKmsGammaEntries && dataWidth == kGammaWidth && data;
}

// IOFramebuffer::setGammaTable's arguments to the head: one KmsHead::gamma when they are the published format.
inline IOReturn setGammaTable(KmsHead &kms, GammaState &state, UInt32 channelCount, UInt32 dataCount,
                              UInt32 dataWidth, const void *data) {
    ++state.tables;
    if (!gammaTableArgs(channelCount, dataCount, dataWidth, data)) { ++state.refused; return kIOReturnBadArgument; }
    return state.apply(kms, static_cast<const uint16_t *>(data), dataCount);
}

// The accelerator's request (bsaccel::kGammaSelector): entries 1024 with its table, or 0 for gamma off.
inline bool gammaRequestOk(const bsaccel::GammaRequest *request) {
    return request && request->version == bsaccel::kGammaRequestVersion &&
           (!request->entries || request->entries == bsaccel::kGammaEntries);
}
inline IOReturn setGammaRequest(KmsHead &kms, GammaState &state, const bsaccel::GammaRequest *request) {
    ++state.requests;
    if (!gammaRequestOk(request)) { ++state.refused; return kIOReturnBadArgument; }
    return state.apply(kms, request->lut, request->entries);
}

inline void gammaText(const GammaState &r, char *out, size_t size) {
    snprintf(out, size, "tables=%u requests=%u ok=%u refused=%u failed=%u off=%u resent=%u entries=%u rc=0x%x",
             r.tables, r.requests, r.ok, r.refused, r.failed, r.off, r.resent, r.entries, unsigned(r.last));
}

// bigsurf-gamma=1 (bsaccel::kGammaBootArg)
inline bool gammaEnabled(int bootArgValue) { return bootArgValue == 1; }

}
