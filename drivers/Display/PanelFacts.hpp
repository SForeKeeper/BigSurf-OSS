// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

// D4b: the panel facts DisplayEarly publishes once in start() and the
// framebuffer reports to macOS (getTimingInfoForDisplayMode, refreshRate,
// hasDDCConnect/getDDCBlock). Pure; shared by both bundles.
namespace BigSurfDisplay {
// "BigSurfPanelTiming": an array of numbers in this order, the transcoder
// timing of the scanned pipe (InheritedTiming::mode) with vTotal replaced by
// the longest frame the timing generator produces (longestFrameLines()).
// SyncFlags: bit 0 = +hsync, bit 1 = +vsync.
enum PanelTimingField : unsigned {
    PixelClockHz, HActive, HTotal, HSyncStart, HSyncEnd, VActive, VTotal, VSyncStart, VSyncEnd, SyncFlags,
    PanelTimingFields
};
struct PanelTiming { uint64_t field[PanelTimingFields]{}; };
inline PanelTiming panelTimingOf(const Mode &m, uint32_t frameLines) {
    PanelTiming t{};
    t.field[PixelClockHz]=m.pixelClockHz;t.field[HActive]=m.width;t.field[HTotal]=m.hTotal;
    t.field[HSyncStart]=m.hSyncStart;t.field[HSyncEnd]=m.hSyncEnd;t.field[VActive]=m.height;
    t.field[VTotal]=frameLines;t.field[VSyncStart]=m.vSyncStart;t.field[VSyncEnd]=m.vSyncEnd;
    t.field[SyncFlags]=(m.hPositive?1U:0U)|(m.vPositive?2U:0U);
    return t;
}
// The ordering IODetailedTimingInformationV2 needs (active < sync start <=
// sync end <= total, 16-bit fields) and a pixel clock.
inline bool panelTimingValid(const PanelTiming &t) {
    const auto *f=t.field;
    return f[PixelClockHz] && f[HActive] && f[VActive] && f[HTotal]<=0xffff && f[VTotal]<=0xffff &&
           f[HActive]<f[HSyncStart] && f[HSyncStart]<=f[HSyncEnd] && f[HSyncEnd]<=f[HTotal] &&
           f[VActive]<f[VSyncStart] && f[VSyncStart]<=f[VSyncEnd] && f[VSyncEnd]<=f[VTotal] && f[SyncFlags]<=3;
}
// Refresh in 16.16 fixed point (IODisplayModeInformation::refreshRate).
inline uint32_t panelRefresh1616(const PanelTiming &t) {
    const uint64_t pixels=t.field[HTotal]*t.field[VTotal];
    return pixels?uint32_t((t.field[PixelClockHz]<<16)/pixels):0;
}
// Frame period in nanoseconds (the vblank timer's period when known).
inline uint64_t panelFrameNs(const PanelTiming &t) {
    return t.field[PixelClockHz]?t.field[HTotal]*t.field[VTotal]*1000000000ULL/t.field[PixelClockHz]:0;
}
constexpr unsigned maxPanelEdidBytes=256;
}
