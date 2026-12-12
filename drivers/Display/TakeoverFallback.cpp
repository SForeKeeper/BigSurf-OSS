// SPDX-License-Identifier: MIT
// Register offsets and the plane update order: Linux intel_display_regs /
// i915_reg.h (TRANS_*, PIPESRC, TRANSCONF), skl_universal_plane_regs.h and
// skl_universal_plane.c (icl_plane_update_noarm/arm, skl_write_plane_wm) at
// c03c1a14507d. Copyright (c) 2006-2016 Intel Corporation. See LICENSE.md.
#include "TakeoverFallback.hpp"

namespace BigSurfDisplay {
namespace {
// Transcoder = pipe for the eDP pipe here; + pipe * 0x1000.
constexpr uint32_t timingOffsets[takeoverTimingWords]={0x60000,0x60004,0x60008,0x6000c,0x60010,0x60014,0x6001c};
// Plane 1, + pipe * 0x1000. Display 20 has HW SAGV watermarks, so six WM
// levels (wm.num_levels = 6) and no PLANE_MIN_BUF_CFG (display 30+).
constexpr uint32_t planeOffsets[takeoverPlaneWords]={
    0x70188,0x7018c,0x70190,0x701a4,0x701cc,                   // STRIDE, POS, SIZE, OFFSET, COLOR_CTL
    0x70240,0x70244,0x70248,0x7024c,0x70250,0x70254,           // PLANE_WM 0..5
    0x70268,0x70258,0x7025c,0x7027c,                           // WM_TRANS, WM_SAGV, WM_SAGV_TRANS, BUF_CFG
    0x70180};                                                  // PLANE_CTL (arm)
constexpr uint32_t planeSurface=0x7019c,transConf=0x70008,transEnable=1U<<31;
}
const char *takeoverStateName(TakeoverState state) {
    switch(state) {
    case TakeoverState::Native:return "native";
    case TakeoverState::Claimed:return "claimed";
    case TakeoverState::Reclaimed:return "reclaimed";
    case TakeoverState::Dark:return "dark";
    }
    return "unknown";
}
const char *reclaimVerdictName(ReclaimVerdict verdict) {
    switch(verdict) {
    case ReclaimVerdict::None:return "none";
    case ReclaimVerdict::Rewritten:return "rewritten";
    case ReclaimVerdict::PipeOff:return "pipe-off";
    case ReclaimVerdict::TimingChanged:return "timing-changed";
    }
    return "unknown";
}
Status TakeoverGate::claim(uint8_t pipe,uint32_t surface) {
    if(state_!=TakeoverState::Native)return Status::Busy;
    if(pipe>3 || !surface || (surface&4095))return Status::Invalid;
    ReclaimAnchor anchor{};anchor.pipe=pipe;anchor.surface=surface;
    const uint32_t step=uint32_t(pipe)*0x1000;
    for(unsigned i=0;i<takeoverTimingWords;++i) {
        const auto status=registers_.read32(timingOffsets[i]+step,anchor.timing[i]);
        if(status!=Status::Ok)return status;
    }
    for(unsigned i=0;i<takeoverPlaneWords;++i) {
        const auto status=registers_.read32(planeOffsets[i]+step,anchor.plane[i]);
        if(status!=Status::Ok)return status;
    }
    anchor_=anchor;state_=TakeoverState::Claimed;return Status::Ok;
}
Status TakeoverGate::reclaim(ReclaimVerdict &verdict) {
    verdict=ReclaimVerdict::None;
    if(state_!=TakeoverState::Claimed)return Status::NotReady;
    // From here the display is not xe's and not ours until this returns: a
    // failed access leaves it dark (the guard and a restart recover, §5.2).
    state_=TakeoverState::Dark;
    const uint32_t step=uint32_t(anchor_.pipe)*0x1000;
    uint32_t conf=0;auto status=registers_.read32(transConf+step,conf);
    if(status!=Status::Ok)return status;
    if(!(conf&transEnable)) {verdict=ReclaimVerdict::PipeOff;return Status::Ok;}
    for(unsigned i=0;i<takeoverTimingWords;++i) {
        uint32_t value=0;status=registers_.read32(timingOffsets[i]+step,value);
        if(status!=Status::Ok)return status;
        if(value!=anchor_.timing[i]) {verdict=ReclaimVerdict::TimingChanged;return Status::Ok;}
    }
    for(unsigned i=0;i<takeoverPlaneWords;++i) {
        status=registers_.write32(planeOffsets[i]+step,anchor_.plane[i]);
        if(status!=Status::Ok)return status;
    }
    status=registers_.write32(planeSurface+step,anchor_.surface);
    if(status!=Status::Ok)return status;
    verdict=ReclaimVerdict::Rewritten;state_=TakeoverState::Reclaimed;return Status::Ok;
}
}
