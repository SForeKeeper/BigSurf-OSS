// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
struct LunarLatencies {
    uint16_t microseconds[6]{};
    uint16_t sagvBlockUs=0;
};
// Read only, under an already-held display power owner. Two identical captures
// are required. Applies LNL's six-level zero-tail, monotonic and WM0=0 +6us rules.
// No older-generation DIMM workaround is applied to LNL. Output is transactional.
Status readLunarLatencies(Registers &,const InheritedPower &,LunarLatencies &);

struct LinearWatermark {
    uint16_t blocks=0,minDdbBlocks=0;
    uint8_t lines=0;
    bool enabled=false;
};
struct LinearWatermarks {
    LinearWatermark levels[6]{};
    LinearWatermark sagv{};
    uint16_t blocksPerLine=0;
    uint32_t lineTimeUs=0;
};
// LNL, one unscaled/unrotated linear XRGB8888 plane covering this complete
// progressive mode. DDB allocation is in 512-byte blocks, not pitch bytes.
// This computes the per-plane requirement; it does not allocate shared DDB,
// prove QGV bandwidth/clock adequacy, authorize SAGV, or qualify vblank prefill.
// A disabled level must be programmed disabled; it is not an ignored failure.
// WM0 must fit or the operation fails without changing out.
// planeWidth: the plane's source width when an inherited pipe scaler
// upscales it (skl_compute_plane_wm_params uses the plane src width with the
// pipe's pixel rate and htotal); 0 means mode.width. Never wider than mode.
Status computeLinearWatermarks(const Mode &,const LunarLatencies &,
                               uint16_t ddbBlocks,LinearWatermarks &out,uint32_t planeWidth=0);
Status encodeLinearWatermark(const LinearWatermark &,uint32_t &out);
}
