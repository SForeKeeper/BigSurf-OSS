// SPDX-License-Identifier: MIT
// #107 S2 B4: what Linux's display readout and sanitize must find for the
// takeover to keep the panel lit, as checks on register values. Build profile disp only; pure functions, host-tested
// on captured values (tests/kms/TakeoverTests.cpp). The S3 probe reads the registers and calls them.
#pragma once
#include <stdint.h>

namespace bsxe::takeover {

// T2: plane 1 of pipe A as skl_get_initial_plane_config reads it (skl_universal_plane.c:2767-2925).
struct PlaneRegs {
    uint32_t ctl;        // PLANE_CTL_1_A 0x70180
    uint32_t colorCtl;   // PLANE_COLOR_CTL_1_A 0x701cc
    uint32_t stride;     // PLANE_STRIDE_1_A 0x70188 (64-byte units for linear)
    uint32_t size;       // PLANE_SIZE_1_A 0x70190
    uint32_t surf;       // PLANE_SURF_1_A 0x7019c
    uint32_t offset;     // PLANE_OFFSET_1_A 0x701a4
    bool joiner;         // crtc_state->joiner_pipes != 0
};
struct RamBlock { uint64_t gpu, bytes; };  // DisplayEarly's published block (bytes 0: none)
enum class PlaneVerdict : uint8_t { Adopt, Disabled, Joiner, NotXrgb8888, Tiled, Rotated, Offset, OutsideBlock };
// Adopt: Linux reads an unrotated, linear XRGB8888 framebuffer whose pitch x height lies inside the block, so
// E-DISP-INIT can wrap the block's pages. *bytes = pitch * height (linear: no height alignment).
PlaneVerdict initialPlane(const PlaneRegs &r, const RamBlock &block, uint64_t *bytes);
const char *planeVerdictName(PlaneVerdict v);

// T3: skl_dbuf_is_misconfigured (skl_watermark.c:3688-3718) for pipe A alone on Xe2 LPD (4 slices of 1024 blocks):
// the slices the pipe's planes use must lie inside adlp_allowed_dbufs' mask for that pipe set. With one active pipe
// no other pipe's allocation can overlap. bufCfg = PLANE_BUF_CFG_1..5_A and CUR_BUF_CFG_A as read.
constexpr unsigned kPipeAPlanes = 6;
struct DbufResult { bool misconfigured; uint8_t used, allowed; };
DbufResult dbufPipeAAlone(const uint32_t (&bufCfg)[kPipeAPlanes], bool joinedMbus);

// ---- #47 xe internal I3, read before any display write -------------------------------------------------------

// T2 addition: the pipe scans the plane unscaled. PIPESRC_A (0x6001c, width-1 << 16 | height-1) equals the plane's
// size (PLANE_SIZE_1_A, height-1 << 16 | width-1) and both pipe scalers (PS_CTRL_1A/2A 0x68180/0x68280) are off.
bool pipeUnscaled(uint32_t planeSize, uint32_t pipeSrc, uint32_t psCtrl1, uint32_t psCtrl2);

// T4: Linux's CDCLK readout (bxt_get_cdclk, intel_cdclk.c:1662-1760) and bxt_sanitize_cdclk (:2221-2268) on Xe2 LPD
// (xe2lpd_cdclk_table, squash, MDCLK from the CDCLK PLL). Kept: readout gives a table entry, its VCO matches the PLL
// and CDCLK_CTL equals what Linux would program (pipe field ignored), so no CDCLK change at takeover.
struct CdclkRegs {
    uint32_t dssm;       // SKL_DSSM 0x51004 (CDCLK PLL reference, 31:29)
    uint32_t pllEnable;  // BXT_DE_PLL_ENABLE 0x46070
    uint32_t ctl;        // CDCLK_CTL 0x46000
    uint32_t squash;     // CDCLK_SQUASH_CTL 0x46008
};
enum class CdclkVerdict : uint8_t { Kept, RefClock, PllOff, Divider, NotInTable, Vco, CtlMismatch };
CdclkVerdict cdclkKept(const CdclkRegs &r, uint32_t *cdclkKHz);
const char *cdclkVerdictName(CdclkVerdict v);

// T5: the VBT as intel_opregion_setup finds it (intel_opregion.c:880-1040) and an eDP child on port A as
// intel_bios_encoder_supports_edp sees it. `opregion` is the 8 KiB at ASLS (PCI 0xfc).
struct VbtSource {
    bool external;       // RVDA/RVDS: the VBT lies outside the 8 KiB (physical = rvda, relative from 2.1)
    uint64_t rvda;       // when external: the physical address Linux maps (rvda + asls from OpRegion 2.1)
    uint32_t offset, size;  // when not external: bytes [offset, offset + size) of the OpRegion
};
enum class VbtVerdict : uint8_t { EdpPortA, OpRegionSignature, NoVbt, VbtSignature, VbtBounds, BdbBounds,
                                  NoGeneralDefinitions, ChildSize, NoEdpPortA };
VbtVerdict opregionVbt(const uint8_t *opregion, uint32_t bytes, uint64_t asls, VbtSource &out);
// Mailbox 4's VBT window (offset 0x400, up to the ASLE ext mailbox when it is in use, else the 8 KiB end).
void opregionMailboxVbt(const uint8_t *opregion, VbtSource &out);
// intel_bios_is_valid_vbt on [vbt, vbt + bytes), then the general definitions block's children: one whose
// dvo_port is HDMI-A or DP-A (port A in every mapping, intel_bios.c:2346-2390) with device_type DP output and
// internal connector (intel_bios_encoder_supports_edp). *version = BDB version.
VbtVerdict vbtEdpPortA(const uint8_t *vbt, uint32_t bytes, uint32_t *version);
const char *vbtVerdictName(VbtVerdict v);

}  // namespace bsxe::takeover
