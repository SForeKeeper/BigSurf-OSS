// SPDX-License-Identifier: MIT
// #107 S2 B4: the takeover checks T2 and T3 (TakeoverChecks.hpp); #47 I3: T2's pipe test, T4 and T5. Register fields from drm-kmod
// i915/display/skl_universal_plane_regs.h; table and slice arithmetic from skl_watermark.c.
#include "TakeoverChecks.hpp"

namespace bsxe::takeover {
namespace {

constexpr uint32_t kCtlEnable = 1u << 31;                  // PLANE_CTL_ENABLE
constexpr uint32_t kCtlFormatIcl = 0x1fu << 23;            // PLANE_CTL_FORMAT_MASK_ICL (27:23)
constexpr uint32_t kCtlFormatXrgb8888 = 4u << 24;          // PLANE_CTL_FORMAT_XRGB_8888
constexpr uint32_t kCtlOrderRgbx = 1u << 20;               // PLANE_CTL_ORDER_RGBX
constexpr uint32_t kCtlTiled = 7u << 10;                   // PLANE_CTL_TILED_MASK (12:10); 0 = linear
constexpr uint32_t kCtlRotate = 3u;                        // PLANE_CTL_ROTATE_MASK
constexpr uint32_t kCtlFlipHorizontal = 1u << 8;           // PLANE_CTL_FLIP_HORIZONTAL (icl+)
constexpr uint32_t kColorAlpha = 3u << 4;                  // PLANE_COLOR_ALPHA_MASK
constexpr uint32_t kSurfAddr = 0xfffff000u;                // PLANE_SURF_ADDR_MASK
constexpr uint32_t kStrideMask = 0xfffu;                   // PLANE_STRIDE__MASK (11:0)
constexpr unsigned kSliceBlocks = 4096 / 4;                // xe2_lpd dbuf.size / slices (intel_display_device.c)

}  // namespace

PlaneVerdict initialPlane(const PlaneRegs &r, const RamBlock &block, uint64_t *bytes) {
    *bytes = 0;
    if (!(r.ctl & kCtlEnable)) return PlaneVerdict::Disabled;
    if (r.joiner) return PlaneVerdict::Joiner;
    // skl_format_to_fourcc: XRGB_8888 with BGRX order and no alpha is DRM_FORMAT_XRGB8888, what macOS writes
    if ((r.ctl & kCtlFormatIcl) != kCtlFormatXrgb8888 || (r.ctl & kCtlOrderRgbx) || (r.colorCtl & kColorAlpha))
        return PlaneVerdict::NotXrgb8888;
    if (r.ctl & kCtlTiled) return PlaneVerdict::Tiled;
    if ((r.ctl & kCtlRotate) || (r.ctl & kCtlFlipHorizontal)) return PlaneVerdict::Rotated;
    if (r.offset) return PlaneVerdict::Offset;  // Linux warns and scans from base: our pages would be off
    const uint64_t base = r.surf & kSurfAddr;
    const uint64_t height = (r.size >> 16) + 1, pitch = uint64_t(r.stride & kStrideMask) * 64;
    const uint64_t size = pitch * height;
    if (!block.bytes || base < block.gpu || base - block.gpu >= block.bytes || size > block.bytes - (base - block.gpu))
        return PlaneVerdict::OutsideBlock;
    *bytes = size;
    return PlaneVerdict::Adopt;
}

const char *planeVerdictName(PlaneVerdict v) {
    switch (v) {
    case PlaneVerdict::Adopt: return "adopt";
    case PlaneVerdict::Disabled: return "plane-disabled";
    case PlaneVerdict::Joiner: return "joiner";
    case PlaneVerdict::NotXrgb8888: return "not-xrgb8888";
    case PlaneVerdict::Tiled: return "tiled";
    case PlaneVerdict::Rotated: return "rotated";
    case PlaneVerdict::Offset: return "offset";
    case PlaneVerdict::OutsideBlock: return "outside-block";
    }
    return "?";
}

DbufResult dbufPipeAAlone(const uint32_t (&bufCfg)[kPipeAPlanes], bool joinedMbus) {
    // skl_wm_get_hw_state: the union of the planes' entries (skl_ddb_entry_init_from_hw: end field + 1 when
    // nonzero), offset by mbus_ddb_offset (slice S1 for pipe A: 0), then skl_ddb_dbuf_slice_mask.
    unsigned start = 0, end = 0;
    for (uint32_t v : bufCfg) {
        unsigned s = v & 0xfffu, e = (v >> 16) & 0xfffu;
        if (e) ++e;
        if (!e) continue;  // skl_ddb_entry_union ignores an entry without an end
        if (end == 0) { start = s; end = e; continue; }
        if (s < start) start = s;
        if (e > end) end = e;
    }
    DbufResult r{false, 0, uint8_t(joinedMbus ? 0xf : 0x3)};  // adlp_allowed_dbufs, active pipes = A
    for (unsigned slice = start / kSliceBlocks; end > start && slice <= (end - 1) / kSliceBlocks; ++slice)
        r.used = uint8_t(r.used | (1u << slice));
    r.misconfigured = (r.used & ~r.allowed) != 0;
    return r;
}

bool pipeUnscaled(uint32_t planeSize, uint32_t pipeSrc, uint32_t psCtrl1, uint32_t psCtrl2) {
    constexpr uint32_t kScalerEnable = 1u << 31;  // PS_SCALER_EN
    const uint32_t planeW = (planeSize & 0xffffu) + 1, planeH = (planeSize >> 16) + 1;
    const uint32_t pipeW = (pipeSrc >> 16) + 1, pipeH = (pipeSrc & 0xffffu) + 1;
    return planeW == pipeW && planeH == pipeH && !(psCtrl1 & kScalerEnable) && !(psCtrl2 & kScalerEnable);
}

namespace {

struct CdclkEntry { uint32_t cdclk, ratio; uint16_t waveform; };
// xe2lpd_cdclk_table (intel_cdclk.c:1439-1462), refclk 38400 for every entry
constexpr CdclkEntry kXe2lpdCdclk[] = {
    {153600, 16, 0xaaaa}, {172800, 16, 0xad5a}, {192000, 16, 0xb6b6}, {211200, 16, 0xdbb6}, {230400, 16, 0xeeee},
    {249600, 16, 0xf7de}, {268800, 16, 0xfefe}, {288000, 16, 0xfffe}, {307200, 16, 0xffff}, {330000, 25, 0xdbb6},
    {360000, 25, 0xeeee}, {390000, 25, 0xf7de}, {420000, 25, 0xfefe}, {450000, 25, 0xfffe}, {480000, 25, 0xffff},
    {487200, 29, 0xfefe}, {522000, 29, 0xfffe}, {556800, 29, 0xffff}, {571200, 34, 0xfefe}, {612000, 34, 0xfffe},
    {652800, 34, 0xffff},
};
constexpr uint32_t kRef = 38400;

unsigned popcount16(uint32_t v) {
    unsigned n = 0;
    for (v &= 0xffffu; v; v &= v - 1) ++n;
    return n;
}

uint32_t divRoundClosest(uint64_t a, uint64_t b) { return uint32_t((a + b / 2) / b); }

uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t *p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }
bool same(const uint8_t *p, const char *s, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (p[i] != uint8_t(s[i])) return false;
    return true;
}

}  // namespace

CdclkVerdict cdclkKept(const CdclkRegs &r, uint32_t *cdclkKHz) {
    *cdclkKHz = 0;
    // icl_readout_refclk: DSSM 31:29, 2 = 38.4 MHz (the only reference the xe2lpd table has)
    if (((r.dssm >> 29) & 7u) != 2u) return CdclkVerdict::RefClock;
    // bxt_de_pll_readout: enabled and locked, ratio in 7:0. Off: cdclk = bypass, which sanitize reprograms.
    if (!(r.pllEnable & (1u << 31)) || !(r.pllEnable & (1u << 30))) return CdclkVerdict::PllOff;
    const uint32_t vco = (r.pllEnable & 0xffu) * kRef;
    static constexpr uint32_t kDiv[4] = {2, 3, 4, 8};  // BXT_CDCLK_CD2X_DIV_SEL 23:22
    const uint32_t div = kDiv[(r.ctl >> 22) & 3u];
    uint32_t cdclk;
    if (r.squash & (1u << 31)) {                        // CDCLK_SQUASH_ENABLE
        const uint32_t size = ((r.squash >> 24) & 0xfu) + 1;
        const uint32_t waveform = (r.squash & 0xffffu) >> (16 - size);
        cdclk = divRoundClosest(uint64_t(popcount16(waveform)) * vco, uint64_t(size) * div);
    } else {
        cdclk = divRoundClosest(vco, div);
    }
    *cdclkKHz = cdclk;
    // bxt_sanitize_cdclk: bxt_calc_cdclk(cdclk) == cdclk, i.e. a table entry, and its VCO equals the readout's
    const CdclkEntry *e = nullptr;
    for (const CdclkEntry &x : kXe2lpdCdclk)
        if (x.cdclk >= cdclk) { e = &x; break; }
    if (!e || e->cdclk != cdclk) return CdclkVerdict::NotInTable;
    if (e->ratio * kRef != vco) return CdclkVerdict::Vco;
    // bxt_cdclk_ctl: divider from cdclk_divider(cdclk, vco, waveform), MDCLK source = CDCLK PLL (display 20), no
    // decimal field on display 20; the CD2X pipe field (21:19) is ignored on both sides
    const uint32_t twice = divRoundClosest(uint64_t(vco) * popcount16(e->waveform ? e->waveform : 0xffffu),
                                           uint64_t(cdclk) * 16);
    uint32_t sel = 0;
    switch (twice) {
    case 2: sel = 0; break;
    case 3: sel = 1; break;
    case 4: sel = 2; break;
    case 8: sel = 3; break;
    default: return CdclkVerdict::Divider;
    }
    const uint32_t expected = sel << 22 | 1u << 25, pipeField = 7u << 19;
    if ((r.ctl & ~pipeField) != expected) return CdclkVerdict::CtlMismatch;
    return CdclkVerdict::Kept;
}

const char *cdclkVerdictName(CdclkVerdict v) {
    switch (v) {
    case CdclkVerdict::Kept: return "kept";
    case CdclkVerdict::RefClock: return "refclk";
    case CdclkVerdict::PllOff: return "pll-off";
    case CdclkVerdict::Divider: return "divider";
    case CdclkVerdict::NotInTable: return "not-in-table";
    case CdclkVerdict::Vco: return "vco";
    case CdclkVerdict::CtlMismatch: return "cdclk-ctl";
    }
    return "?";
}

VbtVerdict opregionVbt(const uint8_t *op, uint32_t bytes, uint64_t asls, VbtSource &out) {
    constexpr uint32_t kSize = 8192, kAsleOffset = 0x300, kMboxAsle = 1u << 2;
    out = VbtSource{};
    if (!op || bytes < kSize || !same(op, "IntelGraphicsMem", 16)) return VbtVerdict::OpRegionSignature;
    const uint8_t minor = op[0x16], major = op[0x17];   // header.over
    const uint32_t mboxes = le32(op + 0x58);
    // ASLE: rvda at +0xba, rvds at +0xc2 (struct opregion_asle)
    const uint64_t rvda = (mboxes & kMboxAsle) ? le64(op + kAsleOffset + 0xba) : 0;
    const uint32_t rvds = (mboxes & kMboxAsle) ? le32(op + kAsleOffset + 0xc2) : 0;
    if (major >= 2 && rvda && rvds) {
        out.external = true;
        out.rvda = (major > 2 || minor >= 1) ? rvda + asls : rvda;
        out.size = rvds;
        return VbtVerdict::EdpPortA;  // the caller maps it and runs vbtEdpPortA; Linux falls back to mailbox 4
    }
    opregionMailboxVbt(op, out);
    return VbtVerdict::EdpPortA;
}

void opregionMailboxVbt(const uint8_t *op, VbtSource &out) {
    constexpr uint32_t kSize = 8192, kVbtOffset = 0x400, kAsleExtOffset = 0x1c00, kMboxAsleExt = 1u << 4;
    out = VbtSource{};
    out.offset = kVbtOffset;
    out.size = ((le32(op + 0x58) & kMboxAsleExt) ? kAsleExtOffset : kSize) - kVbtOffset;
}

VbtVerdict vbtEdpPortA(const uint8_t *vbt, uint32_t bytes, uint32_t *version) {
    constexpr uint32_t kVbtHeader = 48, kBdbHeader = 22, kGeneralDefs = 2, kMipiSequence = 53;
    *version = 0;
    if (!vbt || bytes < kVbtHeader || !same(vbt, "$VBT", 4)) return VbtVerdict::VbtSignature;
    const uint32_t vbtSize = le16(vbt + 24), bdbOffset = le32(vbt + 28);
    if (vbtSize > bytes) return VbtVerdict::VbtBounds;
    if (bdbOffset > vbtSize || kBdbHeader > vbtSize - bdbOffset) return VbtVerdict::BdbBounds;
    const uint8_t *bdb = vbt + bdbOffset;
    const uint32_t bdbSize = le16(bdb + 20), headerSize = le16(bdb + 18);
    if (bdbSize > vbtSize - bdbOffset) return VbtVerdict::BdbBounds;
    *version = le16(bdb + 16);
    // find_raw_section (intel_bios.c:96-125) with _get_blocksize (MIPI sequence v3+ has a 32-bit size)
    const uint8_t *defs = nullptr;
    uint32_t defsSize = 0;
    for (uint32_t index = headerSize; index + 3 < bdbSize;) {
        const uint8_t id = bdb[index];
        uint32_t size = le16(bdb + index + 1);
        if (id == kMipiSequence && index + 8 <= bdbSize && bdb[index + 3] >= 3) size = le32(bdb + index + 4);
        index += 3;
        if (size > bdbSize - index) break;
        if (id == kGeneralDefs) {
            defs = bdb + index;
            defsSize = size;
            break;
        }
        index += size;
    }
    constexpr uint32_t kDefsHeader = 5;  // crt_ddc_gmbus_pin, dpms bits, boot_display[2], child_dev_size
    if (!defs || defsSize < kDefsHeader) return VbtVerdict::NoGeneralDefinitions;
    const uint32_t childSize = defs[4];
    if (childSize < 17) return VbtVerdict::ChildSize;  // dvo_port is byte 16 of child_device_config
    constexpr uint16_t kDpOutput = 1u << 2, kInternal = 1u << 12;
    constexpr uint8_t kDvoHdmiA = 0, kDvoDpA = 10;
    for (uint32_t off = kDefsHeader; off + childSize <= defsSize; off += childSize) {
        const uint8_t *child = defs + off;
        const uint16_t type = le16(child + 2);
        const uint8_t port = child[16];
        if (type && (type & kDpOutput) && (type & kInternal) && (port == kDvoHdmiA || port == kDvoDpA))
            return VbtVerdict::EdpPortA;
    }
    return VbtVerdict::NoEdpPortA;
}

const char *vbtVerdictName(VbtVerdict v) {
    switch (v) {
    case VbtVerdict::EdpPortA: return "edp-port-a";
    case VbtVerdict::OpRegionSignature: return "opregion-signature";
    case VbtVerdict::NoVbt: return "no-vbt";
    case VbtVerdict::VbtSignature: return "vbt-signature";
    case VbtVerdict::VbtBounds: return "vbt-bounds";
    case VbtVerdict::BdbBounds: return "bdb-bounds";
    case VbtVerdict::NoGeneralDefinitions: return "no-general-definitions";
    case VbtVerdict::ChildSize: return "child-size";
    case VbtVerdict::NoEdpPortA: return "no-edp-port-a";
    }
    return "?";
}

}  // namespace bsxe::takeover
