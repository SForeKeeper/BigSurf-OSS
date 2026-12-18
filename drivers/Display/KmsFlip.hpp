// SPDX-License-Identifier: MIT
#pragma once
// BigSurfFlipScanout on a KMS head, shared by both framebuffers: the request's version and its forwarding to KmsHead.
#include "KmsHead.hpp"
#include <ScanoutFlip.hpp>

namespace BigSurfDisplay {
// #676 version 2; #841 version 3 appends `present`.
inline bool flipVersionOk(uint32_t version) {
    return version == bsaccel::kFlipVersionNoPresent || version == bsaccel::kFlipVersion;
}
// #841 VRR9: a version-3 request's present request goes to the bridge and its answer back (KmsHead::flip).
inline IOReturn kmsFlip(KmsHead &head, bsaccel::FlipRequest &r, uint32_t format) {
    if (r.version < bsaccel::kFlipVersion) return head.flip(r.pin, r.width, r.height, r.pitch, r.done, r.ctx, format);
    bsaccel::FlipPresent &p = r.present;
    BsxeKmsFlipVrr v{p.requested, p.minLines, p.maxLines, p.limits, 0, 0, p.sequence, 0, 0, 0};
    const IOReturn result = head.flip(r.pin, r.width, r.height, r.pitch, r.done, r.ctx, format, &v);
    p.vrr = v.vrr; p.outcome = v.outcome; p.minFrame = v.minFrame; p.maxFrame = v.maxFrame; p.target = v.target;
    return result;
}
}
