// SPDX-License-Identifier: MIT
#include "LinearPrefill.hpp"

namespace BigSurfDisplay {
namespace {
uint64_t ceilDiv(uint64_t n,uint64_t d) { return n/d+(n%d!=0); }
}
Status computeLinearPrefill(const InheritedTiming &timing,uint32_t cdclkKHz,
                            const LunarLatencies &latency,uint16_t ddbBlocks,LinearPrefill &out,
                            uint8_t observedWm0Lines) {
    const auto &m=timing.mode;
    auto status=validateMode(m);
    if(status!=Status::Ok) return status;
    if(!cdclkKHz || cdclkKHz>652800 || !timing.frameStartDelay || timing.frameStartDelay>4 ||
       m.height+timing.setContextLatency>=m.vTotal ||
       m.height+timing.setContextLatency>m.vSyncStart) return Status::Invalid;
    LinearPrefill result{};
    status=computeLinearWatermarks(m,latency,ddbBlocks,result.watermarks,timing.planeWidth());
    if(status!=Status::Ok) return status;
    const uint64_t pixelKHz=m.pixelClockHz/1000;
    if(pixelKHz>uint64_t(cdclkKHz)*2) return Status::Unqualified;
    // intel_crtc_vblank_length: the VRR guardband when VRR is enabled.
    result.availableLines=timing.vrr.enabled?timing.vrr.guardband:
        uint16_t(m.vTotal-m.height-timing.setContextLatency);
    // Match upward-rounded 16.16 scanline/adjustment arithmetic. Using the
    // actual held clock is valid only while the caller excludes clock changes.
    const auto fixed=uint64_t(timing.frameStartDelay)*65536+
        ceilDiv(pixelKHz*20*65536,uint64_t(m.hTotal)*1000);
    const auto adjustment=ceilDiv(pixelKHz*65536,uint64_t(cdclkKHz)*2);
    const auto minimum=result.watermarks.levels[0].lines;
    const auto prefillLines=observedWm0Lines>minimum?observedWm0Lines:minimum;
    // skl_prefill: (scaler_1st + wm0) x cdclk adjustment; one pipe scaler is
    // 4 lines with a 1.0 scaler adjustment (skl_scaler_1st_prefill_*).
    const uint64_t scalerLines=timing.scaled?4:0;
    const auto base=fixed+(uint64_t(prefillLines)+scalerLines)*adjustment;
    bool disabled=false;
    for(unsigned level=0;level<6;++level) {
        if(!latency.microseconds[level]) { disabled=true;continue; }
        const auto extra=level?ceilDiv(pixelKHz*latency.microseconds[level]*65536,
                                       uint64_t(m.hTotal)*1000):0;
        const auto needed=ceilDiv(base+extra,65536);
        // Inputs are capped by computeLinearWatermarks (2GHz, 8197us), so
        // this count fits 32 bits even when far beyond the available vblank.
        result.requiredLines[level]=uint32_t(needed);
        if(needed>result.availableLines) disabled=true;
        result.watermarks.levels[level].enabled&=!disabled;
    }
    if(!result.watermarks.levels[0].enabled) return Status::Unqualified;
    if(latency.sagvBlockUs) {
        const auto extra=ceilDiv(pixelKHz*latency.sagvBlockUs*65536,uint64_t(m.hTotal)*1000);
        result.sagvRequiredLines=uint32_t(ceilDiv(base+extra,65536));
        result.watermarks.sagv.enabled&=result.sagvRequiredLines<=result.availableLines;
    }
    out=result;return Status::Ok;
}
}
