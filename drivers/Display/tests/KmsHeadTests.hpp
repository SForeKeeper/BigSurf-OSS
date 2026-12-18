// SPDX-License-Identifier: MIT
// #107 S2 B2: KmsHead behind both framebuffer classes (slot 0
// BigSurfIntelFramebuffer, slots 1-3 BigSurfHeadFramebuffer), against an ops
// double of the KMS bridge (bsxe_kms.h as B0 defines it). Faults are the ones
// the hardware produces: hotplug during a modeset, an EDID read failure, a
// flip superseded by a modeset, unplug and unbind with a flip armed.
// Included by FramebufferTests.cpp (test, CHECK, Surface, FlipDone, flipTo).
#include <algorithm>
#include <cmath>
#include <cstddef>
// The contract header itself, in its own namespace: KmsHead.hpp's mirror must
// have its layout (the header is the single source).
namespace bsxe_h {
#include "../../../kexts/BigSurfXe/glue/include/bsxe_kms.h"
}
#include "../EdrVsdb.hpp"
#include <EdrSdp.hpp>
#include "../../../tools/vrr-probe/TimingRange.h"
// vrr-probe's IOFBTimingRange decoder reads by offset; the offsets are the SDK struct's.
static_assert(offsetof(IODisplayTimingRangeV2, supportedSyncFlags) == kBsRangeSupportedSyncFlags, "sync flags");
static_assert(offsetof(IODisplayTimingRangeV2, minFrameRate) == kBsRangeMinFrameRate, "frame rate");
static_assert(offsetof(IODisplayTimingRangeV2, minVerticalBlankingClocks) == kBsRangeMinVerticalBlanking, "vblank");
static_assert(offsetof(IODisplayTimingRangeV2, supportedDynamicRangeModes) == kBsRangeSupportedDynamicRangeModes, "dr");
static_assert(kIORangeSupportsVRR == kBsRangeSyncVRR && kIORangeSupportsVRR == kBsRangeSupportsVRR, "kIORangeSupportsVRR");
#define BSXE_SAME_SIZE(T) static_assert(sizeof(::T) == sizeof(bsxe_h::T), #T " size")
#define BSXE_SAME_AT(T, f) static_assert(offsetof(::T, f) == offsetof(bsxe_h::T, f), #T "." #f " offset")
// #762: version 7 adds cursor callbacks; older providers retain their supported prefix.
static_assert(kBsxeKmsVersion == BSXE_KMS_VERSION && kBsxeKmsSlots == BSXE_KMS_SLOTS &&
              kBsxeKmsMaxModes == BSXE_KMS_MAX_MODES && kBsxeKmsEdidMax == BSXE_KMS_EDID_MAX, "contract constants");
static_assert(kBsxeKmsSyncHPos == BSXE_KMS_MODE_SYNC_HPOS && kBsxeKmsSyncVPos == BSXE_KMS_MODE_SYNC_VPOS &&
              kBsxeKmsModePreferred == BSXE_KMS_MODE_FLAG_PREFERRED && kBsxeKmsModeCurrent == BSXE_KMS_MODE_FLAG_CURRENT &&
              kBsxeKmsModeDefault == BSXE_KMS_MODE_FLAG_DEFAULT && kBsxeKmsModeJoined == BSXE_KMS_MODE_FLAG_JOINED &&
              kBsxeKmsModeVrr == BSXE_KMS_MODE_VRR && kBsxeKmsVrrCapable == BSXE_KMS_VRR_CAPABLE &&
              bsxeKmsVrrMinHz(30 | 120 << 12) == BSXE_KMS_VRR_MIN_HZ(30 | 120 << 12) &&
              bsxeKmsVrrMaxHz(30 | 120 << 12) == BSXE_KMS_VRR_MAX_HZ(30 | 120 << 12),
              "mode bits");
static_assert(kBsxeKmsBacklightNone == BSXE_KMS_BACKLIGHT_NONE && kBsxeKmsBacklightPwm == BSXE_KMS_BACKLIGHT_PWM &&
              kBsxeKmsBacklightVesaAux == BSXE_KMS_BACKLIGHT_VESA_AUX &&
              kBsxeKmsBacklightIntelAux == BSXE_KMS_BACKLIGHT_INTEL_AUX &&
              kBsxeKmsBacklightOther == BSXE_KMS_BACKLIGHT_OTHER && kBsxeKmsDeadLink == BSXE_KMS_DEAD_LINK, "enums");
BSXE_SAME_SIZE(BsxeKmsMode); BSXE_SAME_AT(BsxeKmsMode, hActive); BSXE_SAME_AT(BsxeKmsMode, vSyncEnd);
BSXE_SAME_AT(BsxeKmsMode, sync); BSXE_SAME_AT(BsxeKmsMode, flags); BSXE_SAME_AT(BsxeKmsMode, refreshMilliHz);
BSXE_SAME_SIZE(BsxeKmsSnapshot); BSXE_SAME_AT(BsxeKmsSnapshot, epoch); BSXE_SAME_AT(BsxeKmsSnapshot, heightMm);
BSXE_SAME_AT(BsxeKmsSnapshot, modes); BSXE_SAME_AT(BsxeKmsSnapshot, edid); BSXE_SAME_AT(BsxeKmsSnapshot, vrr);
BSXE_SAME_SIZE(BsxeKmsFlip); BSXE_SAME_AT(BsxeKmsFlip, width); BSXE_SAME_AT(BsxeKmsFlip, pitch);
BSXE_SAME_AT(BsxeKmsFlip, done); BSXE_SAME_AT(BsxeKmsFlip, ctx);
BSXE_SAME_SIZE(BsxeKmsEvents); BSXE_SAME_AT(BsxeKmsEvents, connect); BSXE_SAME_AT(BsxeKmsEvents, vblank);
BSXE_SAME_SIZE(BsxeKmsPlan); BSXE_SAME_AT(BsxeKmsPlan, lanes); BSXE_SAME_AT(BsxeKmsPlan, pipeBpp);
BSXE_SAME_AT(BsxeKmsPlan, dsc); BSXE_SAME_AT(BsxeKmsPlan, cdclkKHz); BSXE_SAME_AT(BsxeKmsPlan, modeset);
BSXE_SAME_SIZE(BsxeKmsBacklight); BSXE_SAME_AT(BsxeKmsBacklight, max); BSXE_SAME_AT(BsxeKmsBacklight, enabled);
BSXE_SAME_AT(BsxeKmsBacklight, kind);
BSXE_SAME_SIZE(BsxeKmsHeadOps); BSXE_SAME_AT(BsxeKmsHeadOps, setMode); BSXE_SAME_AT(BsxeKmsHeadOps, flip);
BSXE_SAME_AT(BsxeKmsHeadOps, backlight); BSXE_SAME_AT(BsxeKmsHeadOps, check); BSXE_SAME_AT(BsxeKmsHeadOps, backlightInfo);
static_assert(offsetof(BsxeKmsHeadOps, check) == BSXE_KMS_OPS_V1_BYTES, "version-1 ops prefix");
static_assert(offsetof(BsxeKmsHeadOps, sdp) == BSXE_KMS_OPS_V3_BYTES, "version-3 ops prefix");
static_assert(offsetof(BsxeKmsHeadOps, setModeFormat) == BSXE_KMS_OPS_V4_BYTES, "version-4 ops prefix");
static_assert(offsetof(BsxeKmsHeadOps, gamma) == BSXE_KMS_OPS_V5_BYTES, "version-5 ops prefix");
BSXE_SAME_AT(BsxeKmsHeadOps, sdp); BSXE_SAME_AT(BsxeKmsHeadOps, setModeFormat);
BSXE_SAME_SIZE(BsxeKmsCursor); BSXE_SAME_AT(BsxeKmsCursor, memory); BSXE_SAME_AT(BsxeKmsCursor, size);
BSXE_SAME_AT(BsxeKmsCursor, x); BSXE_SAME_AT(BsxeKmsCursor, y); BSXE_SAME_AT(BsxeKmsCursor, visible);
BSXE_SAME_AT(BsxeKmsHeadOps, cursor);
static_assert(offsetof(BsxeKmsHeadOps, cursor) == BSXE_KMS_OPS_V6_BYTES, "version-6 ops prefix");
static_assert(offsetof(BsxeKmsHeadOps, setModeSource) == BSXE_KMS_OPS_V8_BYTES, "version-8 ops prefix");
static_assert(offsetof(BsxeKmsHeadOps, reclaim) == BSXE_KMS_OPS_V9_BYTES, "version-9 ops prefix");
BSXE_SAME_AT(BsxeKmsMode, pipeBpp); BSXE_SAME_AT(BsxeKmsFlip, format);
static_assert(offsetof(BsxeKmsFlip, format) == BSXE_KMS_FLIP_V4_BYTES, "version-4 flip prefix");
// #841 VRR9: version 8's present request, and the framebuffer contract's FlipPresent that carries it from BigSurfAccel
BSXE_SAME_AT(BsxeKmsFlip, vrr); BSXE_SAME_SIZE(BsxeKmsFlipVrr); BSXE_SAME_AT(BsxeKmsFlipVrr, minLines);
BSXE_SAME_AT(BsxeKmsFlipVrr, limits); BSXE_SAME_AT(BsxeKmsFlipVrr, vrr); BSXE_SAME_AT(BsxeKmsFlipVrr, outcome);
BSXE_SAME_AT(BsxeKmsFlipVrr, minFrame); BSXE_SAME_AT(BsxeKmsFlipVrr, target);
static_assert(offsetof(BsxeKmsFlip, vrr) == BSXE_KMS_FLIP_V7_BYTES, "version-7 flip prefix");
static_assert(sizeof(bsaccel::FlipPresent) == sizeof(BsxeKmsFlipVrr) && kBsxeKmsPresentNone == BSXE_KMS_PRESENT_NONE,
              "FlipPresent mirrors BsxeKmsFlipVrr");
static_assert(kBsxeKmsFormatBGRA == BSXE_KMS_FORMAT_BGRA && kBsxeKmsFormatL10R == BSXE_KMS_FORMAT_L10R &&
              kBsxeKmsFormatRGhA == BSXE_KMS_FORMAT_RGHA && kBsxeKmsFormatL10R == bsaccel::kL10R &&
              kBsxeKmsFormatRGhA == bsaccel::kRGhA && kBsxeKmsFormatBGRA == bsaccel::kBGRA, "formats");
BSXE_SAME_SIZE(BsxeKmsBind); BSXE_SAME_AT(BsxeKmsBind, slot); BSXE_SAME_AT(BsxeKmsBind, events);
BSXE_SAME_AT(BsxeKmsBind, memory); BSXE_SAME_AT(BsxeKmsBind, pitch); BSXE_SAME_AT(BsxeKmsBind, ops);
BSXE_SAME_AT(BsxeKmsBind, head); BSXE_SAME_AT(BsxeKmsBind, dead);
static_assert(offsetof(BsxeKmsBind, dead) == BSXE_KMS_BIND_V1_BYTES, "version-1 bind prefix");
BSXE_SAME_AT(BsxeKmsBind, format); BSXE_SAME_AT(BsxeKmsBind, deep);
static_assert(offsetof(BsxeKmsBind, format) == BSXE_KMS_BIND_V4_BYTES, "version-4 bind prefix");
#undef BSXE_SAME_SIZE
#undef BSXE_SAME_AT
namespace {
// Shared 3-pipe pool across slot 0..3 KmsDoubles so multi-head tests exercise real Xe2_LPD pipe contention (#626).
struct PipePool {
    uint32_t capacity = 3;
    uint32_t used[4]{};
    bool canTake(uint32_t slot, uint32_t need) const {
        uint32_t other = 0;
        for (unsigned i = 0; i < 4; ++i) if (i != slot) other += used[i];
        return other + need <= capacity;
    }
};
// BigSurfXe's nub with the bridge: "bsxeKmsBind"/"bsxeKmsUnbind" and the KMS operations.
class KmsDouble final : public IOService {
public:
    IOReturn callPlatformFunction(const char *function, bool, void *p1, void *, void *, void *) override {
        const std::string name = function ? function : "";
        if (name == "bsxeKmsBind") {
            ++bindCalls;
            auto b = static_cast<BsxeKmsBind *>(p1);
            if (!b || b->version < 1 || b->version > maxVersion || b->slot >= 4) return kIOReturnBadArgument;
            if (!supported) return kIOReturnUnsupported;
            if (bound) return kIOReturnBusy;
            bound = true; events = b->events; slot = b->slot; memory = b->memory; pitch = b->pitch;
            version = b->version; dead = b->version >= 2 ? b->dead : nullptr;
            bindFormat = b->version >= 5 ? b->format : 0; deep = b->version >= 5 ? b->deep : 0;
            b->ops = &ops; b->head = this;
            return kIOReturnSuccess;
        }
        if (name == "bsxeKmsUnbind") {
            ++unbinds; mockPowerJournal().push_back("unbind");
            if (duringUnbind) duringUnbind();
            if (deliverAtUnbind) latch(mockMachTime());
            if (pool && slot < 4) pool->used[slot] = 0;
            bound = false; events = BsxeKmsEvents{}; dead = nullptr;
            if (cursorMemory) { cursorMemory->release(); cursorMemory = nullptr; }
            cursorVisible = false;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    // The sink: what the next snapshot returns.
    BsxeKmsSnapshot live{};
    bool supported = true, bound = false, deliverAtUnbind = true;
    uint32_t maxVersion = 6;      // the bridge's newest contract (5: before #604, 4: before #128 X5b-1, 3: before #128 X6e, 2: before #121 B2)
    // #128 X5b-2: version 5's bind format and deep, setModeFormat's calls and format, each flip's format.
    uint32_t bindFormat = 0, deep = 0, shownFormat = 0, flipFormat = 0, lastSetPitch = 0; unsigned setModeFormats = 0;
    uint32_t lastRequest = ~0u; bool vrrOn = false;   // #838: setMode's request word; the bridge's VRR after it
    uint32_t deepBpp[2] = {30, 30};   // #128 X5b-3: a deep head's planned pipe depth of modes 0 and 1
    unsigned sdps = 0; uint8_t sdpPacket[36] = {}; int sdpResult = 0;   // #128 X6e
    bool rateOnly = false;        // version 3: setMode changes only the rate, the plane keeps its surface
    int setModeError = 0;         // Linux's atomic check refusing the commit (nothing changes)
    void *flipPin = nullptr;      // the last accepted flip's pin (null: the head buffer)
    // #841: the last flip's present request (version 8; null otherwise) and the answer the double gives it
    const BsxeKmsFlipVrr *flipVrr = nullptr; BsxeKmsFlipVrr vrrAnswer{};
    int snapshotError = 0;
    BsxeKmsEvents events{};
    uint32_t slot = 0, version = 0; void *memory = nullptr; uint64_t pitch = 0;
    void (*dead)(void *ctx, int32_t reason) = nullptr;
    unsigned checks = 0, infos = 0, backlights = 0; int backlightError = -ENODEV;
    BsxeKmsBacklight panelBacklight{300, 937, 1, kBsxeKmsBacklightPwm};
    unsigned bindCalls = 0, unbinds = 0, snapshots = 0, setModes = 0, disables = 0, flips = 0, powers = 0;
    // #119: the CRTC's active state as the bridge's power op leaves it, and its error.
    bool active = true; int powerError = 0;
    std::vector<uint32_t> enables;
    PipePool *pool = nullptr;
    std::function<void()> duringSetMode, duringVblankEnable, duringUnbind;
    std::function<void(uint32_t)> duringPower;   // inside the commit, before it returns
    bool journalBacklight = true, activeAtLastSet = false;   // a backlight set: journaled; the CRTC then
    std::mutex eventLock;
    struct Armed { bool armed; void (*done)(void *, uint64_t); void *ctx; } armed{};
    int current = -1; uint32_t width = 0, height = 0; void *shown = nullptr;
    uint64_t vblankCount = 0;
    // The latch of the armed commit (or a disable's premature event).
    void latch(uint64_t tick) {
        std::lock_guard<std::mutex> lock(eventLock);
        if (!armed.armed) return;
        const Armed a = armed; armed = Armed{};
        a.done(a.ctx, tick);
    }
    void vblank(uint64_t tick) { if (events.vblank) events.vblank(events.ctx, tick, ++vblankCount); }
    void hotplug() { ++live.epoch; if (events.connect) events.connect(events.ctx, live.epoch); }
    // Link status BAD again after the bridge's one recommit (hotplug work thread).
    void die() { if (dead) dead(events.ctx, BSXE_KMS_DEAD_LINK); }
    static KmsDouble *of(void *head) { return static_cast<KmsDouble *>(head); }
    static int snapshotOp(void *head, BsxeKmsSnapshot *out) {
        auto d = of(head); ++d->snapshots;
        if (d->snapshotError) return d->snapshotError;
        *out = d->live;
        for (unsigned i = 0; i < out->modeCount && i < 2; ++i) out->modes[i].pipeBpp = d->version >= 5 && d->deep ? d->deepBpp[i] : 0;
        for (unsigned i = 0; i < out->modeCount; ++i)
            if (int(i) == d->current) out->modes[i].flags |= kBsxeKmsModeCurrent; else out->modes[i].flags &= ~kBsxeKmsModeCurrent;
        // Version 11, bsxe_kms_op_snapshot: a deep head's 30 bpp modes on a sink that takes HDR10
        for (unsigned i = 0; i < out->modeCount; ++i)
            if (d->version >= 11 && d->deep && d->hdrSink && out->modes[i].pipeBpp >= 30) out->modes[i].flags |= kBsxeKmsModeHdr10Capable;
        return 0;
    }
    bool hdrSink = false, hdrOn = false;   // The sink takes HDR10; the last successful mode set signalled it (#1028)
    static int setModeOp(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch) {
        auto d = of(head); ++d->setModes; d->lastSetPitch = uint32_t(pitch);
        if (d->duringSetMode) d->duringSetMode();
        // #838: bsxe_kms_set_mode's VRR bit (refused -EINVAL unless the snapshot offers VRR; #968: joined modes too)
        d->lastRequest = mode;
        const bool vrr = mode & kBsxeKmsModeVrr, hdr = mode & kBsxeKmsModeHdr10;
        mode &= ~(kBsxeKmsModeVrr | kBsxeKmsModeHdr10);
        if (vrr && !(d->live.vrr & kBsxeKmsVrrCapable)) return -EINVAL;
        // Version 11, bsxe_kms_set_mode: HDR10 only for a mode the snapshot flags
        if (hdr && !(d->version >= 11 && d->deep && d->hdrSink && mode < 2 && d->deepBpp[mode] >= 30)) return -EINVAL;
        if (epoch != d->live.epoch) return -ESTALE;
        if (!d->live.connected || mode >= d->live.modeCount) return -EINVAL;
        if (d->setModeError) return d->setModeError;
        const uint32_t need = (d->live.modes[mode].flags & kBsxeKmsModeJoined) ? 2u : 1u;
        if (d->pool && d->slot < 4 && !d->pool->canTake(d->slot, need)) return -ENOSPC;
        d->latch(mockMachTime());   // a blocking commit waits for the armed flip
        if (d->pool && d->slot < 4) d->pool->used[d->slot] = need;
        d->current = int(mode); d->width = d->live.modes[mode].hActive; d->height = d->live.modes[mode].vActive;
        d->vrrOn = vrr; d->hdrOn = hdr;
        d->sourceWidth = d->sourceHeight = 0;
        if (d->rateOnly && d->version >= 3) return 1;
        d->shown = memory;
        if (d->version < 5) d->shownFormat = kBsxeKmsFormatBGRA;
        return 0;
    }
    // Version 5: setMode with the head buffer's format (bsxe_kms_set_mode: 'BGRA', 'l10r', 'RGhA'; -EINVAL another).
    static int setModeFormatOp(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format) {
        auto d = of(head); ++d->setModeFormats;
        if (format != kBsxeKmsFormatBGRA && format != kBsxeKmsFormatL10R && format != kBsxeKmsFormatRGhA) return -EINVAL;
        const int result = setModeOp(head, epoch, mode, memory, pitch);
        if (result == 0) d->shownFormat = format;
        return result;
    }
    // Version 9 (#1043), bsxe_kms_set_mode through setModeSource: memory has width x height pixels (-EINVAL a zero
    // size), which the bridge's plane scales to the mode; setMode and setModeFormat end it.
    uint32_t sourceWidth = 0, sourceHeight = 0; unsigned setModeSources = 0;
    static int setModeSourceOp(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format,
                               uint32_t width, uint32_t height) {
        auto d = of(head); ++d->setModeSources;
        if (!width || !height) return -EINVAL;
        const int result = setModeFormatOp(head, epoch, mode, memory, pitch, format);
        if (result >= 0) { d->sourceWidth = width; d->sourceHeight = height; }
        return result;
    }
    static int disableOp(void *head) {
        auto d = of(head); ++d->disables; d->latch(mockMachTime()); d->current = -1;
        if (d->pool && d->slot < 4) d->pool->used[d->slot] = 0;
        return 0;
    }
    // Version 10 (#626), bsxe_kms_op_reclaim. want 1 (reclaims): 0 while a pipe is free for the head. With every pipe
    // taken by another head's joined mode (pipesHeld) it answers 1, and from that call the snapshot is a disconnected
    // one: of a new epoch when the hotplug pass had not issued it yet, else the one that pass issued. want 0
    // (unwanted): the bridge stops keeping a pipe for the unlit head; nothing the framebuffer reads changes, 0.
    unsigned reclaims = 0, unwanted = 0; bool pipesHeld = false;
    static int reclaimOp(void *head, uint32_t want) {
        auto d = of(head);
        if (!want) { ++d->unwanted; return 0; }
        ++d->reclaims;
        const bool held = d->pipesHeld || (d->pool && d->slot < 4 && !d->pool->canTake(d->slot, 1));
        if (!held) return 0;
        if (d->live.connected) {
            const uint32_t epoch = d->live.epoch + 1;
            d->live = BsxeKmsSnapshot{}; d->live.version = 1; d->live.epoch = epoch;
        }
        return 1;
    }
    // The bridge's power op: a blocking commit of crtc_state->active, which
    // waits for an armed flip's latch; a failure leaves the CRTC as it was
    // after an off and inactive after a wake (the bridge's G7 rule).
    static int powerOp(void *head, uint32_t on) {
        auto d = of(head); ++d->powers;
        mockPowerJournal().push_back(std::string("power ") + (on ? "1" : "0"));
        d->latch(mockMachTime());
        if (d->duringPower) d->duringPower(on);
        if (d->powerError) { if (on) d->active = false; return d->powerError; }
        d->active = on != 0;
        return 0;
    }
    static int flipOp(void *head, const BsxeKmsFlip *r) {
        auto d = of(head); ++d->flips;
        if (d->current < 0 || !d->active) return -ENODEV;
        if (r->width != d->width || r->height != d->height) return -EINVAL;
        // bsxe_kms_flip_ok: the head buffer is shown only in its own format (version 5)
        if (d->version >= 5 && !r->pin && d->shownFormat && r->format != d->shownFormat) return -EINVAL;
        if (d->version >= 5) d->flipFormat = r->format;
        d->flipPin = r->pin;
        d->flipVrr = d->version >= 8 ? r->vrr : nullptr;
        if (d->version >= 8 && r->vrr) {   // the bridge's out fields
            r->vrr->vrr = d->vrrAnswer.vrr; r->vrr->outcome = d->vrrAnswer.outcome;
            r->vrr->minFrame = d->vrrAnswer.minFrame; r->vrr->maxFrame = d->vrrAnswer.maxFrame; r->vrr->target = d->vrrAnswer.target;
        }
        d->latch(mockMachTime());   // KMS cannot replace an armed commit: this one waits for its latch
        d->armed = Armed{true, r->done, r->ctx};
        return 0;
    }
    static int vblankEnableOp(void *head, uint32_t on) {
        auto d = of(head);
        if (d->duringVblankEnable) d->duringVblankEnable();
        std::lock_guard<std::mutex> lock(d->eventLock);
        d->enables.push_back(on);
        return 0;
    }
    // intel_backlight_set_acpi / the get: -ENODEV without a backlight.
    static int backlightOp(void *head, uint32_t set, uint32_t *level, uint32_t *max) {
        auto d = of(head); ++d->backlights;
        if (d->backlightError) return d->backlightError;
        if (set) {
            d->panelBacklight.level = *level; d->activeAtLastSet = d->active;
            if (d->journalBacklight) mockPowerJournal().push_back("backlight " + std::to_string(*level));
        }
        *level = d->panelBacklight.level; *max = d->panelBacklight.max;
        return 0;
    }
    // drm_atomic_check_only: the plan of a listed mode; nothing is committed.
    static int checkOp(void *head, uint32_t epoch, uint32_t mode, BsxeKmsPlan *out) {
        auto d = of(head); ++d->checks;
        if (epoch != d->live.epoch) return -ESTALE;
        if (!d->live.connected) return -ENODEV;
        if (mode >= d->live.modeCount) return -EINVAL;
        *out = BsxeKmsPlan{270000, 4, 30, 0, 652800, d->current == int(mode) ? 0u : 1u};
        return 0;
    }
    static int backlightInfoOp(void *head, BsxeKmsBacklight *out) {
        auto d = of(head); ++d->infos;
        if (d->backlightError) return d->backlightError;
        *out = d->panelBacklight;
        return 0;
    }
    static int sdpOp(void *head, const uint8_t *packet, uint32_t bytes) {
        auto d = of(head); ++d->sdps;
        if (bytes != 36 || !packet) return -EINVAL;
        std::memcpy(d->sdpPacket, packet, 36);
        return d->sdpResult;
    }
    // #604: the bridge's gamma op (bsxe_kms_op_gamma): it keeps the table and queues the colour commit.
    unsigned gammas = 0; int gammaResult = 0; uint32_t gammaEntries = 99; std::vector<uint16_t> gammaLut;
    static int gammaOp(void *head, const uint16_t *lut, uint32_t entries) {
        auto d = of(head); ++d->gammas; d->gammaEntries = entries;
        if (entries ? entries != 1024 || !lut : lut != nullptr) return -EINVAL;
        d->gammaLut.assign(lut, lut + (entries ? 3 * entries : 0));
        return d->gammaResult;
    }
    unsigned cursors = 0, cursorUploads = 0;
    int cursorError = 0, cursorHideError = 0;
    bool cursorVisible = false;
    int32_t cursorX = 0, cursorY = 0;
    uint32_t cursorSize = 0;
    IOBufferMemoryDescriptor *cursorMemory = nullptr;   // imported descriptor's retained lifetime
    std::vector<uint32_t> cursorPixels;
    static int cursorOp(void *head, const BsxeKmsCursor *request) {
        auto d = of(head); ++d->cursors;
        if (request->visible ? d->cursorError : d->cursorHideError)
            return request->visible ? d->cursorError : d->cursorHideError;
        if (request->memory) {
            if (d->cursorError) return d->cursorError;
            auto *memory = static_cast<IOBufferMemoryDescriptor *>(request->memory);
            if (d->cursorMemory) d->cursorMemory->release();
            d->cursorMemory = memory; memory->retain(); ++d->cursorUploads;
            d->cursorSize = request->size;
            const auto *pixels = static_cast<const uint32_t *>(memory->getBytesNoCopy());
            d->cursorPixels.assign(pixels, pixels + size_t(request->size) * request->size);
        }
        d->cursorX = request->x; d->cursorY = request->y; d->cursorVisible = request->visible != 0;
        return 0;
    }
    static constexpr BsxeKmsHeadOps ops{snapshotOp, setModeOp, disableOp, powerOp, flipOp, vblankEnableOp, backlightOp,
                                        checkOp, backlightInfoOp, sdpOp, setModeFormatOp, gammaOp, cursorOp,
                                        setModeSourceOp, reclaimOp};
};
constexpr BsxeKmsHeadOps KmsDouble::ops;
BsxeKmsMode kmsMode(uint32_t w, uint32_t hs, uint32_t he, uint32_t ht, uint32_t h, uint32_t vs, uint32_t ve, uint32_t vt,
                    uint32_t milliHz, uint32_t sync, uint32_t flags = 0) {
    return BsxeKmsMode{uint64_t(ht) * vt * milliHz / 1000, w, ht, hs, he, h, vt, vs, ve, sync, flags, milliHz, 0};
}
// #969: the ID KmsHead lists for mode i of a snapshot (its twin's with twin), from the production assignment.
IODisplayModeID idIn(const BsxeKmsMode *modes, unsigned count, unsigned i, bool twin = false) {
    IODisplayModeID ids[kBsxeKmsMaxModes]{};
    KmsHead::listIds(modes, count, ids);
    return i < count && i < kBsxeKmsMaxModes ? IODisplayModeID(ids[i] | (twin ? KmsHead::idTwin : 0)) : IODisplayModeID(-1);
}
IODisplayModeID idOf(const KmsDouble &d, unsigned i, bool twin = false) { return idIn(d.live.modes, d.live.modeCount, i, twin); }
// eDP-1 at 120 and 60 Hz (the panel's fixed modes), preferred first.
void panelSink(KmsDouble &d) {
    d.live = BsxeKmsSnapshot{};
    d.live.version = 1; d.live.epoch = 1; d.live.connected = 1; d.live.modeCount = 2;
    d.live.modes[0] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 120000, 1, kBsxeKmsModePreferred);
    d.live.modes[1] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 60000, 1);
    d.live.edidBytes = 128; for (unsigned i = 0; i < 128; ++i) d.live.edid[i] = uint8_t(i * 3);
}
// A DP sink: 5120x2880 60 Hz (CVT-RB2), 2880x1920 60 Hz, a 4-block EDID.
void dpSink(KmsDouble &d) {
    d.live = BsxeKmsSnapshot{};
    d.live.version = 1; d.live.epoch = 1; d.live.connected = 1; d.live.modeCount = 2;
    d.live.modes[0] = kmsMode(5120, 5128, 5160, 5200, 2880, 2883, 2891, 2967, 60000, 1, kBsxeKmsModePreferred);
    d.live.modes[1] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 60000, 1);
    d.live.edidBytes = 512; for (unsigned i = 0; i < 512; ++i) d.live.edid[i] = uint8_t(i * 5 + 1);
    d.live.widthMm = 597; d.live.heightMm = 336;
}
struct ConnectCount { unsigned calls = 0; };
void connectProc(OSObject *, void *ref) { ++static_cast<ConnectCount *>(ref)->calls; }
std::vector<BigSurfHeadFramebuffer *> headsOf(Surface &s) {
    std::vector<BigSurfHeadFramebuffer *> heads;
    for (auto child : s.gfx.children) if (auto h = dynamic_cast<BigSurfHeadFramebuffer *>(child)) heads.push_back(h);
    return heads;
}
OSSymbol &bindSymbol() { static OSSymbol s("BigSurfDisplayBindGpu"); return s; }
OSSymbol &flipSymbol() { static OSSymbol s("BigSurfFlipScanout"); return s; }
// Slot 0 bound to the KMS double.
struct Slot0 {
    Surface s; KmsDouble d; BigSurfIntelFramebuffer fb; ConnectCount connect; void *connectHandle = nullptr;
    explicit Slot0(int backlightError = -ENODEV, int edid = 0, int edrL10r = 0, int gamma = 0, uint32_t maxVersion = 6) {
        withLargeRamBlock(s); withPanel(s);
        if (gamma) mockBootArgs()["bigsurf-gamma"] = gamma; panelSink(d); d.backlightError = backlightError;
        d.maxVersion = maxVersion;
        if (edrL10r) mockBootArgs()["bigsurf-edr-l10r"] = edrL10r;
        // -1 exercises the absent token; existing disabled cases explicitly request 0.
        if (edid >= 0) mockBootArgs()["bigsurf-edid"] = edid;
        d.current = 0; d.width = 2880; d.height = 1920; // the adopted plane
        CHECK(fb.start(&s.gfx));
        CHECK(fb.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &connect, &connectHandle) == 0);
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
    }
    IOReturn flip(bsaccel::FlipRequest &r, bsaccel::FlipGateTicks *ticks = nullptr) {
        return fb.callPlatformFunction(&flipSymbol(), false, &r, ticks, nullptr, nullptr);
    }
    void end() { fb.stop(&s.gfx); fb.free(); }
};
// Slot 1 bound to the double, its mode 1 (2880x1920 60 Hz) set.
struct Slot1 {
    Surface s; KmsDouble d; BigSurfIntelFramebuffer fb; BigSurfHeadFramebuffer *head = nullptr;
    ConnectCount connect; void *connectHandle = nullptr;
    explicit Slot1(bool setMode = true, int edid = 0, int depth10 = 0, uint32_t maxVersion = 6, int edrL10r = 0,
                   int gamma = 0, int vrr = 0, int hdr10 = 0) {
        mockBootArgs()["bigsurf-heads"] = 2;
        if (hdr10) mockBootArgs()["bigsurf-hdr10"] = hdr10;   // #1028
        if (vrr) mockBootArgs()["bigsurf-vrr"] = vrr;   // #843
        if (gamma) mockBootArgs()["bigsurf-gamma"] = gamma; dpSink(d); d.maxVersion = maxVersion;
        if (edrL10r) mockBootArgs()["bigsurf-edr-l10r"] = edrL10r;
        // -1 exercises the absent token; existing disabled cases explicitly request 0.
        if (edid >= 0) mockBootArgs()["bigsurf-edid"] = edid;
        if (depth10) mockBootArgs()["bigsurf-depth10"] = depth10;
        CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); head = heads[0];
        CHECK(head->registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &connect, &connectHandle) == 0);
        CHECK(head->callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound && d.slot == 1);
        if (setMode) CHECK(head->setDisplayMode(idOf(d, 1), 0) == 0);
    }
    IOReturn flip(bsaccel::FlipRequest &r, bsaccel::FlipGateTicks *ticks = nullptr) {
        return head->callPlatformFunction(&flipSymbol(), false, &r, ticks, nullptr, nullptr);
    }
    void end() { fb.stop(&s.gfx); fb.free(); }
};
// #559: what IOFramebuffer::doSetup(true) and WindowServer's map take from a framebuffer's answers. An offline one keeps a
// zero pixel info (IOFramebuffer.cpp:10682-10706); getApertureRangeWithLength refuses an empty aperture or one shorter
// than bytesPerRow * activeHeight of the current mode (:10392-10436), and kIOFBVRAMMemory is getVRAMRange
// (IOFramebufferUserClient.cpp:242-285). The length WindowServer maps, or 0 when "Failed to map VRAM".
uint64_t wsMapLength(IOFramebuffer &fb) {
    uintptr_t online = 0;
    IOPixelInformation pixel{};
    if (fb.getAttributeForConnection(0, kConnectionCheckEnable, &online) == 0 && online) {
        IODisplayModeID mode = 0; IOIndex depth = 0;
        if (fb.getCurrentDisplayMode(&mode, &depth) != 0 || fb.getPixelInformation(mode, depth, kIOFBSystemAperture, &pixel) != 0)
            pixel = IOPixelInformation{};
    }
    IODeviceMemory *aperture = fb.getApertureRange(kIOFBSystemAperture);
    if (!aperture) return 0;
    const uint64_t length = aperture->getLength(); aperture->release();
    IODeviceMemory *vram = fb.getVRAMRange();
    if (!vram) return 0;
    vram->release();
    return length && length >= uint64_t(pixel.bytesPerRow) * pixel.activeHeight ? length : 0;
}
std::vector<IODisplayModeID> modeList(IOFramebuffer &fb) {
    std::vector<IODisplayModeID> ids(fb.getDisplayModeCount());
    CHECK(fb.getDisplayModes(ids.data()) == 0);
    return ids;
}
std::string hex(unsigned v) { char text[16]; snprintf(text, sizeof text, "0x%x", v); return text; }
// #969: the listed ID of mode i of a head whose snapshot the test does not hold (the S2v test head); fixed modes are
// listed first, in snapshot order.
IODisplayModeID listedId(IOFramebuffer &fb, unsigned i, bool twin = false) {
    const auto ids = modeList(fb);
    return i < ids.size() ? IODisplayModeID(ids[i] | (twin ? KmsHead::idTwin : 0)) : IODisplayModeID(-1);
}
uintptr_t attribute(IOFramebuffer &fb, IOSelect which) { uintptr_t v = 99; CHECK(fb.getAttributeForConnection(0, which, &v) == 0); return v; }
// The flip cases of FramebufferTests.cpp, on a KMS-bound framebuffer.
template <class Bound> void flipCases(const char *backend) {
    const std::string tag = std::string("kms.") + backend + ".";
    test(tag + "flip.optional_ticks_bracket_the_work_loop_gate", [] {
        Bound b; FlipDone done; auto request = flipTo(0x8000000, done);
        bsaccel::FlipGateTicks ticks{};
        const uint64_t start = mockMachTime();
        mockBeforeWorkloopAction() = [](void *) { mockMachTime() += 5000; };
        const auto result = b.flip(request, &ticks);
        mockBeforeWorkloopAction() = {};
        CHECK(result == 0 && ticks.enter == start && ticks.acquired == start + 5000);
        CHECK(done.calls == 0);
        b.d.latch(mockMachTime()); CHECK(done.calls == 1);
        b.end();
    });
    // #841 VRR9: a version-3 request's present request reaches a version-8 bridge and its answer comes back; a
    // version-7 bridge and a version-2 request see none, and the answer reads "not on the twin".
    test(tag + "flip.present_request_reaches_a_version8_bridge_and_back", [] {
        Bound b; FlipDone done; auto r = flipTo(0x8000000, done);
        CHECK(r.version == bsaccel::kFlipVersion);
        r.present.requested = 777; r.present.minLines = 3; r.present.maxLines = 4000; r.present.limits = 1;
        r.present.vrr = 9; r.present.outcome = 9; r.present.sequence = 96;
        if (b.d.version >= 8) {
            b.d.vrrAnswer = BsxeKmsFlipVrr{0, 0, 0, 0, 1, 2, 0, 1000, 2000, 777};
            CHECK(b.flip(r) == 0 && b.d.flipVrr && b.d.flipVrr->present == 777 && b.d.flipVrr->minLines == 3 &&
                  b.d.flipVrr->maxLines == 4000 && b.d.flipVrr->limits == 1 && b.d.flipVrr->sequence == 96);
            CHECK(r.present.vrr == 1 && r.present.outcome == 2 && r.present.minFrame == 1000 && r.present.maxFrame == 2000 &&
                  r.present.target == 777);
        } else {
            CHECK(b.flip(r) == 0 && !b.d.flipVrr && r.present.vrr == 0 && r.present.outcome == 0 && r.present.target == 0);
        }
        CHECK(r.present.sequence == 96);
        FlipDone second; auto v2 = flipTo(0x9600000, second); v2.version = bsaccel::kFlipVersionNoPresent;
        CHECK(b.flip(v2) == 0 && !b.d.flipVrr);
        b.d.latch(mockMachTime()); CHECK(done.calls == 1 && second.calls == 1);
        b.end();
    });
    test(tag + "flip.superseded_flip_calls_done_once_when_replaced", [] {
        Bound b; FlipDone first, second; auto x = flipTo(0x8000000, first), y = flipTo(0x9600000, second);
        CHECK(b.flip(x) == 0 && first.calls == 0);
        CHECK(b.flip(y) == 0);
        CHECK(first.calls == 1 && second.calls == 0); // the earlier latch, inside the new request
        b.d.latch(mockMachTime() + 5); CHECK(first.calls == 1 && second.calls == 1 && second.tick == mockMachTime() + 5);
        b.d.latch(mockMachTime() + 6); CHECK(first.calls == 1 && second.calls == 1);
        FlipDone third; auto z = flipTo(0x8000000, third);
        CHECK(b.flip(z) == 0);
        b.end(); CHECK(third.calls == 1); // stop: the unbind completes it once
    });
    test(tag + "flip.mode_switch_completes_a_pending_surface_flip_once", [] {
        Bound b; FlipDone d; auto r = flipTo(0x8000000, d);
        CHECK(b.flip(r) == 0);
        IOFramebuffer &target = b.target();
        bool done = false; b.d.duringSetMode = [&] { done = d.calls == 1; };
        CHECK(target.setDisplayMode(b.otherMode(), 0) == 0);
        CHECK(!done && d.calls == 1); // completed inside the modeset, before it returned
        b.d.latch(mockMachTime()); CHECK(d.calls == 1);
        b.end(); CHECK(d.calls == 1);
    });
    test(tag + "flip.refused_flip_never_calls_done", [] {
        Bound b; FlipDone d; auto r = flipTo(0x8000000, d); r.width = 1920;
        CHECK(b.flip(r) == kIOReturnUnsupported && b.d.flips == 1); // -EINVAL: the caller copies
        b.end(); CHECK(d.calls == 0);
    });
    test(tag + "unbind_with_a_flip_armed_completes_it_once", [] {
        for (bool bridgeDelivers : {true, false}) {
            Bound b; b.d.deliverAtUnbind = bridgeDelivers; FlipDone d; auto r = flipTo(0x8000000, d);
            CHECK(b.flip(r) == 0);
            CHECK(b.target().callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0);
            CHECK(d.calls == 1 && b.d.unbinds == 1 && !b.d.bound);
            b.d.latch(mockMachTime()); CHECK(d.calls == 1);
            b.end(); CHECK(d.calls == 1);
        }
    });
    test(tag + "done_during_vblank_enable_does_not_deadlock", [] {
        Bound b; FlipDone d; auto r = flipTo(0x8000000, d);
        CHECK(b.flip(r) == 0);
        // xe's interrupt thread delivers done under event_lock while this thread,
        // inside a registration, is in vblankEnable waiting for event_lock.
        std::mutex m; std::condition_variable cv; bool holding = false; std::thread irq;
        bool once = false;
        b.d.duringVblankEnable = [&] {
            if (once) return;
            once = true;
            irq = std::thread([&] {
                std::unique_lock<std::mutex> lock(b.d.eventLock);
                { std::lock_guard<std::mutex> g(m); holding = true; } cv.notify_all();
                const auto a = b.d.armed; b.d.armed = KmsDouble::Armed{};
                if (a.armed) a.done(a.ctx, mockMachTime());
            });
            std::unique_lock<std::mutex> g(m); cv.wait(g, [&] { return holding; });
        };
        VBLTest v{}; void *h = nullptr;
        std::atomic<bool> registered{false}; IOReturn rc = kIOReturnError;
        std::thread caller([&] { rc = b.target().registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &v, &h); registered = true; });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!registered && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        if (!registered) { caller.detach(); if (irq.joinable()) irq.detach(); CHECK(!"deadlock: done waited for a framebuffer lock"); }
        caller.join(); irq.join();
        CHECK(rc == 0 && d.calls == 1 && b.d.enables == std::vector<uint32_t>{1});
        b.end();
    });
}
}
// Slot 0's and slot 1's views for flipCases.
struct Slot0Flip : Slot0 { IOFramebuffer &target() { return fb; } IODisplayModeID otherMode() { return idOf(d, 1); } };
struct Slot1Flip : Slot1 { IOFramebuffer &target() { return *head; } IODisplayModeID otherMode() { return idOf(d, 0); } };
// #841: slot 0 on a version-8 bridge (the present request)
struct Slot0Flip8 : Slot0 { Slot0Flip8() : Slot0(-ENODEV, 0, 0, 0, 8) { CHECK(d.version == 8); }
    IOFramebuffer &target() { return fb; } IODisplayModeID otherMode() { return idOf(d, 1); } };

// A KmsHead with its own client, as I8's framebuffer will hold it.
struct DeadClient {
    unsigned connects = 0, deaths = 0; int32_t reason = 0;
    static void connect(void *c) { ++static_cast<DeadClient *>(c)->connects; }
    static void dead(void *c, int32_t r) { auto d = static_cast<DeadClient *>(c); ++d->deaths; d->reason = r; }
    KmsHead::Client client() { KmsHead::Client c{this, &DeadClient::connect, nullptr}; c.dead = &DeadClient::dead; return c; }
};
// A framebuffer-local backend whose ops table has no version-2 ops (the S2v
// test head's).
struct LocalV1 {
    KmsDouble *d;
    static int bind(void *ctx, BsxeKmsBind *b) {
        static const BsxeKmsHeadOps v1{KmsDouble::snapshotOp, KmsDouble::setModeOp, KmsDouble::disableOp,
                                       KmsDouble::powerOp, KmsDouble::flipOp, KmsDouble::vblankEnableOp,
                                       KmsDouble::backlightOp, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                       nullptr};
        b->ops = &v1; b->head = static_cast<LocalV1 *>(ctx)->d; return 0;
    }
    static void unbind(void *, void *) {}
};

static void kmsHeadTests() {
    test("kms.cursor.callbacks_premultiply_pad_and_forward_one_hotspot", [] {
        Slot0 panel(-ENODEV, 0, 0, 0, 7);
        Slot1 external(true, 0, 0, 7);
        auto exercise = [](IOFramebuffer &fb, KmsDouble &d) {
            uintptr_t capable = 0;
            CHECK(fb.getAttribute(kIOHardwareCursorAttribute, &capable) == 0 && capable == 1 && d.version == 7);
            MockCursorImage image;
            const unsigned conversions = mockCursorConversions();
            CHECK(fb.setCursorImage(&image) == 0 && mockCursorConversions() == conversions + 1);
            CHECK(d.cursorUploads == 1 && d.cursorSize == 64 && !d.cursorVisible);
            CHECK(d.cursorMemory && d.cursorMemory->retainCount == 1);   // uploader released its reference
            CHECK(d.cursorPixels[0] == 0xff123456 && d.cursorPixels[1] == 0x80402010);
            CHECK(d.cursorPixels[64] == 0 && d.cursorPixels[65] == 0x01000100);
            CHECK(d.cursorPixels[2] == 0 && d.cursorPixels[63] == 0 && d.cursorPixels.back() == 0);
            // Input is ALREADY hotspot/padding adjusted by IOFramebuffer (hotspot 4,5 here).
            CHECK(fb.setCursorState(-9, -12, true) == 0 && d.cursorX == -9 && d.cursorY == -12 && d.cursorVisible);
            const unsigned allocations = mockBufferAllocations(), converted = mockCursorConversions();
            const unsigned cursors = d.cursors, modes = d.setModes, flips = d.flips, powers = d.powers;
            const unsigned gamma = d.gammas, sdps = d.sdps;
            unsigned gates = 0;
            mockBeforeWorkloopAction() = [&](void *) { ++gates; };
            for (int n = 0; n < 16; ++n) CHECK(fb.setCursorState(n * 1000 - 3000, n * 500 - 2500, true) == 0);
            mockBeforeWorkloopAction() = {};
            CHECK(gates == 16 && d.cursors == cursors + 16 && d.cursorUploads == 1);
            CHECK(mockBufferAllocations() == allocations && mockCursorConversions() == converted);
            CHECK(d.setModes == modes && d.flips == flips && d.powers == powers && d.gammas == gamma && d.sdps == sdps);
            CHECK(fb.setCursorState(-3, 5, false) == 0 && !d.cursorVisible);
            CHECK(fb.setCursorState(-3, 5, true) == 0 && d.cursorVisible);
            auto *old = d.cursorMemory;
            image.pixels[0] = 0x400080ff;
            CHECK(fb.setCursorImage(&image) == 0 && d.cursorMemory != old && d.cursorMemory->retainCount == 1);
            CHECK(d.cursorPixels[0] == 0x40002040 && d.cursorX == -3 && d.cursorY == 5 && d.cursorVisible);
        };
        exercise(panel.fb, panel.d); exercise(*external.head, external.d);
        panel.end(); external.end();
        CHECK(!panel.d.cursorMemory && !external.d.cursorMemory && !panel.d.cursorVisible && !external.d.cursorVisible);
    });
    test("kms.cursor.sizes_are_padded_to_linux_squares", [] {
        Slot1 a(true, 0, 0, 7);
        for (uint32_t dimension : {16u, 64u, 128u, 256u}) {
            MockCursorImage image;
            image.width = dimension; image.height = dimension / 2;
            image.pixels.assign(size_t(image.width) * image.height, 0x80ff8040);
            CHECK(a.head->setCursorImage(&image) == 0);
            const uint32_t square = dimension < 64 ? 64 : dimension;
            CHECK(a.d.cursorSize == square && a.d.cursorPixels[0] == 0x80804020);
            CHECK(a.d.cursorPixels[(image.height - 1) * square + image.width - 1] == 0x80804020);
            CHECK(a.d.cursorPixels[image.height * square] == 0 && a.d.cursorPixels.back() == 0);
        }
        a.end();
    });
    test("kms.cursor.unsupported_image_hides_before_software_fallback", [] {
        Slot1 a(true, 0, 0, 7);
        MockCursorImage image;
        auto show = [&] { CHECK(a.head->setCursorImage(&image) == 0 && a.head->setCursorState(8, 9, true) == 0); };
        show();
        image.supported = false;   // converter refuses an invert encoding, as Intel cannot invert
        CHECK(a.head->setCursorImage(&image) == kIOReturnUnsupported && !a.d.cursorVisible);
        const unsigned converted = mockCursorConversions();
        CHECK(a.head->setCursorState(8, 9, true) == kIOReturnUnsupported);
        CHECK(mockCursorConversions() == converted);   // no implicit re-conversion/retry
        image.supported = true; show();
        image.width = 257;
        CHECK(a.head->setCursorImage(&image) == kIOReturnUnsupported && !a.d.cursorVisible);
        image.width = 2; show();
        mockBufferFailure() = true;
        CHECK(a.head->setCursorImage(&image) == kIOReturnNoMemory && !a.d.cursorVisible);
        mockBufferFailure() = false; show();
        mockBufferFailAfter() = 1;   // scratch succeeds; padded-image allocation fails
        CHECK(a.head->setCursorImage(&image) == kIOReturnNoMemory && !a.d.cursorVisible);
        mockBufferFailAfter() = -1; show();
        auto *retained = a.d.cursorMemory;
        a.d.cursorError = -EIO;
        CHECK(a.head->setCursorImage(&image) == kIOReturnIOError && !a.d.cursorVisible);
        CHECK(a.d.cursorMemory == retained);   // bridge refused image; fallback hides the old one
        a.d.cursorError = 0;
        CHECK(a.head->setCursorState(8, 9, true) == kIOReturnUnsupported);   // image failed: software stays selected
        show(); a.end();
    });
    test("kms.cursor.state_error_keeps_image_for_the_next_real_motion", [] {
        Slot0 a(-ENODEV, 0, 0, 0, 7);
        MockCursorImage image;
        CHECK(a.fb.setCursorImage(&image) == 0 && a.fb.setCursorState(-4, -6, true) == 0);
        auto *retained = a.d.cursorMemory;
        const unsigned uploads = a.d.cursorUploads, allocations = mockBufferAllocations(), converted = mockCursorConversions();
        a.d.cursorError = -EIO;
        CHECK(a.fb.setCursorState(99, 101, true) == kIOReturnIOError && !a.d.cursorVisible);
        CHECK(a.d.cursorX == -4 && a.d.cursorY == -6 && a.d.cursorMemory == retained);
        a.d.cursorError = 0;
        CHECK(a.fb.setCursorState(-2, -3, true) == 0 && a.d.cursorVisible && a.d.cursorX == -2 && a.d.cursorY == -3);
        CHECK(a.d.cursorUploads == uploads && mockBufferAllocations() == allocations && mockCursorConversions() == converted);
        a.d.cursorError = a.d.cursorHideError = -EIO;
        const unsigned before = a.d.cursors;
        CHECK(a.fb.setCursorState(1, 2, true) == kIOReturnIOError && a.d.cursors == before + 2);   // request + one hide, no loop
        a.d.cursorError = a.d.cursorHideError = 0;
        CHECK(a.fb.setCursorState(3, 4, true) == 0);   // later actual callback, not an automatic retry
        a.end();
    });
    test("kms.cursor.offline_capability_and_legacy_software_path", [] {
        Slot1 a(false, 0, 0, 7);
        a.d.live.connected = 0; a.d.active = false; a.d.hotplug();
        uintptr_t capable = 99, online = 99;
        CHECK(a.head->getAttributeForConnection(0, kConnectionChanged, &online) == 0);   // IOGraphics latches hotplug
        CHECK(a.head->getAttributeForConnection(0, kConnectionCheckEnable, &online) == 0 && !online);
        CHECK(a.head->getAttribute(kIOHardwareCursorAttribute, &capable) == 0 && capable == 1);
        MockCursorImage image;
        CHECK(a.head->setCursorImage(&image) == 0 && a.head->setCursorState(-7, 3, true) == 0);
        CHECK(a.d.cursorUploads == 1 && a.d.cursorX == -7);   // bridge owns offline deferral/restore (KMS C suite)
        a.end();
        Slot0 old;
        const unsigned converted = mockCursorConversions();
        CHECK(old.fb.getAttribute(kIOHardwareCursorAttribute, &capable) == 0 && !capable);
        CHECK(old.fb.setCursorImage(&image) == kIOReturnUnsupported && !old.d.cursors && mockCursorConversions() == converted);
        old.end();
        CHECK(old.fb.getAttribute(kIOHardwareCursorAttribute, &capable) == 0 && !capable);
    });
    test("kms.bind_is_contract_version_5_with_dead", [] {
        Slot0 a; CHECK(a.d.version == 5 && a.d.dead && a.d.bindCalls == 6 && a.d.bindFormat == kBsxeKmsFormatBGRA && !a.d.deep);
        Slot1 b(false); CHECK(b.d.version == 5 && b.d.dead && b.d.bindFormat == kBsxeKmsFormatBGRA && !b.d.deep);
        CHECK(a.fb.string("BigSurfKmsHead") == "bound" && b.head->string("BigSurfKmsHead") == "bound");
        // Exhausted DP retrain/fallback marks the head dark without polling the bridge or dropping its mode list (#675).
        const auto connects = b.connect.calls;
        const auto snaps = b.d.snapshots, sets = b.d.setModes;
        b.d.die(); CHECK(b.connect.calls == connects && modeList(*b.head).size() == 2 && b.head->string("BigSurfKmsHead") == "dark");
        CHECK(b.d.snapshots == snaps && b.d.setModes == sets);
        CHECK(b.head->setDisplayMode(idOf(b.d, 1), 0) == 0 && b.head->string("BigSurfKmsHead") == "bound");
        CHECK(b.head->callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0 &&
              !b.head->getProperty("BigSurfKmsHead"));
        a.end(); b.end();
    });
    // #604: without bigsurf-gamma both framebuffers are as before against a version-6 bridge: version 5, no gamma
    // format, the base's refusal of every table and of the accelerator's selector, no post-gamma capability.
    test("kms.gamma.switch_absent_binds_5_and_refuses_tables", [] {
        mockBootArgs().clear(); mockBaseGammaCalls() = 0;
        Slot0 a; Slot1 b(false);
        std::vector<uint16_t> lut(3072, 0x8000);
        bsaccel::GammaRequest request{bsaccel::kGammaRequestVersion, 1024, {}};
        OSSymbol selector(bsaccel::kGammaSelector);
        for (IOFramebuffer *fb : {static_cast<IOFramebuffer *>(&a.fb), static_cast<IOFramebuffer *>(b.head)}) {
            CHECK(!fb->getProperty(kIOFBGammaWidthKey) && !fb->getProperty(kIOFBGammaCountKey));
            CHECK(!fb->getProperty("BigSurfPostGamma") && !fb->getProperty("BigSurfGamma"));
            const unsigned before = mockBaseGammaCalls();
            CHECK(fb->setGammaTable(3, 1024, 16, lut.data(), true) == kIOReturnUnsupported);
            CHECK(fb->setGammaTable(3, 1024, 16, lut.data()) == kIOReturnUnsupported && mockBaseGammaCalls() == before + 2);
            CHECK(fb->callPlatformFunction(&selector, false, &request, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
        }
        CHECK(a.d.version == 5 && b.d.version == 5 && a.d.bindCalls == 6 && b.d.bindCalls == 6);
        CHECK(!a.d.gammas && !b.d.gammas);
        a.end(); b.end();
    });
    // #604: bigsurf-gamma=1 on a head: the published format, version 6, one bridge call per accepted table and none
    // for any other format.
    test("kms.gamma.head_takes_the_published_format_only", [] {
        mockBaseGammaCalls() = 0;
        Slot1 b(false, 0, 0, 6, 0, 1);
        CHECK(b.head->number(kIOFBGammaWidthKey) == 16 && b.head->number(kIOFBGammaCountKey) == 1024);
        CHECK(!b.head->getProperty("BigSurfPostGamma"));   // IOGraphics' route: CoreDisplay's UseIOPGamma is Intel's
        CHECK(b.d.version == 6 && b.d.bindCalls == 6);
        std::vector<uint16_t> lut(3072);
        for (unsigned i = 0; i < 3072; ++i) lut[i] = uint16_t(i * 21);
        CHECK(b.head->setGammaTable(3, 1024, 16, lut.data(), true) == kIOReturnSuccess);
        CHECK(b.d.gammas == 1 && b.d.gammaEntries == 1024 && b.d.gammaLut == lut);
        CHECK(b.head->setGammaTable(3, 1024, 16, lut.data()) == kIOReturnSuccess && b.d.gammas == 2);
        CHECK(b.head->setGammaTable(1, 1024, 16, lut.data(), true) == kIOReturnBadArgument);
        CHECK(b.head->setGammaTable(3, 256, 16, lut.data(), true) == kIOReturnBadArgument);
        CHECK(b.head->setGammaTable(3, 1024, 8, lut.data(), true) == kIOReturnBadArgument);
        CHECK(b.head->setGammaTable(3, 1024, 16, nullptr, true) == kIOReturnBadArgument);
        CHECK(b.d.gammas == 2 && mockBaseGammaCalls() == 0);
        b.d.gammaResult = -EIO;
        CHECK(b.head->setGammaTable(3, 1024, 16, lut.data(), true) != kIOReturnSuccess && b.d.gammas == 3);
        b.end(); mockBootArgs().clear();
    });
    // #604: the panel under bigsurf-gamma=1 publishes the post-gamma capability and takes the accelerator's
    // requests: a table, gamma off (entries 0), and nothing for another version or count.
    test("kms.gamma.panel_takes_the_accelerator_request", [] {
        Slot0 a(-ENODEV, 0, 0, 1);
        CHECK(a.fb.number("BigSurfPostGamma") == 1 && a.fb.number(kIOFBGammaCountKey) == 1024);
        CHECK(a.d.version == 6);
        OSSymbol selector(bsaccel::kGammaSelector);
        auto request = std::make_unique<bsaccel::GammaRequest>();
        request->version = bsaccel::kGammaRequestVersion; request->entries = 1024;
        for (unsigned i = 0; i < 3072; ++i) request->lut[i] = uint16_t(65535 - i);
        auto call = [&] { return a.fb.callPlatformFunction(&selector, false, request.get(), nullptr, nullptr, nullptr); };
        CHECK(call() == kIOReturnSuccess && a.d.gammas == 1 && a.d.gammaLut.size() == 3072 && a.d.gammaLut[3071] == 65535 - 3071);
        request->entries = 0;
        CHECK(call() == kIOReturnSuccess && a.d.gammas == 2 && a.d.gammaEntries == 0 && a.d.gammaLut.empty());
        request->entries = 256;
        CHECK(call() == kIOReturnBadArgument);
        request->entries = 1024; request->version = 2;
        CHECK(call() == kIOReturnBadArgument && a.d.gammas == 2);
        CHECK(a.fb.callPlatformFunction(&selector, false, nullptr, nullptr, nullptr, nullptr) == kIOReturnBadArgument);
        a.end(); mockBootArgs().clear();
    });
    // #604: a table taken before the bind (or before a rebind) reaches the bridge once the bind succeeds; a bridge
    // older than version 6 is told nothing and every table fails as unsupported.
    test("kms.gamma.table_before_bind_is_sent_at_bind", [] {
        KmsDouble d; dpSink(d); DeadClient c; KmsHead kms; kms.allowGamma(true);
        CHECK(kms.init(c.client()));
        BigSurfDisplay::GammaState state;
        std::vector<uint16_t> lut(3072, 0x1234);
        CHECK(BigSurfDisplay::setGammaTable(kms, state, 3, 1024, 16, lut.data()) == kIOReturnNotReady && state.failed == 1);
        CHECK(kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess && d.version == 6);
        state.resend(kms);
        CHECK(d.gammas == 1 && d.gammaLut == lut && state.ok == 1 && state.resent == 1);
        kms.unbind();
        KmsDouble old; dpSink(old); old.maxVersion = 5;
        CHECK(kms.bind(&old, 1, nullptr, 0) == kIOReturnSuccess && old.version == 5 && old.bindCalls == 7);
        state.resend(kms);
        CHECK(!old.gammas && state.resent == 1);
        CHECK(BigSurfDisplay::setGammaTable(kms, state, 3, 1024, 16, lut.data()) == kIOReturnUnsupported && !old.gammas);
        kms.free();
    });
    // #121 B2: a bridge that predates version 3 refuses it as a bad argument;
    // the same request binds as version 2, whose setMode never keeps the plane.
    test("kms.bind_falls_back_to_version_2", [] {
        KmsDouble d; dpSink(d); d.maxVersion = 2; d.rateOnly = true; DeadClient c; KmsHead kms;
        CHECK(kms.init(c.client()) && kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess);
        CHECK(d.bindCalls == 9 && d.version == 2 && kms.version() == 2 && d.dead);
        bool kept = true; int memory = 0;
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0), &memory, 0, &kept) == kIOReturnSuccess && !kept &&
              d.shown == &memory);
        kms.unbind();
        d.supported = false; d.maxVersion = 11; d.bindCalls = 0;   // any other refusal is not retried
        CHECK(kms.bind(&d, 1, nullptr, 0) == kIOReturnUnsupported && d.bindCalls == 1 && !kms.bound());
        kms.free();
    });
    // #121 B2: a rate-only set (result 1) is a success that leaves the plane
    // alone: the mode becomes current, BigSurfPanelTiming and the property
    // BigSurfKmsPlane follow it, and the RAM block is not put on the plane.
    test("kms.rate_only_set_keeps_the_plane", [] {
        Slot0 a; FlipDone d; auto r = flipTo(0x8000000, d);
        CHECK(a.flip(r) == 0);
        a.d.rateOnly = true; void *shown = a.d.shown;
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.current == 1 && a.d.shown == shown);
        CHECK(a.fb.string("BigSurfKmsPlane") == "kept" && d.calls == 1);
        IODisplayModeID current = 0; IOIndex depth = 0;
        CHECK(a.fb.getCurrentDisplayMode(&current, &depth) == 0 && current == idOf(a.d, 1));
        auto list = dynamic_cast<OSArray *>(a.fb.getProperty("BigSurfPanelTiming"));
        CHECK(list && list->getCount() >= 1);
        // #906: the mode readout counts the bridge's list and names the current mode's place in it
        const uint64_t listed = a.fb.getDisplayModeCount();
        CHECK(listed >= 2 && a.fb.number("BigSurfFramebufferModes") == listed && a.fb.number("BigSurfFramebufferCurrentMode") == 2);
        a.d.rateOnly = false;
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.shown == a.s.ram && a.fb.string("BigSurfKmsPlane") == "ram");
        CHECK(a.fb.number("BigSurfFramebufferModes") == listed && a.fb.number("BigSurfFramebufferCurrentMode") == 1);
        a.end();
    });
    test("kms.dead_latches_until_a_set_mode_succeeds", [] {
        KmsDouble d; dpSink(d); DeadClient c; KmsHead kms;
        CHECK(kms.init(c.client()) && kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess && c.connects == 1);
        CHECK(kms.deadReason() == 0);
        d.die(); CHECK(c.deaths == 1 && c.reason == kBsxeKmsDeadLink && kms.deadReason() == kBsxeKmsDeadLink);
        CHECK(c.connects == 1 && kms.online()); // dead is not a hotplug; the mode list stays
        // A refused modeset keeps it dead; a successful one makes it live (the bridge resets it too).
        CHECK(kms.setMode(kms.epoch() + 1, idOf(d, 0), nullptr, 0) == kIOReturnNotReady && kms.deadReason() == kBsxeKmsDeadLink);
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0), nullptr, 0) == kIOReturnSuccess && kms.deadReason() == 0);
        d.die(); CHECK(c.deaths == 2 && kms.deadReason() == kBsxeKmsDeadLink);
        kms.unbind(); CHECK(!d.dead);
        CHECK(kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess && kms.deadReason() == 0); // a new bind starts live
        kms.free();
    });
    test("kms.check_and_backlight_info_forward_to_the_bridge", [] {
        KmsDouble d; panelSink(d); d.current = 0; DeadClient c; KmsHead kms; BsxeKmsPlan plan{}; BsxeKmsBacklight bl{};
        CHECK(kms.init(c.client()));
        CHECK(kms.check(1, idOf(d, 0), plan) == kIOReturnNotReady && kms.backlightInfo(bl) == kIOReturnNotReady && !d.checks);
        CHECK(kms.bind(&d, 0, nullptr, 0) == kIOReturnSuccess);
        const unsigned setModes = d.setModes;
        CHECK(kms.check(kms.epoch(), idOf(d, 1), plan) == kIOReturnSuccess && d.checks == 1);
        CHECK(plan.portClockKHz == 270000 && plan.lanes == 4 && plan.modeset == 1 && d.setModes == setModes && d.current == 0);
        CHECK(kms.check(kms.epoch(), idOf(d, 0), plan) == kIOReturnSuccess && plan.modeset == 0);
        CHECK(kms.check(kms.epoch() + 1, idOf(d, 0), plan) == kIOReturnNotReady); // -ESTALE
        CHECK(kms.check(kms.epoch(), 0x1001, plan) == kIOReturnUnsupported && d.checks == 3); // #969: an old position ID
        CHECK(kms.backlightInfo(bl) == kIOReturnNotReady && d.infos == 1); // -ENODEV: no backlight
        d.backlightError = 0;
        CHECK(kms.backlightInfo(bl) == kIOReturnSuccess && d.infos == 2 && bl.level == 300 && bl.max == 937 &&
              bl.enabled == 1 && bl.kind == kBsxeKmsBacklightPwm);
        kms.unbind();
        // A local backend without the version-2 ops: Unsupported, no call.
        LocalV1 local{&d};
        CHECK(kms.bindLocal(&LocalV1::bind, &LocalV1::unbind, &local, 1, nullptr, 0) == kIOReturnSuccess);
        CHECK(kms.check(kms.epoch(), idOf(d, 0), plan) == kIOReturnUnsupported && kms.backlightInfo(bl) == kIOReturnUnsupported);
        CHECK(d.checks == 3 && d.infos == 2);
        kms.free();
    });
    test("kms.slot0_refused_bridge_keeps_timer_fallback", [] {
        Surface s; withLargeRamBlock(s); KmsDouble d; d.supported = false;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        ConnectCount c; void *h = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &c, &h) == 0);
        CHECK(headsOf(s).size() == 3 && fb.number("BigSurfHeads") == 4);
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
        CHECK(d.bindCalls == 6 && fb.string("BigSurfVBLSource") == "timer");
        CHECK(d.snapshots == 0 && d.setModes == 0 && d.flips == 0 && d.enables.empty());
        CHECK((modeList(fb) == std::vector<IODisplayModeID>{1}) && fb.getProperty("BigSurfPanelTiming") == nullptr);
        CHECK(fb.getProperty("BigSurfKmsHead") == nullptr && d.infos == 0 && d.backlights == 0);
        for (auto child : fb.children) CHECK(!dynamic_cast<BigSurfBacklight *>(child));
        FlipDone done; auto r = flipTo(0x8000000, done);
        CHECK(fb.callPlatformFunction(&flipSymbol(), false, &r, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
        fb.stop(&s.gfx); CHECK(done.calls == 0 && d.unbinds == 0); fb.free();
    });
    test("kms.heads_are_dense_siblings_with_one_dependent_id", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 4;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 3 && fb.number("BigSurfHeads") == 4);
        const auto id = fb.number("IOFBDependentID");
        CHECK(id == s.gfx.getRegistryEntryID() && fb.number("IOFBDependentIndex") == 0);
        for (unsigned i = 0; i < 3; ++i)
            CHECK(heads[i]->number("IOFBDependentIndex") == i + 1 && heads[i]->number("IOFBDependentID") == id &&
                  heads[i]->getProvider() == &s.gfx);
        for (auto h : heads) mockRegistry().push_back(h); // otherFramebuffers ignores the siblings
        CHECK(fb.enableController() == 0);
        mockRegistry().clear();
        // Unbound heads are offline: one offline mode, the one-page offline aperture (#559), not enabled.
        CHECK((modeList(*heads[0]) == std::vector<IODisplayModeID>{KmsHead::offlineMode}));
        IOTimingInformation t{}; CHECK(heads[0]->getTimingInfoForDisplayMode(KmsHead::offlineMode, &t) == 0);
        CHECK(t.appleTimingID == kIOTimingIDApple_0x0_0hz_Offline && attribute(*heads[0], kConnectionCheckEnable) == 0);
        CHECK(wsMapLength(*heads[0]) == 4096 && heads[0]->setDisplayMode(KmsHead::offlineMode, 0) == 0);
        fb.stop(&s.gfx); CHECK(headsOf(s).empty()); fb.free();
        // Five is clamped to the four slots; a refused start ends the list (dense).
        Surface t2; mockBootArgs()["bigsurf-heads"] = 5; BigSurfIntelFramebuffer fb2; CHECK(fb2.start(&t2.gfx));
        CHECK(headsOf(t2).size() == 3); fb2.stop(&t2.gfx); fb2.free();
        Surface t3; mockBootArgs()["bigsurf-heads"] = 3; mockLockFailure() = true;
        BigSurfIntelFramebuffer fb3; const bool started = fb3.start(&t3.gfx); mockLockFailure() = false;
        CHECK(started && headsOf(t3).empty() && fb3.number("BigSurfHeads") == 1); fb3.stop(&t3.gfx); fb3.free();
    });
    test("kms.xe_display_default_is_a_head_per_slot", [] {
        // #559: without bigsurf-heads the xe display gets a head for every bridge slot, each offline until its sink.
        Surface s; withLargeRamBlock(s); withPanel(s);
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == kBsxeKmsSlots - 1 && fb.number("BigSurfHeads") == kBsxeKmsSlots);
        CHECK(fb.number("IOFBDependentID") == s.gfx.getRegistryEntryID());
        for (unsigned i = 0; i < heads.size(); ++i)
            CHECK(heads[i]->number("BigSurfHeadSlot") == i + 1 && attribute(*heads[i], kConnectionCheckEnable) == 0 &&
                  (modeList(*heads[i]) == std::vector<IODisplayModeID>{KmsHead::offlineMode}));
        fb.stop(&s.gfx); fb.free();
        // The override still sets the count: 2 is one external, 1 the panel alone.
        Surface t; withLargeRamBlock(t); withPanel(t); mockBootArgs()["bigsurf-heads"] = 2;
        BigSurfIntelFramebuffer fb2; CHECK(fb2.start(&t.gfx));
        CHECK(headsOf(t).size() == 1 && fb2.number("BigSurfHeads") == 2); fb2.stop(&t.gfx); fb2.free();
        Surface u; withLargeRamBlock(u); withPanel(u); mockBootArgs()["bigsurf-heads"] = 1;
        BigSurfIntelFramebuffer fb3; CHECK(fb3.start(&u.gfx));
        CHECK(headsOf(u).empty() && fb3.number("IOFBDependentID") == ~0ULL); fb3.stop(&u.gfx); fb3.free();
    });
    test("kms.559_an_empty_head_opens_offline_and_takes_its_sink_later", [] {
        // A head with no sink at login answers WindowServer's open and map with the one-page offline aperture (so it
        // can send kIOFBWSStartAttribute and the controller's fWsWait clears), reports its connection disabled and
        // takes no pipe; the sink's arrival raises one connect change and the mode set gives the head buffer.
        Surface s; KmsDouble d; d.live = BsxeKmsSnapshot{}; d.live.version = 1; d.live.epoch = 1;   // no sink
        mockBootArgs()["bigsurf-heads"] = 2;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); BigSurfHeadFramebuffer &head = *heads[0];
        ConnectCount connect; void *handle = nullptr;
        CHECK(head.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &connect, &handle) == 0);
        CHECK(head.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
        CHECK(attribute(head, kConnectionCheckEnable) == 0 && attribute(head, kConnectionEnable) == 0);
        CHECK((modeList(head) == std::vector<IODisplayModeID>{KmsHead::offlineMode}));
        IODisplayModeID mode = 0; IOIndex depth = 0;
        CHECK(head.getCurrentDisplayMode(&mode, &depth) == 0 && mode == KmsHead::offlineMode);
        IODisplayModeInformation info{}; CHECK(head.getInformationForDisplayMode(KmsHead::offlineMode, &info) == 0);
        IOPixelInformation pixel{};
        CHECK(head.getPixelInformation(KmsHead::offlineMode, 0, kIOFBSystemAperture, &pixel) == 0 && pixel.activeWidth == 0);
        CHECK(wsMapLength(head) == 4096);
        CHECK(head.setDisplayMode(KmsHead::offlineMode, 0) == 0 && d.setModes == 0 && d.current == -1 && wsMapLength(head) == 4096);
        CHECK(connect.calls == 1 && head.string("BigSurfConnectRaises") == "handed 1 dropped 0");   // the bind's
        // The sink arrives: one connect change; online from the latch; the mode set takes the pipe and the aperture.
        dpSink(d); d.live.epoch = 2; d.hotplug();
        CHECK(connect.calls == 2 && head.string("BigSurfConnectRaises") == "handed 2 dropped 0");
        attribute(head, kConnectionChanged);
        CHECK(attribute(head, kConnectionCheckEnable) == 1 && modeList(head).size() == 2 && d.setModes == 0);
        CHECK(!head.getApertureRange(kIOFBSystemAperture));   // online before its mode set: not the placeholder
        CHECK(head.setDisplayMode(idOf(d, 0), 0) == 0 && d.setModes == 1 && d.current == 0);
        CHECK(wsMapLength(head) >= uint64_t(5120) * 4 * 2880);
        // Unplugged again: offline, the mode set to offline drops the head buffer and the placeholder is back.
        d.live.connected = 0; d.live.modeCount = 0; d.hotplug(); attribute(head, kConnectionChanged);
        CHECK(connect.calls == 3 && attribute(head, kConnectionCheckEnable) == 0);
        const unsigned disables = d.disables;
        CHECK(head.setDisplayMode(KmsHead::offlineMode, 0) == 0 && d.disables == disables + 1 && wsMapLength(head) == 4096);
        fb.stop(&s.gfx); fb.free();
    });
    test("kms.595_a_raise_before_open_is_handed_at_registration", [] {
        // The bind raises before IOFramebuffer::open registers its connect proc; WindowServer reads the XDR's preset
        // container only at a connect change, so the dropped raise is handed when the proc arrives, once. A raise while
        // the proc is disabled is handed when it is enabled again.
        Surface s; KmsDouble d; dpSink(d);
        mockBootArgs()["bigsurf-heads"] = 2;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); BigSurfHeadFramebuffer &head = *heads[0];
        CHECK(head.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
        CHECK(head.string("BigSurfConnectRaises") == "handed 0 dropped 1");
        ConnectCount connect; void *handle = nullptr;
        CHECK(head.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &connect, &handle) == 0);
        CHECK(connect.calls == 1 && head.string("BigSurfConnectRaises") == "handed 1 dropped 1");
        CHECK(head.setInterruptState(handle, 1) == 0 && connect.calls == 1);   // nothing pending: nothing handed
        CHECK(head.setInterruptState(handle, 0) == 0);
        d.live.epoch = 2; d.hotplug(); d.live.epoch = 3; d.hotplug();
        CHECK(connect.calls == 1 && head.string("BigSurfConnectRaises") == "handed 1 dropped 3");
        CHECK(head.setInterruptState(handle, 1) == 0 && connect.calls == 2);   // one change for both
        CHECK(head.string("BigSurfConnectRaises") == "handed 2 dropped 3");
        d.live.epoch = 4; d.hotplug();
        CHECK(connect.calls == 3 && head.string("BigSurfConnectRaises") == "handed 3 dropped 3");
        fb.stop(&s.gfx); fb.free();
    });
    test("kms.479_an_offline_head_answers_the_hardware_cursor_attribute", [] {
        // IOFramebuffer::open of an offline framebuffer returns this attribute's result (IOFramebuffer.cpp:9277).
        Surface s;
        mockBootArgs()["bigsurf-heads"] = 2;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1);
        uintptr_t v = 1;
        CHECK(heads[0]->getAttribute(kIOHardwareCursorAttribute, &v) == kIOReturnSuccess && v == 0);
        fb.stop(&s.gfx); fb.free();
    });
    // #595 run K: IOFramebuffer hands WindowServer only connectFlags' Valid/Safe/Default bits (IOFramebuffer.cpp:
    // 11478-11485); without connectFlags every mode was Valid|Safe and CoreDisplay made the XDR's 69 Hz mode Default,
    // which the connect change then set. The head brought up at the joined 5K120 mode answers it as Default and
    // startup; with the joined mode withheld (a second display takes the pipes) the best remaining preferred mode.
    test("kms.595_connect_flags_carry_the_startup_mode_as_default", [] {
        Slot1 b(false);
        auto xdr = [&](bool joined, uint32_t epoch) {
            unsigned n = 0;
            if (joined) b.d.live.modes[n++] = kmsMode(5120, 5128, 5160, 5200, 2880, 3035, 3043, 3049, 120042, 1, kBsxeKmsModePreferred);
            b.d.live.modes[n++] = kmsMode(5120, 5128, 5160, 5200, 2880, 2948, 2956, 2962, 60000, 1, kBsxeKmsModePreferred);
            b.d.live.modes[n++] = kmsMode(2560, 2568, 2600, 2640, 1440, 1511, 1519, 1525, 120042, 1, kBsxeKmsModePreferred);
            b.d.live.modes[n++] = kmsMode(5120, 5128, 5160, 5200, 2880, 2961, 2969, 2975, 69000, 1);   // #627, one pipe
            b.d.live.modeCount = n; b.d.live.epoch = epoch; b.d.hotplug(); attribute(*b.head, kConnectionChanged);
        };
        auto flagsOf = [&](IODisplayModeID mode) { IOOptionBits f = 0; CHECK(b.head->connectFlags(0, mode, &f) == 0); return f; };
        const IOOptionBits safe = kDisplayModeValidFlag | kDisplayModeSafeFlag;
        IODisplayModeID mode = 0; IOIndex depth = 1; IODisplayModeInformation info{};
        xdr(true, 2);
        CHECK(b.head->setDisplayMode(idOf(b.d, 0), 0) == 0 && b.d.current == 0);
        CHECK(flagsOf(idOf(b.d, 0)) == (safe | kDisplayModeDefaultFlag));
        for (unsigned i = 1; i < 4; ++i) CHECK(flagsOf(idOf(b.d, i)) == safe);
        CHECK(flagsOf(KmsHead::currentAlias) == (safe | kDisplayModeDefaultFlag));
        CHECK(b.head->getStartupDisplayMode(&mode, &depth) == 0 && mode == idOf(b.d, 0) && depth == 0);
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 0), &info) == 0 && (info.flags & kDisplayModeDefaultFlag));
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 3), &info) == 0 && !(info.flags & kDisplayModeDefaultFlag));
        // The same list again (a connect change at login) keeps the answer.
        xdr(true, 3);
        CHECK(flagsOf(idOf(b.d, 0)) == (safe | kDisplayModeDefaultFlag) && flagsOf(idOf(b.d, 3)) == safe);
        // A second display took the joined mode's pipes: 5K60 is listed first and is Default; 69 Hz stays not Default.
        xdr(false, 4);
        CHECK(flagsOf(idOf(b.d, 0)) == (safe | kDisplayModeDefaultFlag));
        CHECK(flagsOf(idOf(b.d, 1)) == safe && flagsOf(idOf(b.d, 2)) == safe);
        CHECK(b.head->getStartupDisplayMode(&mode, &depth) == 0 && mode == idOf(b.d, 0));
        // Not listed: IODisplay's own Valid|Safe answer (IODisplay.cpp:933-936).
        IOOptionBits f = 0;
        const BsxeKmsMode joined = kmsMode(5120, 5128, 5160, 5200, 2880, 3035, 3043, 3049, 120042, 1, kBsxeKmsModePreferred);
        CHECK(b.head->connectFlags(0, KmsHead::stableId(joined, false), &f) == kIOReturnUnsupported);   // #969: withheld
        CHECK(b.head->connectFlags(0, KmsHead::offlineMode, &f) == kIOReturnUnsupported);
        CHECK(b.head->connectFlags(0, idOf(b.d, 0), nullptr) == kIOReturnBadArgument);
        b.end();
    });
    test("kms.connect_proc_called_once_per_epoch", [] {
        Slot1 b(false);
        CHECK(b.connect.calls == 1); // the bind changes the mode list
        b.d.hotplug(); CHECK(b.connect.calls == 2);
        b.d.events.connect(b.d.events.ctx, b.d.live.epoch); CHECK(b.connect.calls == 2); // same epoch again
        b.d.hotplug(); CHECK(b.connect.calls == 3);
        CHECK(b.d.snapshots == 1); // events take no snapshot; the bind latched once
        b.end();
    });
    test("kms.check_enable_follows_the_latched_snapshot", [] {
        Slot1 b(false);
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 1 && attribute(*b.head, kConnectionEnable) == 1);
        CHECK((modeList(*b.head) == std::vector<IODisplayModeID>{idOf(b.d, 0), idOf(b.d, 1)}));
        IOTimingInformation t{}; CHECK(b.head->getTimingInfoForDisplayMode(KmsHead::offlineMode, &t) == kIOReturnBadArgument);
        b.d.live.connected = 0; b.d.live.modeCount = 0; b.d.hotplug(); // unplug
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 1);         // not latched yet
        CHECK(attribute(*b.head, kConnectionChanged) == 99 && b.d.snapshots == 2);
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 0);
        CHECK((modeList(*b.head) == std::vector<IODisplayModeID>{KmsHead::offlineMode}));
        CHECK(b.head->getTimingInfoForDisplayMode(KmsHead::offlineMode, &t) == 0 && t.appleTimingID == kIOTimingIDApple_0x0_0hz_Offline);
        dpSink(b.d); b.d.live.epoch = 3; b.d.hotplug(); attribute(*b.head, kConnectionChanged); // replug
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 1 && modeList(*b.head).size() == 2);
        b.end();
    });
    test("kms.hotplug_during_modeset_refuses_the_stale_epoch", [] {
        Slot1 b(false);
        bool once = false;
        b.d.duringSetMode = [&] { if (once) return; once = true; b.d.live.connected = 0; b.d.hotplug(); };
        CHECK(b.head->setDisplayMode(idOf(b.d, 1), 0) == kIOReturnNotReady); // -ESTALE
        CHECK(b.connect.calls == 2 && b.d.current == -1 && !b.head->getApertureRange(kIOFBSystemAperture));
        CHECK(b.head->getProperty("BigSurfPanelTiming") == nullptr);
        attribute(*b.head, kConnectionChanged);
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 0 && b.head->setDisplayMode(KmsHead::offlineMode, 0) == 0);
        CHECK(b.d.disables == 1);
        // #570: an ID of a superseded epoch, not yet latched, whose index lists another timing now: refused too.
        dpSink(b.d); b.d.live.epoch = 5; b.d.hotplug(); attribute(*b.head, kConnectionChanged);
        const IODisplayModeID latched5k = idOf(b.d, 0);
        b.d.live.modes[0] = kmsMode(3840, 3888, 3920, 4000, 2160, 2163, 2168, 2222, 60000, 1, kBsxeKmsModePreferred);
        b.d.hotplug();
        CHECK(b.head->setDisplayMode(latched5k, 0) == kIOReturnNotReady && b.d.current == -1);
        CHECK(b.head->getProperty("BigSurfStaleModeSets") == nullptr);
        b.end();
    });
    test("kms.570_a_mode_set_of_an_older_epoch_with_the_same_timing_lights_the_head", [] {
        // Run N: the second 5K monitor's snapshot moved six epochs at boot with the same mode list while the XDR
        // settled; WindowServer's one setMode carried the latched epoch and was refused, so the head stayed dark.
        // Linux commits the mode it is handed; the same timing at that index in the newest snapshot is lit, with
        // one connect change for the newer epochs, and the other head is not touched.
        Surface s; KmsDouble xdr, second; dpSink(xdr); dpSink(second);
        mockBootArgs()["bigsurf-heads"] = 3;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 2);
        BigSurfHeadFramebuffer &a = *heads[0], &b = *heads[1];
        ConnectCount ca, cb; void *ha = nullptr, *hb = nullptr;
        CHECK(a.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &ca, &ha) == 0);
        CHECK(b.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &cb, &hb) == 0);
        CHECK(a.callPlatformFunction(&bindSymbol(), false, &xdr, nullptr, nullptr, nullptr) == 0 && xdr.bound);
        CHECK(b.callPlatformFunction(&bindSymbol(), false, &second, nullptr, nullptr, nullptr) == 0 && second.bound);
        CHECK(a.setDisplayMode(idOf(xdr, 0), 0) == 0 && xdr.current == 0);   // the XDR at 5K60
        const unsigned xdrSets = xdr.setModes, xdrSnapshots = xdr.snapshots;
        attribute(b, kConnectionChanged);                       // WindowServer latches the second head's epoch 1
        CHECK(b.setInterruptState(hb, 0) == 0);                 // IOFramebuffer works on that connect change
        const unsigned handed = cb.calls;
        for (int i = 0; i < 5; ++i) second.hotplug();           // epochs 2..6, the same modes
        CHECK(second.live.epoch == 6 && cb.calls == handed);
        CHECK(b.setDisplayMode(idOf(second, 0), 0) == 0);    // the latched epoch's preferred 5K60
        CHECK(second.current == 0 && second.width == 5120 && second.height == 2880);
        CHECK(b.string("BigSurfStaleModeSets") == "taken 1 epoch 1");
        IODisplayModeID mode = 0; IOIndex depth = 0;
        CHECK(b.getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(second, 0));
        CHECK(b.setInterruptState(hb, 1) == 0 && cb.calls == handed + 1);   // one connect change for the newer epochs
        attribute(b, kConnectionChanged);
        CHECK(attribute(b, kConnectionCheckEnable) == 1);
        CHECK(b.getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(second, 0));   // still lit, same mode
        CHECK(xdr.setModes == xdrSets && xdr.snapshots == xdrSnapshots && xdr.current == 0 && xdr.disables == 0);
        fb.stop(&s.gfx); fb.free();
    });
    test("kms.edid_four_blocks_and_a_failed_read", [] {
        Slot1 b(false, 1);
        CHECK(b.head->hasDDCConnect(0) && b.head->getAttributeForConnection(0, kConnectionSupportsHLDDCSense, nullptr) == 0);
        uintptr_t v = 0; CHECK(b.head->getAttributeForConnection(0, kConnectionSupportsHLDDCSense, &v) == 0);
        for (UInt32 block = 1; block <= 4; ++block) {
            UInt8 data[128]; IOByteCount n = sizeof(data);
            CHECK(b.head->getDDCBlock(0, block, kIODDCBlockTypeEDID, 0, data, &n) == 0 && n == 128);
            CHECK(!memcmp(data, b.d.live.edid + (block - 1) * 128, 128));
        }
        UInt8 data[128]; IOByteCount n = sizeof(data);
        CHECK(b.head->getDDCBlock(0, 5, kIODDCBlockTypeEDID, 0, data, &n) == kIOReturnBadArgument);
        // EDID read failure: Linux lists fallback modes for the connected sink.
        b.d.live.edidBytes = 0; b.d.live.modeCount = 1;
        b.d.live.modes[0] = kmsMode(1024, 1048, 1184, 1344, 768, 771, 777, 806, 60004, 0, kBsxeKmsModePreferred);
        b.d.hotplug(); attribute(*b.head, kConnectionChanged);
        CHECK(attribute(*b.head, kConnectionCheckEnable) == 1 && !b.head->hasDDCConnect(0));
        CHECK(b.head->getAttributeForConnection(0, kConnectionSupportsHLDDCSense, &v) == kIOReturnUnsupported);
        CHECK(b.head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, data, &n) == kIOReturnNotReady);
        CHECK(b.head->setDisplayMode(idOf(b.d, 0), 0) == 0);
        dpSink(b.d); b.d.live.epoch = 9; b.d.hotplug(); attribute(*b.head, kConnectionChanged); // a later good read
        CHECK(b.head->hasDDCConnect(0) && b.head->getDDCBlock(0, 4, kIODDCBlockTypeEDID, 0, data, &n) == 0);
        b.end();
    });
    // #120 A1: the mode the bridge's claim lit is Default and the startup mode, so WindowServer's set at login is
    // the mode already running; Native stays with the preferred mode. Without the bit the preferred mode is both.
    test("kms.default_and_startup_follow_the_claimed_mode", [] {
        Slot0 a;
        IODisplayModeInformation info{}; IODisplayModeID mode = 0; IOIndex depth = 1;
        a.d.live.modes[0] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 60000, 1, kBsxeKmsModePreferred);
        a.d.live.modes[1] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 120000, 1, kBsxeKmsModeDefault);
        a.d.current = 1; a.d.live.epoch = 2; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && info.refreshRate == (120U << 16) &&
              (info.flags & kDisplayModeDefaultFlag) && !(info.flags & kDisplayModeNativeFlag) &&
              (info.flags & kDisplayModeValidForHiResFlag));
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 && (info.flags & kDisplayModeNativeFlag) &&
              !(info.flags & kDisplayModeDefaultFlag));
        CHECK(a.fb.getStartupDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 1));
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 1));
        a.d.live.modes[1].flags = 0; a.d.live.epoch = 3; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 &&
              (info.flags & kDisplayModeDefaultFlag) && (info.flags & kDisplayModeNativeFlag));
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && !(info.flags & kDisplayModeDefaultFlag));
        CHECK(a.fb.getStartupDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 0));
        a.end();
    });
    // #529: WindowServer's startup mode (setStartupDisplayMode after a permanent set) reaches NVRAM from copyLoop_'s
    // thread. After a 60 Hz claim (bigsurf-xe-display-hz=60) the next bind sets it, a rate-only change, before the
    // bind's connect, and it is Default and the startup mode. Values NVRAM can hold: none, a short one, another size,
    // a rate the sink does not list, the rate already running.
    test("kms.529_stored_startup_mode_is_set_at_the_bind_before_its_connect", [] {
        IORegistryEntry options; mockOptions() = &options;
        auto store = [&](const void *bytes, unsigned n) {
            auto data = new OSData(bytes, n); options.setProperty("bigsurf-xe-display-startup", data); data->release();
        };
        struct Claim60 {
            Surface s; KmsDouble d; BigSurfIntelFramebuffer fb; ConnectCount connect; void *handle = nullptr;
            unsigned connectsAtSet = ~0u, connectsBefore = 0;
            explicit Claim60(int claimed = 1) {
                withLargeRamBlock(s); withPanel(s); panelSink(d); d.rateOnly = true;
                d.current = claimed; d.width = 2880; d.height = 1920;
                d.live.modes[claimed].flags |= kBsxeKmsModeDefault;   // the bridge flags the claim's mode
                d.duringSetMode = [this] { connectsAtSet = connect.calls; };
                CHECK(fb.start(&s.gfx));
                CHECK(fb.registerForInterruptType(kIOFBConnectInterruptType, connectProc, nullptr, &connect, &handle) == 0);
                connectsBefore = connect.calls;
                CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
            }
            IODisplayModeID current() { IODisplayModeID m = 0; IOIndex depth = 0; fb.getCurrentDisplayMode(&m, &depth); return m; }
            IODisplayModeID startup() { IODisplayModeID m = 0; IOIndex depth = 0; fb.getStartupDisplayMode(&m, &depth); return m; }
            void end() { fb.stop(&s.gfx); fb.free(); }
        };
        const uint32_t hz120[3] = {2880, 1920, 120U << 16}, other[3] = {1440, 960, 120U << 16}, hz90[3] = {2880, 1920, 90U << 16};
        {
            Claim60 a;   // nothing stored: the claim's 60 Hz stays, Default and startup as before
            CHECK(a.d.setModes == 0 && a.current() == idOf(a.d, 1) && a.startup() == idOf(a.d, 1));
            CHECK(a.fb.string("BigSurfKmsStartup") == "none");
            a.end();
        }
        const std::pair<const void *, unsigned> kept[] = {{hz120, 8}, {other, 12}, {hz90, 12}};
        const char *const lines[] = {"none", "1440x960@120.000 other-size", "2880x1920@90.000 not-listed"};
        for (unsigned i = 0; i < 3; ++i) {
            store(kept[i].first, kept[i].second);
            Claim60 a;
            CHECK(a.d.setModes == 0 && a.current() == idOf(a.d, 1) && a.fb.string("BigSurfKmsStartup") == lines[i]);
            a.end();
        }
        store(hz120, sizeof hz120);
        {
            Claim60 a(0);   // the claim lit 120 Hz already
            CHECK(a.d.setModes == 0 && a.fb.string("BigSurfKmsStartup") == "2880x1920@120.000 running");
            a.end();
        }
        Claim60 a;
        // Budget: one set, before the bind's one connect; then the stored mode is current, Default and startup.
        CHECK(a.d.setModes == 1 && a.connectsAtSet == a.connectsBefore && a.connect.calls > a.connectsBefore && a.d.current == 0);
        CHECK(a.current() == idOf(a.d, 0) && a.startup() == idOf(a.d, 0));
        IODisplayModeInformation info{};
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 && (info.flags & kDisplayModeDefaultFlag));
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && !(info.flags & kDisplayModeDefaultFlag));
        CHECK(a.fb.string("BigSurfKmsStartup") == "2880x1920@120.000 set rc 0x0" && a.fb.string("BigSurfKmsPlane") == "kept");
        // WindowServer stores the same mode again: no write. Another rate: written from copyLoop_'s thread only.
        auto before = mockLastTimer();
        CHECK(a.fb.setStartupDisplayMode(idOf(a.d, 0), 0) == 0 && mockLastTimer() == before);
        CHECK(a.fb.setStartupDisplayMode(idOf(a.d, 1), 1) == kIOReturnUnsupported);
        CHECK(a.fb.setStartupDisplayMode(idOf(a.d, 1), 0) == 0);
        auto stored = [&] {
            auto data = dynamic_cast<OSData *>(options.getProperty("bigsurf-xe-display-startup"));
            uint32_t v[3] = {}; if (data && data->getLength() == sizeof v) memcpy(v, data->getBytesNoCopy(), sizeof v);
            return v[2];
        };
        CHECK(stored() == (120U << 16));
        auto timer = mockLastTimer(); CHECK(timer && timer->pending);
        mockTimerBegin(timer); mockTimerFire(timer);
        CHECK(stored() == (60U << 16) && a.fb.string("BigSurfKmsStartup") == "2880x1920@60.000 saved");
        a.end(); CHECK(!mockLastTimer());
        mockOptions() = nullptr;
    });
    // #572: IOFramebuffer delivers kIOFBNotifyClamshellChange (IOFramebuffer.cpp:7013-7027). Its own clamshell offline
    // skips this panel (fBuiltInPanel needs an IOBacklightDisplay, :8146, :9505), so the panel applies the rule: lid
    // closed with an external head connected reports kConnectionCheckEnable 0 and raises a connect change; IOFramebuffer
    // then sets the mode whose timing is kIOTimingIDApple_0x0_0hz_Offline (:7790-7832, :7722-7741). A head's connect
    // change is processed on every framebuffer of the controller, so the panel's answer follows the external. Faults the
    // hardware gives: the lid closing during a panel modeset, the lid closing with no external, the external leaving
    // and returning while closed, a hotplug latch after the lid opens.
    test("kms.572_closed_lid_lists_the_offline_mode_and_releases_the_panel", [] {
        Slot0 a;
        IODisplayModeID ids[4]{}; IODisplayModeID mode = 0; IOIndex depth = 0; IOTimingInformation timing{};
        a.d.current = 0; attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.getDisplayModeCount() == 2);
        CHECK(a.fb.getTimingInfoForDisplayMode(KmsHead::offlineMode, &timing) != 0);   // open: not served
        // No external: a closed lid keeps the panel connected and raises nothing.
        unsigned connects = a.connect.calls;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 1 && a.connect.calls == connects &&
              a.fb.string("BigSurfKmsLid") == "closed externals 0");
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.connect.calls == connects && a.fb.string("BigSurfKmsLid") == "open externals 0");
        // The XDR on slot 1.
        KmsDouble ext; dpSink(ext);
        auto head = headsOf(a.s)[0];
        CHECK(head->callPlatformFunction(&bindSymbol(), false, &ext, nullptr, nullptr, nullptr) == 0 && ext.bound);
        CHECK(attribute(*head, kConnectionCheckEnable) == 1 && attribute(a.fb, kConnectionCheckEnable) == 1);
        // The lid closes during WindowServer's 60 Hz set: the set completes, the list gains the offline mode, the panel
        // reports its connection disabled and raises one connect change.
        connects = a.connect.calls;
        a.d.duringSetMode = [&] { a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue); };
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.current == 1);
        a.d.duringSetMode = nullptr;
        CHECK(a.connect.calls == connects + 1 && a.fb.string("BigSurfKmsLid") == "closed externals 1");
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0 && attribute(a.fb, kConnectionEnable) == 0);
        CHECK(a.fb.getDisplayModeCount() == 3 && a.fb.getDisplayModes(ids) == 0 && ids[0] == idOf(a.d, 0) &&
              ids[1] == idOf(a.d, 1) && ids[2] == KmsHead::offlineMode);
        CHECK(a.fb.getTimingInfoForDisplayMode(KmsHead::offlineMode, &timing) == 0 &&
              timing.appleTimingID == kIOTimingIDApple_0x0_0hz_Offline);
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 1));   // still lit
        const unsigned disables = a.d.disables, setModes = a.d.setModes;
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.disables == disables + 1 &&
              a.d.setModes == setModes && a.d.current == -1 && a.fb.string("BigSurfKmsHead") == "clamshell-off");
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == KmsHead::offlineMode);
        // The external leaves while closed: the panel is connected again (IOFramebuffer relights it).
        ext.live.connected = 0; ext.live.modeCount = 0; ext.live.epoch = 2; ext.hotplug(); attribute(*head, kConnectionChanged);
        CHECK(attribute(*head, kConnectionCheckEnable) == 0 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0 && a.fb.string("BigSurfKmsHead") == "bound");
        // It returns while closed: the panel goes offline again.
        dpSink(ext); ext.live.epoch = 3; ext.hotplug(); attribute(*head, kConnectionChanged);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0);
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.disables == disables + 2 && a.d.current == -1);
        // The lid opens with a panel hotplug latch after it: one connect change, the panel is listed as before and
        // WindowServer's set relights it.
        connects = a.connect.calls;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.connect.calls == connects + 1 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.d.reclaims == 0 && a.d.unwanted == 0);   // this bridge's contract (6) has no reclaim: the lid moves without it
        a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.getDisplayModeCount() == 2 && a.fb.getDisplayModes(ids) == 0 && ids[1] == idOf(a.d, 1));
        CHECK(a.fb.getTimingInfoForDisplayMode(KmsHead::offlineMode, &timing) != 0);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0 && a.d.disables == disables + 2 &&
              a.fb.string("BigSurfKmsHead") == "bound");
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 0));
        // Open lid: the offline mode of a connected panel is refused as before (no disable).
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) != 0 && a.d.disables == disables + 2);
        a.end();
    });
    // BigSurfIntelFramebuffer::clamshellChanged with a version-10 bridge. Two monitors hold all three pipes while the
    // lid is closed (one of them on two joined pipes). When the lid opens, the bridge is asked for the panel's pipe
    // before the connect change and holds the panel disconnected: IOFramebuffer latches that (processConnectChange
    // reads kConnectionChanged before kConnectionCheckEnable), the panel stays disabled, and a mode set from the
    // snapshot WindowServer held is refused without a commit. The bridge's connect, after the monitor left its joined
    // mode, brings the panel back. A lid that opens with no external online asks for nothing.
    test("kms.626_lid_opening_reclaims_the_panel_pipe_before_the_connect_change", [] {
        Slot0 a(-ENODEV, 0, 0, 0, 10);
        a.d.current = 0; attribute(a.fb, kConnectionChanged);
        CHECK(a.d.version == 10);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.d.reclaims == 0 && a.d.unwanted == 0);
        KmsDouble ext; dpSink(ext);
        auto head = headsOf(a.s)[0];
        CHECK(head->callPlatformFunction(&bindSymbol(), false, &ext, nullptr, nullptr, nullptr) == 0 && ext.bound);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0 && a.d.reclaims == 0);
        CHECK(a.d.unwanted == 1 && a.d.disables == 0);   // told at the close; the lit panel's disable is the offline set
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.current == -1);
        // The lid opens with every pipe taken.
        const IODisplayModeID held = idOf(a.d, 0);
        a.d.pipesHeld = true;
        unsigned connects = a.connect.calls; const unsigned setModes = a.d.setModes;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.d.reclaims == 1 && a.connect.calls == connects + 1 && a.fb.string("BigSurfKmsLid") == "open externals 1");
        CHECK(a.fb.setDisplayMode(held, 0) != 0 && a.d.current == -1);   // before the latch: the old epoch's mode
        attribute(a.fb, kConnectionChanged);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0 && attribute(*head, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(held, 0) != 0 && a.d.current == -1 && a.d.setModes <= setModes + 1);
        // The pipe is released: the bridge reports the panel, WindowServer's set lights it.
        a.d.pipesHeld = false;
        const uint32_t epoch = a.d.live.epoch;
        panelSink(a.d); a.d.live.epoch = epoch;
        connects = a.connect.calls;
        a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.connect.calls == connects + 1 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0 && a.fb.string("BigSurfKmsHead") == "bound");
        // Closed and opened again with a pipe free: asked again, connected throughout, one connect change.
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.current == -1);
        connects = a.connect.calls;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.d.reclaims == 2 && a.connect.calls == connects + 1 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0);
        a.end();
    });
    // BigSurfIntelFramebuffer::clamshellChanged on the usual way to an open lid beside two monitors. While the lid was
    // closed, a monitor's mode on joined pipes took the panel's pipe, the bridge's hotplug pass issued the panel's
    // disconnected snapshot with a connect, and IOFramebuffer latched it. The lid opens: the bridge is asked for the
    // pipe, and no connect change is raised for a panel that reads disconnected. The lid closes again before the
    // monitor has left its joined mode: the bridge is told the panel is not wanted, which no mode set would tell it
    // (the panel holds no pipe to disable), again without a connect change. After the next opening the bridge's own
    // connect brings the panel back and WindowServer's set lights it.
    test("kms.626_lid_moves_on_a_panel_the_bridge_holds_disconnected", [] {
        Slot0 a(-ENODEV, 0, 0, 0, 10);
        a.d.current = 0; attribute(a.fb, kConnectionChanged);
        KmsDouble ext; dpSink(ext);
        auto head = headsOf(a.s)[0];
        CHECK(head->callPlatformFunction(&bindSymbol(), false, &ext, nullptr, nullptr, nullptr) == 0 && ext.bound);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.current == -1 && a.d.unwanted == 1);
        a.d.pipesHeld = true;
        const uint32_t epoch = a.d.live.epoch;
        a.d.live = BsxeKmsSnapshot{}; a.d.live.version = 1; a.d.live.epoch = epoch;
        a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0 && a.d.live.epoch == epoch + 1);
        // The lid opens on the held panel.
        unsigned connects = a.connect.calls; const unsigned disables = a.d.disables;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.d.reclaims == 1 && a.connect.calls == connects && a.d.live.epoch == epoch + 1 &&
              a.fb.string("BigSurfKmsLid") == "open externals 1");
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0);
        // It closes before the bridge reported the panel, and opens once more.
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.d.unwanted == 2 && a.d.reclaims == 1 && a.connect.calls == connects && a.d.disables == disables);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.d.reclaims == 2 && a.d.unwanted == 2 && a.connect.calls == connects);
        // The monitor left its joined mode: the bridge reports the panel.
        a.d.pipesHeld = false;
        panelSink(a.d); a.d.live.epoch = epoch + 1;
        a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.connect.calls == connects + 1 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0 && a.fb.string("BigSurfKmsHead") == "bound");
        a.end();
    });
    test("kms.h120_every_mode_carries_the_panel_size_for_hidpi", [] {
        Slot0 a;
        IODisplayModeInformation info{};
        a.d.live.modes[0] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 60000, 1, kBsxeKmsModePreferred);
        a.d.live.modes[1] = kmsMode(2880, 2928, 2960, 3000, 1920, 1925, 1930, 1975, 120000, 1, kBsxeKmsModeDefault);
        a.d.live.widthMm = 270; a.d.live.heightMm = 180;  // LP129WT4: EDID bytes 21-22 (27 x 18 cm)
        a.d.current = 1; a.d.live.epoch = 2; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        // The claimed 120 Hz mode, the 60 Hz one and the current alias (0) alike: 2880x1920 over 270 x 180 mm is 271 dpi, above
        // CoreDisplay's 160 dpi HiDPI threshold.
        for (IODisplayModeID m : {idOf(a.d, 0), idOf(a.d, 1)}) {
            CHECK(a.fb.getInformationForDisplayMode(m, &info) == 0 && info.imageWidth == 270 && info.imageHeight == 180 &&
                  (info.flags & kDisplayModeValidForHiResFlag));
        }
        CHECK(a.fb.getInformationForDisplayMode(0, &info) == 0 && info.refreshRate == (120U << 16) && info.imageWidth == 270);
        // A sink without a size in its EDID reports none.
        a.d.live.widthMm = a.d.live.heightMm = 0; a.d.live.epoch = 3; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && !info.imageWidth && !info.imageHeight);
        a.end();
    });
    test("kms.timing_of_2880x1920_120hz_and_5120x2880", [] {
        Slot0 a;
        IOTimingInformation t{}; IODisplayModeInformation info{};
        CHECK(a.fb.getTimingInfoForDisplayMode(idOf(a.d, 0), &t) == 0 && t.flags == kIODetailedTimingValid);
        const auto &p = t.detailedInfo.v2;
        CHECK(p.pixelClock == 711000000 && p.minPixelClock == p.pixelClock && p.maxPixelClock == p.pixelClock);
        CHECK(p.horizontalActive == 2880 && p.horizontalBlanking == 120 && p.horizontalSyncOffset == 48 && p.horizontalSyncPulseWidth == 32);
        CHECK(p.verticalActive == 1920 && p.verticalBlanking == 55 && p.verticalSyncOffset == 5 && p.verticalSyncPulseWidth == 5);
        CHECK(p.horizontalSyncConfig == kIOSyncPositivePolarity && p.verticalSyncConfig == 0 && p.signalConfig == kIODigitalSignal);
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 && info.refreshRate == (120U << 16));
        CHECK(info.nominalWidth == 2880 && (info.flags & kDisplayModeDefaultFlag) && (info.flags & kDisplayModeNativeFlag));
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && info.refreshRate == (60U << 16) &&
              !(info.flags & kDisplayModeDefaultFlag));
        // The adopted mode is current; BigSurfPanelTiming carries its ten numbers.
        IODisplayModeID current = 0; IOIndex depth = 1;
        CHECK(a.fb.getCurrentDisplayMode(&current, &depth) == 0 && current == idOf(a.d, 0) && depth == 0);
        // #108 R2 kit 8: kDisplayModeIDCurrent (0) answers as the current mode; setting it keeps the mode (no modeset)
        const unsigned setModesBefore = a.d.setModes;
        CHECK(a.fb.getInformationForDisplayMode(KmsHead::currentAlias, &info) == 0 && info.nominalWidth == 2880 &&
              info.refreshRate == (120U << 16));
        IOPixelInformation pixels{};
        CHECK(a.fb.getPixelInformation(KmsHead::currentAlias, 0, kIOFBSystemAperture, &pixels) == 0 && pixels.activeWidth == 2880);
        CHECK(a.fb.getTimingInfoForDisplayMode(KmsHead::currentAlias, &t) == 0 && t.detailedInfo.v2.horizontalActive == 2880);
        CHECK(a.fb.setDisplayMode(KmsHead::currentAlias, 0) == 0 && a.d.setModes == setModesBefore);
        auto list = dynamic_cast<OSArray *>(a.fb.getProperty("BigSurfPanelTiming"));
        CHECK(list && list->getCount() == 10 && dynamic_cast<OSNumber *>(list->getObject(0))->value == 711000000 &&
              dynamic_cast<OSNumber *>(list->getObject(6))->value == 1975 && dynamic_cast<OSNumber *>(list->getObject(9))->value == 1);
        a.end();
        Slot1 b(false);
        CHECK(b.head->getTimingInfoForDisplayMode(idOf(b.d, 0), &t) == 0);
        CHECK(p.pixelClock == 925704000 && p.horizontalActive == 5120 && p.horizontalBlanking == 80 &&
              p.horizontalSyncOffset == 8 && p.horizontalSyncPulseWidth == 32 && p.verticalActive == 2880 &&
              p.verticalBlanking == 87 && p.verticalSyncOffset == 3 && p.verticalSyncPulseWidth == 8);
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 0), &info) == 0 && info.refreshRate == (60U << 16));
        IOPixelInformation px{}; CHECK(b.head->getPixelInformation(idOf(b.d, 0), 0, kIOFBSystemAperture, &px) == 0);
        CHECK(px.bytesPerRow == 20480 && px.activeWidth == 5120 && px.activeHeight == 2880);
        CHECK(b.head->setDisplayMode(idOf(b.d, 0), 0) == 0 && b.d.current == 0);
        auto aperture = b.head->getApertureRange(kIOFBSystemAperture);
        CHECK(aperture && aperture->getLength() == 20480ULL * 2880 && b.d.shown == aperture);
        aperture->release();
        b.end();
    });
    test("kms.slot0_bound_routes_modes_vbl_and_ram_block", [] {
        Slot0 a;
        CHECK(a.d.memory == a.s.ram);
        CHECK(a.d.pitch == 4096);
        CHECK(a.connect.calls == 1);
        CHECK(a.d.snapshots == 1);
        CHECK((modeList(a.fb) == std::vector<IODisplayModeID>{idOf(a.d, 0), idOf(a.d, 1)}));
        CHECK(a.fb.string("BigSurfVBLSource") == "kms");
        VBLTest v{&a.fb}; void *h = nullptr;
        CHECK(a.fb.registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &v, &h) == 0);
        CHECK(a.d.enables == std::vector<uint32_t>{1} && !mockLastTimer()->pending); // no timer behind KMS
        a.d.vblank(mockMachTime()); a.d.vblank(mockMachTime()); CHECK(v.count == 2);
        // Budgets: a vblank tick, a flip and a connect event cost no further op.
        FlipDone d; auto r = flipTo(0x8000000, d);
        const unsigned snaps = a.d.snapshots, modes = a.d.setModes;
        CHECK(a.flip(r) == 0 && a.d.flips == 1);
        a.d.vblank(mockMachTime()); a.d.hotplug(); CHECK(a.connect.calls == 2);
        CHECK(a.d.snapshots == snaps && a.d.setModes == modes && a.d.enables.size() == 1);
        CHECK(attribute(a.fb, kConnectionChanged) == 99 && a.d.snapshots == snaps + 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.setModes == modes + 1 && a.d.snapshots == snaps + 1);
        CHECK(a.d.shown == a.s.ram && d.calls == 1);
        // A copy fills the RAM block at the KMS mode's geometry.
        NVRMVramRequest info{}; info.version = NVRM_VRAM_ABI_VERSION; OSSymbol scan(NVRM_VRAM_FN_SCANOUT);
        CHECK(a.fb.callPlatformFunction(&scan, false, &info, nullptr, nullptr, nullptr) == 0 && info.width == 2880 && info.pitch == 11520);
        CHECK(a.fb.setInterruptState(h, 0) == 0 && a.d.enables == (std::vector<uint32_t>{1, 0}));
        // Unbind: the vblank event ends first, then back to the timer and one inherited mode, one connect.
        CHECK(a.fb.setInterruptState(h, 1) == 0 && a.d.enables.back() == 1);
        unsigned unbindsAtDisable = 99;
        a.d.duringVblankEnable = [&] { unbindsAtDisable = a.d.unbinds; };
        CHECK(a.fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0);
        CHECK(a.d.enables.back() == 0 && unbindsAtDisable == 0 && a.d.unbinds == 1 && mockLastTimer()->pending);
        CHECK(a.fb.string("BigSurfVBLSource") == "timer" && a.connect.calls == 3 && modeList(a.fb).size() == 1);
        CHECK(a.fb.getProperty("BigSurfPanelTiming") == nullptr);
        a.end();
    });
    test("kms.test_head_fixed_edid_and_timer_vbl", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1; mockBootArgs()["bigsurf-edid"] = 1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); auto head = heads[0];
        CHECK(head->string("BigSurfHeadBackend") == "test" && attribute(*head, kConnectionCheckEnable) == 1);
        uintptr_t cursor = 99; MockCursorImage image;
        CHECK(head->getAttribute(kIOHardwareCursorAttribute, &cursor) == 0 && !cursor);
        CHECK(head->setCursorImage(&image) == kIOReturnUnsupported);
        CHECK((modeList(*head) == std::vector<IODisplayModeID>{listedId(*head, 0)}));
        UInt8 edid[128]; IOByteCount n = sizeof(edid); uint8_t sum = 0;
        CHECK(head->hasDDCConnect(0) && head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, edid, &n) == 0);
        for (auto byte : edid) sum = uint8_t(sum + byte);
        CHECK(edid[0] == 0 && edid[1] == 0xff && edid[7] == 0 && sum == 0 && edid[54] == 0x02 && edid[55] == 0x3a);
        KmsDouble d; CHECK(head->callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && !d.bindCalls);
        CHECK(head->setDisplayMode(listedId(*head, 0), 0) == 0);
        auto aperture = head->getApertureRange(kIOFBSystemAperture);
        CHECK(aperture && aperture->getLength() == 7680ULL * 1080); aperture->release();
        VBLTest v{}; void *h = nullptr;
        CHECK(head->registerForInterruptType(kIOFBVBLInterruptType, vblCallback, nullptr, &v, &h) == 0);
        auto timer = mockLastTimer(); CHECK(timer->pending);
        tick(timer); tick(timer); CHECK(v.count == 2 && timer->pending);
        CHECK(head->setInterruptState(h, 0) == 0 && !timer->pending);
        FlipDone done; auto r = bsaccel::FlipRequest{bsaccel::kFlipVersion, bsaccel::kBGRA, 1920, 1080, 7680, nullptr, 0,
                                                flipDone, &done, nullptr, nullptr, {}};
        CHECK(head->callPlatformFunction(&flipSymbol(), false, &r, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
        // #128 switches off: one depth, the depth-1 mode set refused, nothing recorded.
        IODisplayModeInformation info{}; IOPixelInformation pixels{}; uintptr_t value = 0;
        CHECK(head->getInformationForDisplayMode(listedId(*head, 0), &info) == 0 && info.maxDepthIndex == 0);
        CHECK(head->getPixelInformation(listedId(*head, 0), 1, kIOFBSystemAperture, &pixels) == kIOReturnBadArgument);
        CHECK(head->setDisplayMode(listedId(*head, 0), 1) == kIOReturnUnsupported);
        CHECK(head->getAttributeForConnection(0, kConnectionControllerDepthsSupported, &value) == kIOReturnUnsupported);
        CHECK(head->getProperty("BigSurfTestAttributes") == nullptr && head->getProperty("BigSurfTestModeSets") == nullptr);
        CHECK(head->getProperty(kIOFBTimingRangeKey) == nullptr && head->getProperty("BigSurfHeadExperiment") == nullptr);
        fb.stop(&s.gfx); CHECK(done.calls == 0); fb.free();
    });
    // #128 X5a: the test head offers depth 1 as kIO30BitDirectPixels, keeps the depth WindowServer sets, copies a
    // 30-bit surface at depth 1 only, and records mode sets and unhandled attributes.
    test("kms.x5a_depth10_test_head_offers_a_30bit_depth", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
        mockBootArgs()["bigsurf-depth10-test"] = 1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); auto head = heads[0];
        CHECK(head->string("BigSurfHeadExperiment") == "depth10" && head->getProperty(kIOFBTimingRangeKey) == nullptr);
        const char *formats = head->getPixelFormats();
        CHECK(std::string(formats) == IO32BitDirectPixels);
        formats += strlen(formats) + 1;
        CHECK(std::string(formats) == kIO30BitDirectPixels && formats[strlen(formats) + 1] == 0);
        CHECK((modeList(*head) == std::vector<IODisplayModeID>{listedId(*head, 0)}));
        IODisplayModeInformation info{};
        CHECK(head->getInformationForDisplayMode(listedId(*head, 0), &info) == 0 && info.maxDepthIndex == 1);
        IOPixelInformation p0{}, p1{};
        CHECK(head->getPixelInformation(listedId(*head, 0), 0, kIOFBSystemAperture, &p0) == 0 && p0.bitsPerComponent == 8);
        CHECK(head->getPixelInformation(listedId(*head, 0), 1, kIOFBSystemAperture, &p1) == 0);
        CHECK(p1.bitsPerPixel == 32 && p1.bitsPerComponent == 10 && p1.componentCount == 3 && p1.pixelType == kIORGBDirectPixels);
        CHECK(p1.componentMasks[0] == 0x3ff00000 && p1.componentMasks[1] == 0x000ffc00 && p1.componentMasks[2] == 0x3ff);
        CHECK(std::string(p1.pixelFormat) == kIO30BitDirectPixels && p1.bytesPerRow == p0.bytesPerRow && p1.activeWidth == 1920);
        CHECK(head->getPixelInformation(listedId(*head, 0), 2, kIOFBSystemAperture, &p1) == kIOReturnBadArgument);
        // The 10-bit EDID is served without bigsurf-edid: product 2, byte 20 = 10 bits per colour.
        UInt8 edid[128]; IOByteCount n = sizeof(edid); uint8_t sum = 0;
        CHECK(head->hasDDCConnect(0) && head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, edid, &n) == 0);
        for (auto byte : edid) sum = uint8_t(sum + byte);
        CHECK(sum == 0 && edid[10] == 0x02 && edid[20] == 0xb5 && edid[126] == 0);
        IODisplayModeID mode = 0; IOIndex depth = -1;
        CHECK(head->setDisplayMode(listedId(*head, 0), 1) == 0);
        CHECK(head->getCurrentDisplayMode(&mode, &depth) == 0 && mode == listedId(*head, 0) && depth == 1);
        const unsigned id0 = unsigned(listedId(*head, 0));
        CHECK(head->string("BigSurfTestModeSets") == "n=1 " + hex(id0) + "/1:0x0" && head->number("BigSurfTestDepth") == 1);
        // Copies at depth 1: BGRA and 'l10r'; the other 30-bit and the 64-bit formats are refused.
        std::vector<uint32_t> frame(1920 * 1080, 0x3ff00000u);
        OSSymbol copy(bsaccel::kCopySelector);
        auto copyAs = [&](uint32_t format) {
            bsaccel::CopyRequest c{bsaccel::kCopyVersion, format, frame.data(), frame.size() * 4, 1920, 1080, 7680};
            return head->callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr);
        };
        CHECK(copyAs(0x6c313072u) == 0 && copyAs(bsaccel::kBGRA) == 0);
        CHECK(copyAs(0x77333072u) == kIOReturnUnsupported && copyAs(0x5231306bu) == kIOReturnUnsupported &&
              copyAs(0x52476841u) == kIOReturnUnsupported);   // 'w30r', 'R10k', 'RGhA' (half float)
        CHECK(copyAs(0x52476841u) == kIOReturnUnsupported);   // 'RGhA'
        NVRMVramRequest scanout{}; scanout.version = NVRM_VRAM_ABI_VERSION; OSSymbol scan(NVRM_VRAM_FN_SCANOUT);
        CHECK(head->callPlatformFunction(&scan, false, &scanout, nullptr, nullptr, nullptr) == 0 && scanout.kva);
        CHECK(static_cast<const uint32_t *>(scanout.kva)[1920 * 1080 - 1] == 0x3ff00000u);
        // Back at depth 0 a 30-bit surface is refused; depth 2 does not exist.
        CHECK(head->setDisplayMode(KmsHead::currentAlias, 0) == 0 && copyAs(0x6c313072u) == kIOReturnUnsupported);
        CHECK(head->getCurrentDisplayMode(&mode, &depth) == 0 && depth == 0);
        CHECK(head->setDisplayMode(listedId(*head, 0), 2) == kIOReturnUnsupported);
        CHECK(head->string("BigSurfTestModeSets") == "n=3 " + hex(id0) + "/1:0x0 0x0/0:0x0 " + hex(id0) + "/2:0xe00002c7");
        // Unhandled attributes: code, count, last value.
        uintptr_t v = 0;
        CHECK(head->getAttributeForConnection(0, kConnectionControllerDepthsSupported, &v) == kIOReturnUnsupported);
        CHECK(head->getAttributeForConnection(0, kConnectionControllerDepthsSupported, &v) == kIOReturnUnsupported);
        CHECK(head->setAttribute(kIOFBHDRMetaDataAttribute, 5) == kIOReturnUnsupported);
        CHECK(head->getAttribute(kIOVRAMSaveAttribute, &v) == kIOReturnUnsupported);
        const std::string recorded = head->string("BigSurfTestAttributes");
        CHECK(recorded.find("cget 0x") != std::string::npos && recorded.find(" n=2 ") != std::string::npos);
        CHECK(recorded.find("set 'hdrm' n=1 last=0x5; ") != std::string::npos);
        CHECK(recorded.find("get 'vrsv' n=1") != std::string::npos);
        CHECK(head->string("BigSurfTestHDRMetadata") == "value=0x5");
        fb.stop(&s.gfx); fb.free();
    });
    // #128 X5b-2: bigsurf-depth10 with the slot's bit on a real head and a version-5 bridge: a deep bind, two depths,
    // depth 1 an 'l10r' head buffer set through setModeFormat; flips and copies follow the depth (PLAN-x5b.md 5.3).
    test("kms.x5b2_depth10_real_head_scans_out_l10r", [] {
        Slot1 a(false, 0, 0x2);
        CHECK(a.d.version == 5 && a.d.deep == 1 && a.d.bindFormat == kBsxeKmsFormatBGRA);
        const char *formats = a.head->getPixelFormats();
        CHECK(std::string(formats) == IO32BitDirectPixels && std::string(formats + strlen(formats) + 1) == kIO30BitDirectPixels);
        IODisplayModeInformation info{};
        for (IODisplayModeID m : modeList(*a.head))
            CHECK(a.head->getInformationForDisplayMode(m, &info) == 0 && info.maxDepthIndex == 1);
        IOPixelInformation p1{};
        CHECK(a.head->getPixelInformation(idOf(a.d, 1), 1, kIOFBSystemAperture, &p1) == 0);
        CHECK(p1.bitsPerComponent == 10 && std::string(p1.pixelFormat) == kIO30BitDirectPixels && p1.bytesPerRow == 11520);
        // Depth 1: setModeFormat with 'l10r' and a 4 x width pitch.
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 1) == 0);
        CHECK(a.d.setModeFormats == 1 && a.d.shownFormat == kBsxeKmsFormatL10R && a.d.lastSetPitch == 11520 && a.d.current == 1);
        CHECK(a.head->string("BigSurfHeadDepth") == "depth=1 format=l10r sets=1");
        IODisplayModeID mode = 0; IOIndex depth = -1;
        CHECK(a.head->getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(a.d, 1) && depth == 1);
        // Flips: an 'l10r' pin goes to the bridge with its format, so does a 'BGRA' pin; 'w30r' and 'RGhA' are copied.
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
        CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);
        a.d.latch(mockMachTime()); CHECK(done.calls == 1);
        const unsigned flips = a.d.flips;
        r.format = 0x77333072u; CHECK(a.flip(r) == kIOReturnUnsupported);
        r.format = bsaccel::kRGhA; CHECK(a.flip(r) == kIOReturnUnsupported && a.d.flips == flips);
        r.format = bsaccel::kBGRA; CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatBGRA);
        a.d.latch(mockMachTime());
        // The head buffer is shown in its own format whatever the surface copied into it was labelled.
        auto ram = flipTo(0, done); ram.format = bsaccel::kL10R;
        CHECK(a.flip(ram) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);
        a.d.latch(mockMachTime());
        // Copies must be of the head buffer's format: 'l10r' lands, a 'BGRA'-labelled swap is refused.
        std::vector<uint32_t> frame(2880 * 1920, 0x3ff00000u);
        OSSymbol copy(bsaccel::kCopySelector);
        auto copyAs = [&](uint32_t format) {
            bsaccel::CopyRequest c{bsaccel::kCopyVersion, format, frame.data(), frame.size() * 4, 2880, 1920, 11520};
            return a.head->callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr);
        };
        CHECK(copyAs(bsaccel::kL10R) == 0 && copyAs(bsaccel::kBGRA) == kIOReturnUnsupported &&
              copyAs(bsaccel::kRGhA) == kIOReturnUnsupported);
        // A depth-only change is one setModeFormat of the same mode with a new head buffer.
        const unsigned setModes = a.d.setModes; void *shown = a.d.shown;
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0);
        CHECK(a.d.setModeFormats == 2 && a.d.setModes == setModes + 1 && a.d.current == 1 && a.d.shown != shown &&
              a.d.shownFormat == kBsxeKmsFormatBGRA && a.head->string("BigSurfHeadDepth") == "depth=0 format=BGRA sets=2");
        // Depth 0 (#428): the head still lists 'l10r', so an 'l10r' pin flips with its format; a copy must be 'BGRA'.
        r.format = bsaccel::kL10R; CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R && a.d.flipPin);
        a.d.latch(mockMachTime());
        CHECK(copyAs(bsaccel::kL10R) == kIOReturnUnsupported && copyAs(bsaccel::kBGRA) == 0);
        // currentAlias with a new depth takes the same path; with the same depth it only records it.
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 1) == 0 && a.d.setModeFormats == 3 && a.d.current == 1 &&
              a.d.shownFormat == kBsxeKmsFormatL10R && a.head->string("BigSurfHeadDepth") == "depth=1 format=l10r sets=3");
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 1) == 0 && a.d.setModeFormats == 3);
        CHECK(a.head->setDisplayMode(idOf(a.d, 0), 2) == kIOReturnUnsupported);
        CHECK(a.head->string("BigSurfTestModeSets").rfind("n=5 ", 0) == 0);   // the mode-set record runs on real heads
        a.end();
    });
    // #128 X5b-3: depth 1 only for a mode the bridge plans at 30 bpp or more (a sink without DSC keeps 24).
    test("kms.x5b3_depth1_follows_the_planned_pipe_depth", [] {
        Slot1 a(false, 0, 0x2);
        a.d.deepBpp[0] = 24; a.d.hotplug(); attribute(*a.head, kConnectionChanged);   // the next latch
        IODisplayModeInformation info{}; IOPixelInformation p{};
        CHECK(a.head->getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 && info.maxDepthIndex == 0);
        CHECK(a.head->getPixelInformation(idOf(a.d, 0), 1, kIOFBSystemAperture, &p) == kIOReturnBadArgument);
        CHECK(a.head->setDisplayMode(idOf(a.d, 0), 1) == kIOReturnUnsupported && a.d.setModeFormats == 0);
        CHECK(a.head->getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && info.maxDepthIndex == 1);
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 1) == 0 && a.d.shownFormat == kBsxeKmsFormatL10R);
        // currentAlias asks about the current mode: 30 bpp here, so depth 1 stays; the 24 bpp mode takes depth 0 only.
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 1) == 0);
        CHECK(a.head->setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 1) == kIOReturnUnsupported);
        a.end();
    });
    // bigsurf-hdr10 on a real head (KmsHead's HDR10 twins, BigSurfHeadFramebuffer::start and publishTiming).
    // The double answers as a version-11 bridge does: it flags the 30 bpp modes of a deep head whose sink takes
    // HDR10 and refuses kBsxeKmsModeHdr10 for any other mode.
    test("kms.hdr10_twins_are_listed_set_and_cleared", [] {
        Slot1 a(false, 2, 0, 11, 0, 0, 0, 0x2);
        CHECK(a.d.version == 11 && a.d.deep == 1);   // the slot's bit asks for the deep bind by itself
        IODisplayModeID ids[KmsHead::maxListed]{}, hdr[kBsxeKmsMaxModes]{}, sdr[kBsxeKmsMaxModes]{}, alone[kBsxeKmsMaxModes]{};
        // a sink the bridge flags no mode for: the list, the timings and the range are as without the switch
        CHECK(a.head->getDisplayModeCount() == 2 && !a.head->getProperty(kIOFBTimingRangeKey));
        CHECK(a.head->string("BigSurfHDR10") == "alias=none modes=0 current=0");
        IOTimingInformation t0{}, th{};
        CHECK(a.head->getTimingInfoForDisplayMode(idOf(a.d, 0), &t0) == 0 && t0.detailedInfo.v2.dynamicRange == 0 &&
              t0.detailedInfo.v2.bitsPerColorComponent == 0);
        a.d.hdrSink = true; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        KmsHead::listIds(a.d.live.modes, 2, sdr, hdr); KmsHead::listIds(a.d.live.modes, 2, alone);
        CHECK(sdr[0] == alone[0] && sdr[1] == alone[1]);   // the SDR IDs do not move
        CHECK(hdr[0] == KmsHead::stableId(a.d.live.modes[0], false, true) && hdr[0] != sdr[0] && hdr[0] != sdr[1] &&
              hdr[1] != sdr[0] && hdr[1] != sdr[1] && hdr[0] != hdr[1]);
        CHECK((uint32_t(hdr[0]) & ~KmsHead::idHashMask) == uint32_t(KmsHead::idBase));   // IOGraphics' free range
        CHECK(a.head->getDisplayModeCount() == 4 && a.head->getDisplayModes(ids) == 0 && ids[0] == sdr[0] &&
              ids[1] == sdr[1] && ids[2] == hdr[0] && ids[3] == hdr[1]);
        // the mode and its HDR10 twin: one timing, apart in colorimetry and dynamic range alone
        CHECK(a.head->getTimingInfoForDisplayMode(sdr[0], &t0) == 0 && a.head->getTimingInfoForDisplayMode(hdr[0], &th) == 0);
        const auto &d0 = t0.detailedInfo.v2, &dh = th.detailedInfo.v2;
        CHECK(d0.dynamicRange == kIODynamicRangeSDR && dh.dynamicRange == kIODynamicRangeHDR10 &&
              d0.colorimetry == kIOColorimetryNativeRGB && dh.colorimetry == kIOColorimetryBT2020);
        CHECK(d0.bitsPerColorComponent == kIOBitsPerColorComponent10 && dh.bitsPerColorComponent == kIOBitsPerColorComponent10 &&
              d0.pixelEncoding == kIOPixelEncodingRGB444 && dh.pixelEncoding == kIOPixelEncodingRGB444);
        CHECK(d0.pixelClock == dh.pixelClock && d0.horizontalActive == dh.horizontalActive && d0.verticalBlanking == dh.verticalBlanking &&
              d0.verticalBlankingExtension == 0 && dh.verticalBlankingExtension == 0);
        // the range CoreDisplay's SupportsHDRMode reads: HDR10 at byte 0xea, fixed rates, no VRR flag
        auto range = dynamic_cast<OSData *>(a.head->getProperty(kIOFBTimingRangeKey));
        CHECK(range && range->getLength() == sizeof(IODisplayTimingRangeV2));
        IODisplayTimingRangeV2 r{}; if (range) memcpy(&r, range->getBytesNoCopy(), sizeof(r));
        CHECK(range && (reinterpret_cast<const uint8_t *>(range->getBytesNoCopy())[0xea] & kIODynamicRangeHDR10));
        CHECK(r.supportedDynamicRangeModes == (kIODynamicRangeSDR | kIODynamicRangeHDR10) &&
              r.supportedColorimetryModes == (kIOColorimetryNativeRGB | kIOColorimetryBT2020) &&
              r.supportedBitsPerColorComponent == (kIOBitsPerColorComponent8 | kIOBitsPerColorComponent10));
        CHECK(!(r.supportedSyncFlags & kBsRangeSupportsVRR) && r.minFrameRate == 60 && r.maxFrameRate == 60 &&
              r.minHorizontalActiveClocks == 2880 && r.maxHorizontalActiveClocks == 5120);
        // setting the twin asks the bridge for HDR10 on an 'l10r' head buffer; a listed SDR mode turns it off
        IODisplayModeInformation info{}; IODisplayModeID current = 0; IOIndex depth = 0;
        CHECK(a.head->getInformationForDisplayMode(hdr[0], &info) == 0 && info.maxDepthIndex == 1 && info.nominalWidth == 5120);
        CHECK(a.head->setDisplayMode(hdr[0], 1) == 0 && a.d.lastRequest == (0u | kBsxeKmsModeHdr10) && a.d.hdrOn &&
              a.d.shownFormat == kBsxeKmsFormatL10R);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == hdr[0] && depth == 1);
        // not with the 'BGRA' buffer, by ID or as a depth change of the current mode: HDR10 stays as it was set
        CHECK(a.head->setDisplayMode(hdr[1], 0) == kIOReturnUnsupported && a.head->setDisplayMode(KmsHead::currentAlias, 0) == kIOReturnUnsupported &&
              a.d.hdrOn && a.d.current == 0 && a.d.shownFormat == kBsxeKmsFormatL10R);
        CHECK(a.head->string("BigSurfHDR10") == "alias=none modes=2 current=1");
        CHECK(a.head->getTimingInfoForDisplayMode(KmsHead::currentAlias, &th) == 0 && th.detailedInfo.v2.dynamicRange == kIODynamicRangeHDR10);
        CHECK(a.head->setDisplayMode(sdr[0], 1) == 0 && a.d.lastRequest == 0u && !a.d.hdrOn);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == sdr[0]);
        CHECK(a.head->string("BigSurfHDR10") == "alias=none modes=2 current=0");
        // a mode Linux plans at 24 bpp loses its twin: the ID selects nothing
        a.d.deepBpp[1] = 24; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(a.head->getDisplayModeCount() == 3 && a.head->getDisplayModes(ids) == 0 && ids[2] == hdr[0]);
        CHECK(a.head->getInformationForDisplayMode(hdr[1], &info) == kIOReturnBadArgument);
        CHECK(a.head->setDisplayMode(hdr[1], 0) == kIOReturnUnsupported && !a.d.hdrOn);
        CHECK(a.head->getTimingInfoForDisplayMode(sdr[1], &t0) == 0 && t0.detailedInfo.v2.dynamicRange == 0);
        a.end();
    });
    test("kms.hdr10_needs_the_slot_bit_and_contract_11", [] {
        // the same sink and bridge without the switch (bigsurf-depth10 alone): no twin, no range, no property
        { Slot1 a(false, 2, 0x2, 11);
          a.d.hdrSink = true; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
          IOTimingInformation t{};
          CHECK(a.d.version == 11 && a.head->getDisplayModeCount() == 2 && !a.head->getProperty(kIOFBTimingRangeKey) &&
                !a.head->getProperty("BigSurfHDR10"));
          CHECK(a.head->getTimingInfoForDisplayMode(idOf(a.d, 0), &t) == 0 && t.detailedInfo.v2.dynamicRange == 0);
          CHECK(a.head->setDisplayMode(KmsHead::stableId(a.d.live.modes[0], false, true), 1) == kIOReturnUnsupported);
          a.end(); }
        // the switch on a bridge before version 11: bound at 10, deep, one list
        { Slot1 a(false, 2, 0, 10, 0, 0, 0, 0x2);
          a.d.hdrSink = true; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
          CHECK(a.d.version == 10 && a.d.deep == 1 && a.head->getDisplayModeCount() == 2 &&
                a.head->string("BigSurfHDR10") == "alias=none modes=0 current=0");
          a.end(); }
        // slot 2's bit does not reach slot 1
        { Slot1 a(false, 2, 0, 11, 0, 0, 0, 0x4);
          a.d.hdrSink = true; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
          CHECK(a.d.deep == 0 && a.head->getDisplayModeCount() == 2 && !a.head->getProperty("BigSurfHDR10"));
          a.end(); }
    });
    // KmsHead::setMode on a bigsurf-hdr10 head whose sink also offers VRR (bigsurf-vrr, a 30-60 Hz range, so both
    // 60 Hz modes have VRR twins). The HDR10 twin of a VRR twin is listed with the blanking extension, which is how
    // CoreDisplay finds it from the VRR twin, and is set as HDR10 without kBsxeKmsModeVrr: WindowServer runs a mode
    // with HDR10 dynamic range at a fixed rate, so the bridge must not run Linux's VRR under it.
    test("kms.hdr10_twin_of_a_vrr_twin_is_set_at_a_fixed_rate", [] {
        Slot1 a(false, 2, 0, 11, 0, 0, 1, 0x2);
        a.d.hdrSink = true; a.d.live.vrr = kBsxeKmsVrrCapable | 30 | 60 << 12; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        IODisplayModeID ids[KmsHead::maxListed]{}, hdr[kBsxeKmsMaxModes]{}, sdr[kBsxeKmsMaxModes]{};
        KmsHead::listIds(a.d.live.modes, 2, sdr, hdr);
        const IODisplayModeID sdrTwin = sdr[0] | KmsHead::idTwin, hdrTwin = hdr[0] | KmsHead::idTwin;
        CHECK(a.head->getDisplayModeCount() == 8 && a.head->getDisplayModes(ids) == 0 && ids[2] == sdrTwin &&
              ids[4] == hdr[0] && ids[5] == hdrTwin);
        IOTimingInformation ts{}, th{};
        CHECK(a.head->getTimingInfoForDisplayMode(sdrTwin, &ts) == 0 && a.head->getTimingInfoForDisplayMode(hdrTwin, &th) == 0);
        CHECK(ts.detailedInfo.v2.verticalBlankingExtension == 2967 && th.detailedInfo.v2.verticalBlankingExtension == 2967 &&
              ts.detailedInfo.v2.dynamicRange == kIODynamicRangeSDR && th.detailedInfo.v2.dynamicRange == kIODynamicRangeHDR10);
        IODisplayModeID current = 0; IOIndex depth = 0;
        CHECK(a.head->setDisplayMode(sdrTwin, 1) == 0 && a.d.lastRequest == (0u | kBsxeKmsModeVrr) && a.d.vrrOn && !a.d.hdrOn);
        CHECK(a.head->setDisplayMode(hdrTwin, 1) == 0 && a.d.lastRequest == (0u | kBsxeKmsModeHdr10) && !a.d.vrrOn && a.d.hdrOn);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == hdrTwin && depth == 1);
        CHECK(a.head->setDisplayMode(hdr[0], 1) == 0 && a.d.lastRequest == (0u | kBsxeKmsModeHdr10) && !a.d.vrrOn);
        CHECK(a.head->setDisplayMode(sdrTwin, 1) == 0 && a.d.lastRequest == (0u | kBsxeKmsModeVrr) && a.d.vrrOn && !a.d.hdrOn);
        a.end();
    });
    // KmsHead::information and connectFlags on the same head: the preferred mode is Native and Default, and neither
    // its HDR10 twin nor that twin's VRR twin is. A display macOS has stored no mode for comes up in the Default
    // mode, and the head takes an HDR10 twin with the 'l10r' buffer alone (depth 0 is refused).
    test("kms.hdr10_twins_are_not_native_or_default", [] {
        Slot1 a(false, 2, 0, 11, 0, 0, 1, 0x2);
        a.d.hdrSink = true; a.d.live.vrr = kBsxeKmsVrrCapable | 30 | 60 << 12; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        IODisplayModeID hdr[kBsxeKmsMaxModes]{}, sdr[kBsxeKmsMaxModes]{};
        KmsHead::listIds(a.d.live.modes, 2, sdr, hdr);
        const IOOptionBits named = kDisplayModeNativeFlag | kDisplayModeDefaultFlag, safe = kDisplayModeValidFlag | kDisplayModeSafeFlag;
        auto infoFlags = [&](IODisplayModeID mode) { IODisplayModeInformation i{}; CHECK(a.head->getInformationForDisplayMode(mode, &i) == 0); return i.flags; };
        auto connectFlags = [&](IODisplayModeID mode) { IOOptionBits f = 0; CHECK(a.head->connectFlags(0, mode, &f) == 0); return f; };
        CHECK((infoFlags(sdr[0]) & named) == named && connectFlags(sdr[0]) == (safe | kDisplayModeDefaultFlag));
        for (IODisplayModeID twin : {hdr[0], IODisplayModeID(hdr[0] | KmsHead::idTwin)}) {
            CHECK(!(infoFlags(twin) & named) && (infoFlags(twin) & kDisplayModeValidForHiResFlag) && connectFlags(twin) == safe);
        }
        CHECK(a.head->setDisplayMode(hdr[0], 0) == kIOReturnUnsupported);   // what a Default flag on the twin would lead to
        a.end();
    });
    // An HDR10 twin whose hash is another mode's SDR ID. 4625x4077 at 75 Hz with the dynamic-range word hashes
    // to 0x66e4b33, the hash of 5120x2880 at 60 Hz (found by search over sizes; no display lists the pair). The SDR
    // ID keeps its value and the twin takes a value no other ID in the two lists has.
    test("kms.hdr10_id_that_meets_an_sdr_id_takes_a_free_one", [] {
        const BsxeKmsMode modes[] = {kmsMode(5120, 5128, 5160, 5200, 2880, 2883, 2891, 2967, 60000, 1),
                                     kmsMode(4625, 4633, 4665, 4705, 4077, 4080, 4088, 4164, 75000, 1)};
        IODisplayModeID sdr[kBsxeKmsMaxModes]{}, hdr[kBsxeKmsMaxModes]{};
        KmsHead::listIds(modes, 2, sdr, hdr);
        CHECK(KmsHead::stableId(modes[1], false, true) == KmsHead::stableId(modes[0], false));
        CHECK(sdr[0] == KmsHead::stableId(modes[0], false) && sdr[1] == KmsHead::stableId(modes[1], false));
        CHECK(hdr[0] == KmsHead::stableId(modes[0], false, true));
        CHECK(hdr[1] != sdr[0] && hdr[1] != sdr[1] && hdr[1] != hdr[0] &&
              (uint32_t(hdr[1]) & ~KmsHead::idHashMask) == uint32_t(KmsHead::idBase));
    });
    // The Studio Display XDR (EDID vendor 06 10, product 42 ae) is served to macOS as product 0xae40 on a
    // bigsurf-hdr10 head, with a valid base-block checksum and every other byte as the bridge gave it; another
    // display, and the XDR without the switch, are served unchanged.
    test("kms.hdr10_xdr_is_served_under_the_alias_product", [] {
        auto asXdr = [](KmsDouble &d, bool xdr) {
            d.live.edid[8] = 0x06; d.live.edid[9] = 0x10; d.live.edid[10] = xdr ? 0x42 : 0x43; d.live.edid[11] = 0xae;
            uint8_t sum = 0; for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + d.live.edid[i]);
            d.live.edid[127] = uint8_t(0x100 - sum);
        };
        auto served = [](Slot1 &a, UInt32 block, uint8_t *out) {
            IOByteCount n = 128;
            return a.head->getDDCBlock(0, block, kIODDCBlockTypeEDID, 0, out, &n) == 0 && n == 128;
        };
        uint8_t b[128];
        { Slot1 a(false, 2, 0, 11, 0, 0, 0, 0x2);
          asXdr(a.d, true); a.d.hotplug(); attribute(*a.head, kConnectionChanged);
          CHECK(served(a, 1, b) && b[10] == 0x40 && b[11] == 0xae);
          uint8_t sum = 0; unsigned other = 0;
          for (unsigned i = 0; i < 128; ++i) { sum = uint8_t(sum + b[i]); other += i != 10 && i != 127 && b[i] != a.d.live.edid[i]; }
          CHECK(sum == 0 && other == 0 && a.d.live.edid[10] == 0x42);   // the bridge's copy keeps the sink's product
          CHECK(served(a, 2, b) && !memcmp(b, a.d.live.edid + 128, 128));
          CHECK(a.head->string("BigSurfHDR10") == "alias=ae40 modes=0 current=0");
          asXdr(a.d, false); a.d.hotplug(); attribute(*a.head, kConnectionChanged);   // another Apple product
          CHECK(served(a, 1, b) && !memcmp(b, a.d.live.edid, 128) && a.head->string("BigSurfHDR10") == "alias=none modes=0 current=0");
          a.end(); }
        { Slot1 a(false, 2, 0x2, 11);
          asXdr(a.d, true); a.d.hotplug(); attribute(*a.head, kConnectionChanged);
          CHECK(served(a, 1, b) && !memcmp(b, a.d.live.edid, 128));
          a.end(); }
    });
    // #428, #719: a bigsurf-depth10 head on a sink whose mode is planned at 24 bpp has depth 0 only and lists no
    // 'l10r'; 'l10r' pins that a WindowServer composing from an earlier listing sends still flip with their format
    // over the 'BGRA' head buffer.
    test("kms.428_depth10_head_at_24bpp_flips_l10r_pins", [] {
        Slot1 a(false, 0, 0x2);
        a.d.deepBpp[1] = 24; a.d.hotplug(); attribute(*a.head, kConnectionChanged);   // the next latch
        IODisplayModeInformation info{};
        CHECK(a.head->getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && info.maxDepthIndex == 0);
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 0 && a.head->string("BigSurfHeadDepth") == "depth=0 format=BGRA sets=0");
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
        CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R && a.d.flipPin);
        a.d.latch(mockMachTime()); CHECK(done.calls == 1);
        r.format = bsaccel::kBGRA; CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatBGRA);
        a.d.latch(mockMachTime());
        r.format = bsaccel::kRGhA; CHECK(a.flip(r) == kIOReturnUnsupported);
        auto ram = flipTo(0, done);   // the head buffer keeps its own format
        CHECK(a.flip(ram) == 0 && a.d.flipFormat == kBsxeKmsFormatBGRA && !a.d.flipPin);
        a.d.latch(mockMachTime());
        a.end();
    });
    // #719: a bigsurf-depth10 head lists 'l10r' (bsaccel::kScanoutL10rKey, read by AGDC 0x711 at each query) while its
    // current mode runs a 30 bpp pipe: from the bind of a lit head, after each mode set and each latch; changes after
    // the first bind are counted.
    test("kms.719_depth10_head_lists_l10r_only_on_a_30bpp_pipe", [] {
        Slot1 a(false, 0, 0x2);
        // Bound and online before the first mode set: the current mode is the preferred one, planned at 30 bpp.
        CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 1 && a.head->getProperty("BigSurfScanoutL10rChanges") != nullptr &&
              a.head->number("BigSurfScanoutL10rChanges") == 0);
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0 && a.head->number(bsaccel::kScanoutL10rKey) == 1);
        // A depth change of the 30 bpp mode keeps the pipe at 30 bpp (the deep bind) and the listing.
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 1) == 0 && a.head->number(bsaccel::kScanoutL10rKey) == 1);
        // The H27P3 case: the next latch plans mode 1 at 24 bpp (5K60 without DSC).
        a.d.deepBpp[1] = 24; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0 && a.head->number(bsaccel::kScanoutL10rKey) == 0);
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kBGRA;
        CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatBGRA);
        a.d.latch(mockMachTime());
        // A mode set to the 30 bpp mode of the same sink lists it again, and back to 24 bpp withdraws it.
        CHECK(a.head->setDisplayMode(idOf(a.d, 0), 0) == 0 && a.head->number(bsaccel::kScanoutL10rKey) == 1);
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0 && a.head->number(bsaccel::kScanoutL10rKey) == 0);
        const unsigned long long changes = a.head->number("BigSurfScanoutL10rChanges");
        CHECK(changes >= 3 && changes != ~0ULL);
        // A refused mode set leaves the listing of the mode in use.
        a.d.setModeError = -EINVAL;
        CHECK(a.head->setDisplayMode(idOf(a.d, 0), 0) != 0 && a.head->number(bsaccel::kScanoutL10rKey) == 0);
        a.d.setModeError = 0;
        CHECK(a.head->number("BigSurfScanoutL10rChanges") == changes);
        a.end();
        // Run L2's H27P3 is 24 bpp. Test the 30 bpp threshold and run 1121p's joined XDR at 36 bpp DSC input.
        for (uint32_t bpp : {24u, 30u, 36u}) {
            mockBootArgs().clear();
            Slot1 b(false, 0, 0x2);
            b.d.deepBpp[1] = bpp; b.d.current = 1; ++b.d.live.epoch;
            CHECK(b.head->callPlatformFunction(&bindSymbol(), false, &b.d, nullptr, nullptr, nullptr) == 0 && b.d.bound);
            IODisplayModeID mode = 0; IOIndex depth = -1;
            CHECK(b.head->getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(b.d, 1));
            CHECK(b.head->number(bsaccel::kScanoutL10rKey) == (bpp >= 30 ? 1u : 0u));
            if (bpp == 36) {
                CHECK(b.head->setDisplayMode(mode, 0) == 0);
                // A new snapshot after recovering the same listed timing refreshes the depth of the existing ID.
                b.d.deepBpp[1] = 24;
                b.d.hotplug();
                attribute(*b.head, kConnectionChanged);
                CHECK(b.head->number(bsaccel::kScanoutL10rKey) == 0);
                CHECK(b.head->getCurrentDisplayMode(&mode, &depth) == 0 && mode == idOf(b.d, 1));
                FlipDone bgra; auto flip = flipTo(0x8000000, bgra);
                CHECK(b.flip(flip) == 0 && b.d.flipFormat == kBsxeKmsFormatBGRA);
                b.d.latch(mockMachTime());
                CHECK(bgra.calls == 1);
            }
            b.end();
        }
    });
    // #128 X5b-2: without the slot's bit, and with a version-4 bridge, a real head offers one depth.
    test("kms.x5b2_depth10_needs_the_slot_bit_and_contract_5", [] {
        auto oneDepth = [](Slot1 &a) {
            IODisplayModeInformation info{}; IOPixelInformation p{};
            CHECK(a.head->getInformationForDisplayMode(idOf(a.d, 0), &info) == 0 && info.maxDepthIndex == 0);
            CHECK(a.head->getPixelInformation(idOf(a.d, 0), 1, kIOFBSystemAperture, &p) == kIOReturnBadArgument);
            CHECK(a.head->setDisplayMode(idOf(a.d, 1), 1) == kIOReturnUnsupported);
            FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
            CHECK(a.flip(r) == kIOReturnUnsupported);
        };
        { Slot1 a(true, 0, 0x4); CHECK(a.d.deep == 0 && a.d.version == 5); oneDepth(a);
          CHECK(std::string(a.head->getPixelFormats() + strlen(IO32BitDirectPixels) + 1).empty());
          CHECK(a.head->getProperty("BigSurfHeadDepth") == nullptr); a.end(); }
        mockBootArgs().clear();
        { Slot1 a(true, 0, 0x2, 4); CHECK(a.d.deep == 0 && a.d.version == 4 && a.d.bindCalls == 7); oneDepth(a);
          CHECK(a.d.shownFormat == kBsxeKmsFormatBGRA && a.d.setModeFormats == 0); a.end(); }
    });
    // #128 X5b/X6b: bigsurf-edr-l10r bit 0, the panel on contract 5. 'l10r' pins flip with their format; a copy of
    // the other format goes into the buffer that is off the plane and one blocking setMode puts it there in the new
    // format, so the buffer on the plane is never written in another encoding than the one it is scanned in; a
    // refused commit leaves the head as it was; a mode set of another size goes back to the RAM block in 'BGRA'.
    test("kms.edr_l10r_panel_head_buffer_follows_its_copies", [] {
        Slot0 a(-ENODEV, 0, 0x1);
        CHECK(a.d.version == 5 && !a.d.deep && a.fb.number(bsaccel::kScanoutL10rKey) == 1);
        CHECK(a.fb.string("BigSurfHeadFormat") == "format=BGRA switches=0 failed=0");
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
        CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);   // at depth 0
        a.d.latch(mockMachTime());
        r.format = bsaccel::kBGRA; CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatBGRA);
        a.d.latch(mockMachTime());
        r.format = bsaccel::kRGhA; CHECK(a.flip(r) == kIOReturnUnsupported);
        OSSymbol info("nvScanoutInfo"), copy(bsaccel::kCopySelector);
        NVRMVramRequest q{}; q.version = 2; CHECK(a.fb.callPlatformFunction(&info, false, &q, nullptr, nullptr, nullptr) == 0);
        auto ram = static_cast<const uint32_t *>(q.kva);
        std::vector<uint32_t> bgra(2880 * 1920, 0x00ff8040u), l10r(2880 * 1920, 0x3ff00000u);
        auto copyOf = [&](std::vector<uint32_t> &frame, uint32_t format) {
            bsaccel::CopyRequest c{bsaccel::kCopyVersion, format, frame.data(), frame.size() * 4, 2880, 1920, 11520};
            return a.fb.callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr);
        };
        const unsigned sets = a.d.setModeFormats;
        CHECK(copyOf(bgra, bsaccel::kBGRA) == 0 && a.d.setModeFormats == sets && ram[0] == 0x00ff8040u);
        // 'l10r' copy: into the second buffer, which one commit puts on the plane in 'l10r'; the RAM block keeps the
        // 'BGRA' frame the plane showed until then.
        CHECK(copyOf(l10r, bsaccel::kL10R) == 0 && a.d.setModeFormats == sets + 1 && a.d.shownFormat == kBsxeKmsFormatL10R);
        auto second = static_cast<IOBufferMemoryDescriptor *>(a.d.shown);
        CHECK(a.d.shown != a.d.memory && second && static_cast<const uint32_t *>(second->getBytesNoCopy())[2880 * 1920 - 1] == 0x3ff00000u);
        CHECK(ram[0] == 0x00ff8040u && ram[2880 * 1920 - 1] == 0x00ff8040u && a.d.current == 0);
        CHECK(a.fb.string("BigSurfHeadFormat") == "format=l10r switches=1 failed=0");
        auto head = flipTo(0, done); head.format = bsaccel::kL10R;   // the head buffer, shown in its format
        CHECK(a.flip(head) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R && !a.d.flipPin);
        a.d.latch(mockMachTime());
        head.format = bsaccel::kBGRA;   // the accelerator labels the flip back with the copied surface's format
        CHECK(a.flip(head) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);
        a.d.latch(mockMachTime());
        // a second 'l10r' copy lands in the buffer on the plane without a commit
        l10r.assign(l10r.size(), 0x000ffc00u);
        CHECK(copyOf(l10r, bsaccel::kL10R) == 0 && a.d.setModeFormats == sets + 1 &&
              static_cast<const uint32_t *>(second->getBytesNoCopy())[0] == 0x000ffc00u && ram[0] == 0x00ff8040u);
        CHECK(copyOf(l10r, bsaccel::kRGhA) == kIOReturnUnsupported);
        // a refused commit: the head stays 'l10r' on the second buffer, the RAM block holds the 'BGRA' frame only
        // after a later accepted switch
        a.d.setModeError = -EINVAL; bgra.assign(bgra.size(), 0x00102030u);
        CHECK(copyOf(bgra, bsaccel::kBGRA) != 0 && a.d.shown == second && a.d.shownFormat == kBsxeKmsFormatL10R);
        CHECK(a.fb.string("BigSurfHeadFormat") == "format=l10r switches=1 failed=1");
        a.d.setModeError = 0;
        CHECK(copyOf(bgra, bsaccel::kBGRA) == 0 && a.d.shown == a.d.memory && a.d.shownFormat == kBsxeKmsFormatBGRA && ram[0] == 0x00102030u);
        CHECK(a.fb.string("BigSurfHeadFormat") == "format=BGRA switches=2 failed=1");
        // back to 'l10r', then a rate change of the same size keeps the 'l10r' buffer; another size takes the RAM block
        CHECK(copyOf(l10r, bsaccel::kL10R) == 0 && a.d.shownFormat == kBsxeKmsFormatL10R);
        void *l10rBuffer = a.d.shown;
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.shown == l10rBuffer && a.d.shownFormat == kBsxeKmsFormatL10R);
        a.d.live.modes[1].hActive = 1920; a.d.live.modes[1].vActive = 1200; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.shown == a.d.memory && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.fb.string("BigSurfHeadFormat") == "format=BGRA switches=3 failed=1");
        a.end();
    });
    // #128 X5b/X6b: without the switch the panel lists no 'l10r' for the AGDC and refuses 'l10r' flips and copies.
    test("kms.edr_l10r_absent_panel_refuses_l10r", [] {
        Slot0 a;
        CHECK(a.fb.number(bsaccel::kScanoutL10rKey) == 0 && a.fb.getProperty("BigSurfHeadFormat") == nullptr);
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
        CHECK(a.flip(r) == kIOReturnUnsupported && a.d.flips == 0);
        std::vector<uint32_t> frame(2880 * 1920, 0x3ff00000u);
        OSSymbol copy(bsaccel::kCopySelector);
        bsaccel::CopyRequest c{bsaccel::kCopyVersion, bsaccel::kL10R, frame.data(), frame.size() * 4, 2880, 1920, 11520};
        CHECK(a.fb.callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr) == kIOReturnUnsupported && a.d.setModeFormats == 0);
        a.end();
    });
    // #128 X5b/X6b: bigsurf-edr-l10r on a real head (slot 1): 'l10r' pins flip at depth 0, the head buffer follows
    // its copies through a spare buffer; with bigsurf-depth10 as well, depth 1 keeps X5b-2's rules ('BGRA'-labelled
    // copies refused) and a mode set at depth 0 starts from a 'BGRA' head buffer again.
    test("kms.edr_l10r_real_head_follows_its_copies", [] {
        Slot1 a(true, 0, 0x2, 5, 0x2);
        CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 1 && a.d.shownFormat == kBsxeKmsFormatBGRA);
        FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R;
        CHECK(a.flip(r) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);
        a.d.latch(mockMachTime());
        std::vector<uint32_t> bgra(2880 * 1920, 0x00ff8040u), l10r(2880 * 1920, 0x3ff00000u);
        OSSymbol copy(bsaccel::kCopySelector);
        auto copyOf = [&](std::vector<uint32_t> &frame, uint32_t format) {
            bsaccel::CopyRequest c{bsaccel::kCopyVersion, format, frame.data(), frame.size() * 4, 2880, 1920, 11520};
            return a.head->callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr);
        };
        CHECK(copyOf(bgra, bsaccel::kBGRA) == 0);
        auto first = static_cast<IOBufferMemoryDescriptor *>(a.d.shown);
        const unsigned sets = a.d.setModeFormats;
        CHECK(copyOf(l10r, bsaccel::kL10R) == 0 && a.d.setModeFormats == sets + 1 && a.d.shownFormat == kBsxeKmsFormatL10R);
        auto second = static_cast<IOBufferMemoryDescriptor *>(a.d.shown);
        CHECK(second != first && static_cast<const uint32_t *>(second->getBytesNoCopy())[0] == 0x3ff00000u &&
              static_cast<const uint32_t *>(first->getBytesNoCopy())[0] == 0x00ff8040u);
        CHECK(a.head->string("BigSurfHeadFormat") == "format=l10r switches=1 failed=0");
        auto head = flipTo(0, done); CHECK(a.flip(head) == 0 && a.d.flipFormat == kBsxeKmsFormatL10R);
        a.d.latch(mockMachTime());
        // back: the old buffer, off the plane, takes the 'BGRA' frame
        CHECK(copyOf(bgra, bsaccel::kBGRA) == 0 && a.d.shown == first && a.d.shownFormat == kBsxeKmsFormatBGRA);
        a.d.setModeError = -EINVAL;
        CHECK(copyOf(l10r, bsaccel::kL10R) != 0 && a.d.shown == first && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->string("BigSurfHeadFormat") == "format=BGRA switches=2 failed=1");
        a.d.setModeError = 0;
        CHECK(copyOf(l10r, bsaccel::kL10R) == 0 && a.d.shownFormat == kBsxeKmsFormatL10R);
        // currentAlias at depth 0 records the depth; it does not undo the switch
        const unsigned now = a.d.setModeFormats;
        CHECK(a.head->setDisplayMode(KmsHead::currentAlias, 0) == 0 && a.d.setModeFormats == now);
        // depth 1 (bigsurf-depth10): an 'l10r' head buffer, a 'BGRA' copy refused as in X5b-2
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 1) == 0 && a.d.shownFormat == kBsxeKmsFormatL10R);
        CHECK(copyOf(bgra, bsaccel::kBGRA) == kIOReturnUnsupported && copyOf(l10r, bsaccel::kL10R) == 0);
        // a mode set at depth 0: a new 'BGRA' head buffer
        CHECK(a.head->setDisplayMode(idOf(a.d, 1), 0) == 0 && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->string("BigSurfHeadFormat") == "format=BGRA switches=3 failed=1");
        a.end();
    });
    // #128 X5b/X6b: a head outside the mask lists no 'l10r' unless bigsurf-depth10 gives it a 30-bit depth.
    test("kms.edr_l10r_mask_selects_the_heads", [] {
        { Slot1 a(true, 0, 0, 5, 0x1); CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 0);
          FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R; CHECK(a.flip(r) == kIOReturnUnsupported); a.end(); }
        mockBootArgs().clear();
        { Slot1 a(true, 0, 0x2); CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 1 && a.fb.number(bsaccel::kScanoutL10rKey) == 0); a.end(); }
        mockBootArgs().clear();
        { Slot1 a(true, 0, 0, 4, 0x2);   // contract 4: 'BGRA' only
          FlipDone done; auto r = flipTo(0x8000000, done); r.format = bsaccel::kL10R; CHECK(a.flip(r) == kIOReturnUnsupported);
          std::vector<uint32_t> frame(2880 * 1920, 0u); OSSymbol copy(bsaccel::kCopySelector);
          bsaccel::CopyRequest c{bsaccel::kCopyVersion, bsaccel::kL10R, frame.data(), frame.size() * 4, 2880, 1920, 11520};
          CHECK(a.head->callPlatformFunction(&copy, false, &c, nullptr, nullptr, nullptr) == kIOReturnUnsupported); a.end(); }
    });
    // #128 X6: the HDR10 test sink. Each mode has a twin with the same timing and dynamicRange HDR10, as
    // CoreDisplay's FindIOModeIDForIODynamicRange needs; IOFBTimingRange offers HDR10; the EDID carries the CTA
    // HDR static metadata block with ST 2084.
    test("kms.x6_hdr_test_head_lists_hdr10_twins", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
        mockBootArgs()["bigsurf-hdr-test"] = 1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); auto head = heads[0];
        CHECK(head->string("BigSurfHeadExperiment") == "hdr10");
        const IODisplayModeID sdr = listedId(*head, 0), hdr = listedId(*head, 1);
        CHECK((modeList(*head) == std::vector<IODisplayModeID>{sdr, hdr}));
        IOTimingInformation a{}, b{};
        CHECK(head->getTimingInfoForDisplayMode(sdr, &a) == 0 && head->getTimingInfoForDisplayMode(hdr, &b) == 0);
        const auto &da = a.detailedInfo.v2, &db = b.detailedInfo.v2;
        CHECK(da.dynamicRange == kIODynamicRangeSDR && db.dynamicRange == kIODynamicRangeHDR10);
        CHECK(da.colorimetry == kIOColorimetryNativeRGB && db.colorimetry == kIOColorimetryBT2020);
        CHECK(da.pixelEncoding == kIOPixelEncodingRGB444 && db.pixelEncoding == kIOPixelEncodingRGB444);
        CHECK(da.bitsPerColorComponent == kIOBitsPerColorComponent10 && db.bitsPerColorComponent == kIOBitsPerColorComponent10);
        // Everything but colorimetry and dynamicRange (bytes 0x8c-0x8f of the V2 record) is equal.
        IOTimingInformation a2 = a, b2 = b;
        a2.detailedInfo.v2.colorimetry = b2.detailedInfo.v2.colorimetry = 0;
        a2.detailedInfo.v2.dynamicRange = b2.detailedInfo.v2.dynamicRange = 0;
        CHECK(memcmp(&a2, &b2, sizeof(a2)) == 0 && da.pixelClock == 148500000 && da.horizontalActive == 1920);
        IODisplayModeInformation ia{}, ib{};
        CHECK(head->getInformationForDisplayMode(sdr, &ia) == 0 && head->getInformationForDisplayMode(hdr, &ib) == 0);
        CHECK((ia.flags & kDisplayModeNativeFlag) && (ia.flags & kDisplayModeDefaultFlag) && ia.maxDepthIndex == 1);
        CHECK(!(ib.flags & kDisplayModeNativeFlag) && !(ib.flags & kDisplayModeDefaultFlag) && ib.maxDepthIndex == 1);
        CHECK(ia.nominalWidth == ib.nominalWidth && ia.refreshRate == ib.refreshRate);
        auto range = dynamic_cast<OSData *>(head->getProperty(kIOFBTimingRangeKey));
        CHECK(range && range->getLength() == sizeof(IODisplayTimingRangeV2));
        IODisplayTimingRangeV2 r{}; memcpy(&r, range->getBytesNoCopy(), sizeof(r));
        CHECK(r.version == kIOTimingRangeV2 && r.minPixelClock == 148500000 && r.maxPixelClock == 148500000);
        CHECK(reinterpret_cast<const uint8_t *>(range->getBytesNoCopy())[0xea] & kIODynamicRangeHDR10);
        CHECK(r.supportedColorimetryModes & kIOColorimetryBT2020 && r.supportedPixelEncoding == kIOPixelEncodingRGB444);
        CHECK(r.maxHorizontalTotal == 2200 && r.maxVerticalTotal == 1125 && r.minVerticalActiveClocks == 1080);
        // EDID: product 3 with one CTA block (VIC 16, BT2020RGB, HDR static metadata: SDR + ST 2084, type 1).
        UInt8 base[128], cta[128]; IOByteCount n = 128, m = 128; uint8_t sa = 0, sb = 0;
        CHECK(head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, base, &n) == 0 && head->getDDCBlock(0, 2, kIODDCBlockTypeEDID, 0, cta, &m) == 0);
        for (unsigned i = 0; i < 128; ++i) { sa = uint8_t(sa + base[i]); sb = uint8_t(sb + cta[i]); }
        CHECK(sa == 0 && sb == 0 && base[10] == 0x03 && base[20] == 0xb5 && base[126] == 1);
        CHECK(cta[0] == 0x02 && cta[1] == 0x03 && cta[2] == 17 && cta[4] == 0x41 && cta[5] == 0x90);
        CHECK(cta[6] == 0xe3 && cta[7] == 0x05 && cta[8] == 0x80);
        CHECK(cta[10] == 0xe6 && cta[11] == 0x06 && cta[12] == 0x05 && cta[13] == 0x01);
        // WindowServer may set the twin at depth 1; the head reports it.
        IODisplayModeID mode = 0; IOIndex depth = -1;
        CHECK(head->setDisplayMode(hdr, 1) == 0 && head->getCurrentDisplayMode(&mode, &depth) == 0 && mode == hdr && depth == 1);
        CHECK(head->getTimingInfoForDisplayMode(KmsHead::currentAlias, &b2) == 0 && b2.detailedInfo.v2.dynamicRange == kIODynamicRangeHDR10);
        CHECK(head->string("BigSurfTestModeSets") == "n=1 " + hex(unsigned(hdr)) + "/1:0x0");
        fb.stop(&s.gfx); fb.free();
    });
    // VRR plan item 2: vrr-probe's decoder on the HDR test head's IOFBTimingRange (testRange of the 1080p60 test
    // mode): separate syncs only, no kIORangeSupportsVRR, one fixed frame rate and vertical blanking.
    test("kms.vrr_probe_decodes_hdr_test_head_range", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
        mockBootArgs()["bigsurf-hdr-test"] = 1;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); auto head = heads[0];
        auto range = dynamic_cast<OSData *>(head->getProperty(kIOFBTimingRangeKey));
        CHECK(range != nullptr);
        BsTimingRange r{};
        CHECK(range && bsDecodeTimingRange(range->getBytesNoCopy(), range->getLength(), &r) == 1);
        CHECK(r.version == kIOTimingRangeV2 && r.supportedSyncFlags == kIORangeSupportsSeparateSyncs && !r.vrr);
        CHECK(!(r.supportedSyncFlags & kIORangeSupportsVRR));
        CHECK(r.minFrameRate == 60 && r.maxFrameRate == 60);
        CHECK(r.minVerticalBlanking == 45 && r.maxVerticalBlanking == 45);
        CHECK(r.minVerticalActive == 1080 && r.maxVerticalActive == 1080 && r.maxVerticalTotal == 1125);
        CHECK(r.minPixelClock == 148500000 && r.maxPixelClock == 148500000 && r.minLineRate == r.maxLineRate);
        CHECK(r.supportedDynamicRangeModes == (kIODynamicRangeSDR | kIODynamicRangeHDR10));
        CHECK(range && bsDecodeTimingRange(range->getBytesNoCopy(), kBsRangeDecodedLength - 1, &r) == 0);
        fb.stop(&s.gfx); fb.free();
    });
    // #838 VRR6: the panel's 120 Hz mode gets a VRR twin only with bigsurf-vrr's offer and a capable sink; #968: a
    // joined mode competes only with joined modes, so the 60 Hz mode on one pipe keeps its own twin beside it; the
    // fixed modes stay as they are. panelSink's 120 Hz timing: 711 MHz, htotal 3000,
    // vtotal 1975, so the extension to 30 Hz is floor(711e6 / (3000 x 30)) - 1975 = 5925.
    test("kms.vrr_twin_listed_only_when_offered_and_capable_per_pipe_class", [] {
        const uint32_t range = kBsxeKmsVrrCapable | 30 | 120 << 12;
        auto listed = [](KmsDouble &d, bool offer) {
            DeadClient c; KmsHead kms; CHECK(kms.init(c.client()));
            kms.setVrrOffer(offer);
            CHECK(kms.bind(&d, 0, nullptr, 0) == kIOReturnSuccess);
            std::vector<IODisplayModeID> ids(kms.modeCount());
            CHECK(kms.modes(ids.data()) == kIOReturnSuccess);
            IOTimingInformation t{}; IODisplayTimingRangeV2 r{};
            const bool twinTiming = kms.timing(idOf(d, 0, true), &t) == kIOReturnSuccess, ranged = kms.vrrRange(r);
            CHECK(twinTiming == (std::find(ids.begin(), ids.end(), idOf(d, 0, true)) != ids.end()) &&
                  ranged == (ids.size() > 2));
            kms.unbind(); kms.free();
            return ids;
        };
        KmsDouble panel; panelSink(panel);
        const std::vector<IODisplayModeID> fixed{idOf(panel, 0), idOf(panel, 1)};
        { KmsDouble d; panelSink(d); CHECK(listed(d, true) == fixed); }                    // not capable
        { KmsDouble d; panelSink(d); d.live.vrr = range; CHECK(listed(d, false) == fixed); } // no bigsurf-vrr
        { KmsDouble d; panelSink(d); d.live.vrr = range; d.live.modes[0].flags |= kBsxeKmsModeJoined;  // #968: both
          CHECK((listed(d, true) == std::vector<IODisplayModeID>{idOf(d, 0), idOf(d, 1),  // classes
                                                                 idOf(d, 0, true), idOf(d, 1, true)})); }
        { KmsDouble d; panelSink(d); d.live.vrr = kBsxeKmsVrrCapable | 30 | 60 << 12;       // no mode at the maximum
          CHECK((listed(d, true) == std::vector<IODisplayModeID>{idOf(d, 0), idOf(d, 1),
                                                                 idOf(d, 1, true)})); }
        KmsDouble d; panelSink(d); d.live.vrr = range;
        CHECK((listed(d, true) == std::vector<IODisplayModeID>{idOf(d, 0), idOf(d, 1), idOf(d, 0, true)}));
        DeadClient c; KmsHead kms; CHECK(kms.init(c.client())); kms.setVrrOffer(true);
        CHECK(kms.bind(&d, 0, nullptr, 0) == kIOReturnSuccess);
        IOTimingInformation twin{}, base{};
        CHECK(kms.timing(idOf(d, 0, true), &twin) == 0 && kms.timing(idOf(d, 0), &base) == 0);
        CHECK(twin.detailedInfo.v2.verticalBlankingExtension == 5925 && twin.detailedInfo.v2.dynamicRange == kIODynamicRangeSDR);
        CHECK(base.detailedInfo.v2.verticalBlankingExtension == 0 && base.detailedInfo.v2.dynamicRange == 0);
        twin.detailedInfo.v2.verticalBlankingExtension = 0; twin.detailedInfo.v2.dynamicRange = 0;
        CHECK(!memcmp(&twin, &base, sizeof twin));   // otherwise the 120 Hz timing itself
        CHECK(kms.timing(idOf(d, 1, true), &twin) == kIOReturnBadArgument);   // the 60 Hz mode has none
        IOOptionBits flags = 0;
        CHECK(kms.connectFlags(idOf(d, 0), &flags) == 0 && (flags & kDisplayModeDefaultFlag));
        CHECK(kms.connectFlags(idOf(d, 0, true), &flags) == 0 && flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag));
        IODisplayModeInformation a{}, b{};
        CHECK(kms.information(idOf(d, 0, true), &a) == 0 && kms.information(idOf(d, 0), &b) == 0 && !memcmp(&a, &b, sizeof a));
        IODisplayTimingRangeV2 r{};
        CHECK(kms.vrrRange(r));
        uint32_t at34 = 0; memcpy(&at34, reinterpret_cast<const uint8_t *>(&r) + 0x34, 4);
        CHECK(offsetof(IODisplayTimingRangeV2, supportedSyncFlags) == 0x34 && (at34 & kIORangeSupportsVRR));
        BsTimingRange decoded{};
        CHECK(bsDecodeTimingRange(&r, sizeof r, &decoded) == 1 && decoded.vrr && decoded.minFrameRate == 30 &&
              decoded.maxFrameRate == 120 && decoded.maxVerticalTotal == 1975 + 5925 &&
              decoded.minVerticalBlanking == 55 && decoded.maxVerticalBlanking == 55 + 5925 &&
              decoded.supportedDynamicRangeModes == kIODynamicRangeSDR);
        kms.free();
    });
    // #838: selecting the twin asks the bridge for VRR on the same timing (the request's VRR bit) and is the current
    // mode; a fixed mode, a disable or an unbind turns it off; a refused twin leaves the current mode alone.
    // #1043, BigSurfIntelFramebuffer on a version-9 bridge: IOFBScalerInfo is published, and CoreDisplay's scaled
    // timings (a listed timing with horizontalScaled x verticalScaled) go through validateDetailedTiming and
    // setDetailedTimings and are then answered and set under the IDs CoreDisplay chose. The head buffer of such a
    // mode is its own allocation of the scaled size, handed to the bridge's setModeSource and served as the aperture.
    test("kms.panel_scaled_modes_follow_coredisplay_detailed_timings", [] {
        Slot0 a(-ENODEV, 0, 0, 0, 9);
        auto published = dynamic_cast<OSData *>(a.fb.getProperty(kIOFBScalerInfoKey));
        CHECK(published && published->getLength() == sizeof(IODisplayScalerInformation));
        if (published) {
            const auto *si = static_cast<const IODisplayScalerInformation *>(published->getBytesNoCopy());
            CHECK(si->maxHorizontalPixels == 3840 && si->maxVerticalPixels == 2560 &&
                  si->scalerFeatures == (kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels));
        }
        const IODisplayModeID listed = idOf(a.d, 0);
        IODisplayModeInformation native{};
        CHECK(a.fb.getInformationForDisplayMode(listed, &native) == 0);
        auto request = [&](IODisplayModeID base, uint32_t w, uint32_t h, IODisplayModeID id = 0) {
            IOFBDisplayModeDescription desc{};
            IOTimingInformation listedTiming{};   // IOFBDisplayModeDescription is packed to 4 bytes; filled aligned, copied in
            CHECK(a.fb.getTimingInfoForDisplayMode(base, &listedTiming) == 0);
            memcpy(&desc.timingInfo, &listedTiming, sizeof(listedTiming));
            desc.timingInfo.flags |= kIOScalingInfoValid;
            desc.timingInfo.detailedInfo.v2.horizontalScaled = w; desc.timingInfo.detailedInfo.v2.verticalScaled = h;
            desc.timingInfo.detailedInfo.v2.__reservedA[0] = uint32_t(id);
            return desc;
        };
        auto desc = request(listed, 3840, 2560);
        CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnSuccess);
        CHECK(desc.info.nominalWidth == 3840 && desc.info.nominalHeight == 2560 && desc.info.refreshRate == native.refreshRate &&
              desc.info.flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag) && desc.info.imageWidth == native.imageWidth);
        auto v2 = request(listed, 2560, 1706).timingInfo.detailedInfo.v2;   // the bare V2 form, 1280x853 HiDPI
        CHECK(a.fb.validateDetailedTiming(&v2, sizeof(v2)) == kIOReturnSuccess);
        // Refused as IOFramebuffer refuses every timing: the listed timing unscaled or at its own size, another
        // aspect ratio, a size over the limit, a rotation, an inset, and a timing the panel does not list.
        desc = request(listed, 0, 0);         CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 2880, 1920);   CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 1024, 768);    CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 4096, 2731);   CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 3840, 2560); desc.timingInfo.detailedInfo.v2.scalerFlags = kIOScaleRotate90;
        CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 3840, 2560); desc.timingInfo.detailedInfo.v2.horizontalScaledInset = 8;
        CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        desc = request(listed, 3840, 2560); desc.timingInfo.detailedInfo.v2.pixelClock += 1000000;
        CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        CHECK(a.fb.validateDetailedTiming(&desc, 12) == kIOReturnBadArgument);

        const IODisplayModeID big = IODisplayModeID(0x80003000), small = IODisplayModeID(0x80003001),
                              odd = IODisplayModeID(0x80003002);
        auto list = [&](std::initializer_list<IOFBDisplayModeDescription> entries) {
            OSArray *array = OSArray::withCapacity(4);
            for (const auto &e : entries) {
                OSData *data = OSData::withBytes(&e.timingInfo.detailedInfo.v2, sizeof(e.timingInfo.detailedInfo.v2));
                array->setObject(data); data->release();
            }
            const IOReturn rc = a.fb.setDetailedTimings(array);
            array->release();
            return rc;
        };
        CHECK(list({request(listed, 3840, 2560, big), request(listed, 2560, 1706, small), request(listed, 1024, 768, odd)}) == 0);
        IODisplayModeInformation info{}; IOPixelInformation pixel{}; IOTimingInformation timing{};
        CHECK(a.fb.getInformationForDisplayMode(big, &info) == 0 && info.nominalWidth == 3840 && info.nominalHeight == 2560 &&
              info.refreshRate == native.refreshRate && info.flags == (kDisplayModeValidFlag | kDisplayModeSafeFlag));
        CHECK(a.fb.getPixelInformation(big, 0, kIOFBSystemAperture, &pixel) == 0 && pixel.activeWidth == 3840 &&
              pixel.activeHeight == 2560 && pixel.bytesPerRow == 3840 * 4);
        CHECK(a.fb.getTimingInfoForDisplayMode(big, &timing) == 0 && (timing.flags & kIOScalingInfoValid) &&
              timing.detailedInfo.v2.horizontalScaled == 3840 && timing.detailedInfo.v2.verticalScaled == 2560 &&
              timing.detailedInfo.v2.horizontalActive == 2880 && timing.detailedInfo.v2.__reservedA[0] == uint32_t(big));
        CHECK(a.fb.getInformationForDisplayMode(small, &info) == 0 && info.nominalWidth == 2560 && info.nominalHeight == 1706);
        CHECK(a.fb.getInformationForDisplayMode(odd, &info) != 0);   // the refused entry was not kept
        CHECK(a.fb.getDisplayModeCount() == 2);                      // the driver's own list is unchanged
        // The listed mode is untouched: its size, flags and timing as without scaled modes.
        CHECK(a.fb.getInformationForDisplayMode(listed, &info) == 0 && info.nominalWidth == 2880 && info.flags == native.flags);
        CHECK(a.fb.getTimingInfoForDisplayMode(listed, &timing) == 0 && !(timing.flags & kIOScalingInfoValid) &&
              timing.detailedInfo.v2.horizontalScaled == 0);

        uintptr_t hardware = 0;
        CHECK(a.fb.getAttribute(kIOHardwareCursorAttribute, &hardware) == 0 && hardware == 1);
        // The cursor as IOFramebuffer hands it over in the listed mode: a 4x4 opaque image, shown at 100,60.
        MockCursorImage arrow; arrow.width = arrow.height = 4; arrow.pixels.assign(16, 0xffffffff);
        CHECK(a.fb.setCursorImage(&arrow) == 0 && a.fb.setCursorState(100, 60, true) == 0);
        CHECK(a.d.cursorUploads == 1 && a.d.cursorVisible && a.d.cursorX == 100 && a.d.cursorY == 60);
        CHECK(a.d.cursorPixels[3] == 0xffffffff && a.d.cursorPixels[3 * 64 + 3] == 0xffffffff && a.d.cursorPixels[4] == 0);
        IODeviceMemory *ram = a.fb.getApertureRange(kIOFBSystemAperture);
        CHECK(a.fb.setDisplayMode(big, 0) == kIOReturnSuccess);
        CHECK(a.d.setModeSources == 1 && a.d.sourceWidth == 3840 && a.d.sourceHeight == 2560 && a.d.current == 0 &&
              a.d.lastSetPitch == 3840 * 4 && a.d.shown && a.d.shown != ram);
        IODisplayModeID mode = 0; IOIndex depth = 9;
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == big && depth == 0);
        IODeviceMemory *aperture = a.fb.getApertureRange(kIOFBSystemAperture);
        CHECK(aperture && static_cast<void *>(aperture) == a.d.shown && aperture->getLength() >= uint64_t(3840) * 4 * 2560);
        if (aperture) aperture->release();
        CHECK(a.fb.getInformationForDisplayMode(KmsHead::currentAlias, &info) == 0 && info.nominalWidth == 3840);
        // The cursor plane stays in use over the 3840x2560 buffer. It sits in the mode's 2880x1920 pixels, so the
        // mode set leaves the same image on it at 3/4 size (4x4 becomes 3x3), hidden until IOFramebuffer gives the
        // position in the new buffer; positions then arrive in buffer pixels and reach the plane at 3/4, rounded
        // down on both sides of zero.
        CHECK(a.fb.getAttribute(kIOHardwareCursorAttribute, &hardware) == 0 && hardware == 1);
        CHECK(a.d.cursorUploads == 2 && a.d.cursorSize == 64 && !a.d.cursorVisible);
        CHECK(a.d.cursorPixels[0] == 0xffffffff && a.d.cursorPixels[2 * 64 + 2] == 0xffffffff);
        CHECK(a.d.cursorPixels[3] == 0 && a.d.cursorPixels[3 * 64] == 0);
        CHECK(a.fb.setCursorState(1000, 600, true) == 0 && a.d.cursorVisible && a.d.cursorX == 750 && a.d.cursorY == 450);
        CHECK(a.fb.setCursorState(-9, -12, true) == 0 && a.d.cursorX == -7 && a.d.cursorY == -9);
        // A new image while the scaled mode is lit: 8x4 becomes 6x3 and stays shown where it was.
        MockCursorImage beam; beam.width = 8; beam.height = 4; beam.pixels.assign(32, 0xffffffff);
        CHECK(a.fb.setCursorImage(&beam) == 0 && a.d.cursorUploads == 3 && a.d.cursorVisible && a.d.cursorX == -7);
        CHECK(a.d.cursorPixels[5] == 0xffffffff && a.d.cursorPixels[6] == 0 && a.d.cursorPixels[2 * 64 + 5] == 0xffffffff &&
              a.d.cursorPixels[3 * 64] == 0);
        // CoreDisplay rebuilds its list with new IDs while the mode is lit: the mode is current under its new ID.
        const IODisplayModeID renumbered = IODisplayModeID(0x80004000);
        CHECK(list({request(listed, 3840, 2560, renumbered)}) == 0);
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == renumbered);
        CHECK(a.fb.getInformationForDisplayMode(big, &info) != 0);
        // Linux's plane check refusing the size leaves the lit mode and its buffer as they were.
        CHECK(list({request(listed, 3840, 2560, renumbered), request(listed, 2560, 1706, small)}) == 0);
        a.d.setModeError = -EINVAL;
        CHECK(a.fb.setDisplayMode(small, 0) != kIOReturnSuccess);
        a.d.setModeError = 0;
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == renumbered && a.d.sourceWidth == 3840);
        // Back to the listed mode: the RAM block through setMode, no source size, the hardware cursor again.
        CHECK(a.fb.setDisplayMode(listed, 0) == kIOReturnSuccess);
        CHECK(a.d.sourceWidth == 0 && a.d.shown == ram && a.d.lastSetPitch == 2880 * 4);
        CHECK(a.fb.getCurrentDisplayMode(&mode, &depth) == 0 && mode == listed);
        aperture = a.fb.getApertureRange(kIOFBSystemAperture);
        CHECK(aperture == ram);
        if (aperture) aperture->release();
        CHECK(a.fb.getAttribute(kIOHardwareCursorAttribute, &hardware) == 0 && hardware == 1);
        // The listed mode's plane takes the image at its own size again, and positions unconverted.
        CHECK(a.d.cursorUploads == 4 && !a.d.cursorVisible && a.d.cursorPixels[7] == 0xffffffff &&
              a.d.cursorPixels[3 * 64 + 7] == 0xffffffff && a.d.cursorPixels[8] == 0);
        CHECK(a.fb.setCursorState(1000, 600, true) == 0 && a.d.cursorVisible && a.d.cursorX == 1000 && a.d.cursorY == 600);
        if (ram) ram->release();
        a.end();
    });
    // #1043: a bridge before version 9 cannot scale, so nothing is advertised and every scaled timing is refused,
    // which leaves CoreDisplay's list the driver's own modes.
    test("kms.panel_without_a_scaling_bridge_offers_no_scaled_modes", [] {
        Slot0 a(-ENODEV, 0, 0, 0, 8);
        CHECK(a.d.version == 8 && a.fb.getProperty(kIOFBScalerInfoKey) == nullptr);
        IOFBDisplayModeDescription desc{};
        IOTimingInformation listedTiming{};
        CHECK(a.fb.getTimingInfoForDisplayMode(idOf(a.d, 0), &listedTiming) == 0);
        memcpy(&desc.timingInfo, &listedTiming, sizeof(listedTiming));
        desc.timingInfo.detailedInfo.v2.horizontalScaled = 3840; desc.timingInfo.detailedInfo.v2.verticalScaled = 2560;
        CHECK(a.fb.validateDetailedTiming(&desc, sizeof(desc)) == kIOReturnUnsupported);
        a.end();
    });
    // #1043: KmsHead::setDetailedTimings on the list CoreDisplay sends the panel for a seven-size override: 15 sizes
    // on each of its three bases (60 Hz, 120 Hz, the 120 Hz VRR twin), 45 timings, the twin's last. Every one is
    // kept and resolves; a longer list keeps maxScaled and counts the rest as capped, a refused entry as neither.
    test("kms.panel_keeps_every_scaled_timing_of_a_seven_size_override", [] {
        KmsDouble d; panelSink(d); d.current = 0; d.live.vrr = kBsxeKmsVrrCapable | 30 | 120 << 12; d.maxVersion = 9;
        DeadClient c; KmsHead kms; CHECK(kms.init(c.client())); kms.setVrrOffer(true); kms.setScalerOffer(true);
        CHECK(kms.bind(&d, 0, nullptr, 0) == kIOReturnSuccess && d.version == 9);
        static const uint32_t sizes[15][2] = {
            {1440, 960},                                                                  // half the panel
            {2560, 1706}, {3040, 2026}, {3200, 2134}, {3360, 2240}, {3520, 2346}, {3680, 2454}, {3840, 2560},  // override
            {800, 534}, {1024, 682}, {1280, 854}, {1344, 896}, {1600, 1066}, {1920, 1280}, {2048, 1366}};  // CoreDisplay's
        const IODisplayModeID bases[3] = {idOf(d, 1), idOf(d, 0), idOf(d, 0, true)};
        OSArray *array = OSArray::withCapacity(80);
        uint32_t next = 0x80003000u;
        auto add = [&](IODisplayModeID base, uint32_t w, uint32_t h) {
            IOTimingInformation t{};
            CHECK(kms.timing(base, &t) == 0);
            IODetailedTimingInformationV2 v2 = t.detailedInfo.v2;
            v2.horizontalScaled = w; v2.verticalScaled = h; v2.__reservedA[0] = next++;
            OSData *data = OSData::withBytes(&v2, sizeof(v2));
            array->setObject(data); data->release();
        };
        for (const IODisplayModeID base : bases)
            for (const auto &s : sizes) add(base, s[0], s[1]);
        CHECK(array->getCount() == 45);
        CHECK(kms.setDetailedTimings(array) == kIOReturnSuccess);
        KmsHead::ScaledTally t = kms.scaledTally();
        CHECK(t.sent == 45 && t.kept == 45 && t.capped == 0);
        IODisplayModeInformation info{};
        CHECK(kms.scaledMode(IODisplayModeID(0x8000302cu)) && kms.information(IODisplayModeID(0x8000302cu), &info) == 0 &&
              info.nominalWidth == 2048 && info.nominalHeight == 1366);
        CHECK(kms.information(IODisplayModeID(0x80003025u), &info) == 0 && info.nominalWidth == 3840);   // twin, 1920x1280 2x
        // A refused entry (another aspect ratio) and 20 more accepted ones: 64 kept, one capped, the refusal in neither.
        add(bases[0], 1024, 768);
        for (unsigned i = 0; i < 20; ++i) add(bases[i % 3], sizes[1 + i % 7][0], sizes[1 + i % 7][1]);
        CHECK(kms.setDetailedTimings(array) == kIOReturnSuccess);
        t = kms.scaledTally();
        CHECK(t.sent == 66 && t.kept == KmsHead::maxScaled && t.capped == 66 - 1 - KmsHead::maxScaled);
        CHECK(!kms.scaledMode(IODisplayModeID(next - 1)));
        array->release();
        kms.unbind();
        t = kms.scaledTally();
        CHECK(t.sent == 0 && t.kept == 0 && t.capped == 0);
        kms.free();
    });
    test("kms.vrr_twin_selected_requests_the_enable_and_a_fixed_mode_turns_it_off", [] {
        KmsDouble d; panelSink(d); d.current = 0; d.live.vrr = kBsxeKmsVrrCapable | 30 | 120 << 12; d.rateOnly = true;
        d.version = 3;
        DeadClient c; KmsHead kms; CHECK(kms.init(c.client())); kms.setVrrOffer(true);
        CHECK(kms.bind(&d, 0, nullptr, 0) == kIOReturnSuccess);
        IODisplayModeID mode = 0; bool kept = false;
        CHECK(kms.currentMode(&mode) == 0 && mode == idOf(d, 0));
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0, true), nullptr, 0, &kept) == kIOReturnSuccess);
        CHECK(d.lastRequest == (0 | kBsxeKmsModeVrr) && d.vrrOn && d.current == 0 && kept);
        CHECK(kms.currentMode(&mode) == 0 && mode == idOf(d, 0, true));
        IOTimingInformation t{};
        CHECK(kms.timing(KmsHead::currentAlias, &t) == 0 && t.detailedInfo.v2.verticalBlankingExtension == 5925);
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0), nullptr, 0, &kept) == kIOReturnSuccess);
        CHECK(d.lastRequest == 0 && !d.vrrOn && kms.currentMode(&mode) == 0 && mode == idOf(d, 0));
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0, true), nullptr, 0) == kIOReturnSuccess && d.vrrOn);
        CHECK(kms.setMode(kms.epoch(), idOf(d, 1), nullptr, 0) == kIOReturnSuccess);
        CHECK(d.lastRequest == 1 && !d.vrrOn && kms.currentMode(&mode) == 0 && mode == idOf(d, 1));
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0, true), nullptr, 0) == kIOReturnSuccess);
        CHECK(kms.disable() == kIOReturnSuccess);
        CHECK(kms.setMode(kms.epoch(), idOf(d, 1), nullptr, 0) == kIOReturnSuccess &&
              kms.currentMode(&mode) == 0 && mode == idOf(d, 1));
        // the bridge refuses the twin (-EINVAL: its snapshot no longer offers VRR): the fixed mode stays current
        d.live.vrr = 0;
        CHECK(kms.setMode(kms.epoch(), idOf(d, 0, true), nullptr, 0) == kIOReturnUnsupported);
        CHECK(kms.currentMode(&mode) == 0 && mode == idOf(d, 1));
        kms.unbind(); kms.free();
    });
    // #838: the panel framebuffer under bigsurf-vrr=1 lists the twin and publishes its IOFBTimingRange; without the
    // argument (the same capable snapshot) it lists and publishes as before.
    test("kms.vrr_panel_framebuffer_publishes_the_range_only_with_bigsurf_vrr", [] {
        for (int arg : {0, 1}) {
            Surface s; withLargeRamBlock(s); withPanel(s);
            if (arg) mockBootArgs()["bigsurf-vrr"] = 1;
            KmsDouble d; panelSink(d); d.current = 0; d.live.vrr = kBsxeKmsVrrCapable | 30 | 120 << 12;
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
            CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
            CHECK(fb.getDisplayModeCount() == IOItemCount(2 + arg));
            auto range = dynamic_cast<OSData *>(fb.getProperty(kIOFBTimingRangeKey));
            CHECK((range != nullptr) == bool(arg));
            BsTimingRange r{};
            if (range) CHECK(bsDecodeTimingRange(range->getBytesNoCopy(), range->getLength(), &r) == 1 && r.vrr);
            IOTimingInformation t{};
            CHECK((fb.getTimingInfoForDisplayMode(idOf(d, 0, true), &t) == kIOReturnSuccess) == bool(arg));
            fb.stop(&s.gfx); fb.free();
        }
    });
    // #128 X6 variant 2: the same HDR10 sink under the Studio Display XDR's identity (0610:ae42), three EDID blocks
    // (base with the 1080p preferred timing and no serial, CTA colorimetry + HDR static metadata, DisplayID without
    // tiles), every block's checksum and the DisplayID section's checksum valid.
    test("kms.x6_apple_xdr_test_head_takes_the_xdr_identity", [] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
        mockBootArgs()["bigsurf-hdr-test"] = 2;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto heads = headsOf(s); CHECK(heads.size() == 1); auto head = heads[0];
        CHECK(head->string("BigSurfHeadExperiment") == "apple-xdr" && head->getProperty(kIOFBTimingRangeKey));
        CHECK((modeList(*head) == std::vector<IODisplayModeID>{listedId(*head, 0), listedId(*head, 1)}));
        UInt8 block[3][128];
        for (unsigned i = 0; i < 3; ++i) {
            IOByteCount n = 128; uint8_t sum = 0;
            CHECK(head->getDDCBlock(0, i + 1, kIODDCBlockTypeEDID, 0, block[i], &n) == 0);
            for (auto byte : block[i]) sum = uint8_t(sum + byte);
            CHECK(sum == 0);
        }
        IOByteCount n = 128; UInt8 none[128];
        CHECK(head->getDDCBlock(0, 4, kIODDCBlockTypeEDID, 0, none, &n) == kIOReturnBadArgument);
        const UInt8 *b = block[0], *c = block[1], *x = block[2];
        CHECK(b[8] == 0x06 && b[9] == 0x10 && b[10] == 0x42 && b[11] == 0xae && b[126] == 2);
        CHECK(!b[12] && !b[13] && !b[14] && !b[15]);
        CHECK(b[54] == 0x02 && b[55] == 0x3a && b[56] == 0x80 && b[58] == 0x71 && b[72 + 3] == 0x10);
        CHECK(std::string(reinterpret_cast<const char *>(b + 113), 10) == "Studio XDR");
        CHECK(c[0] == 0x02 && c[2] == 15 && c[4] == 0xe3 && c[8] == 0xe6 && c[10] == 0x05 && c[12] == 0xab);
        CHECK(x[0] == 0x70 && x[5] == 0x29 && std::string(reinterpret_cast<const char *>(x + 8), 16) == "BigSurfXDRTest01");
        uint8_t section = 0;
        for (unsigned i = 1; i < 5u + x[2] + 1; ++i) section = uint8_t(section + x[i]);
        CHECK(section == 0);
        bool tiled = false;
        for (unsigned i = 5; i < 5u + x[2]; i += 3u + x[i + 2]) tiled = tiled || x[i] == 0x12;
        CHECK(!tiled);
        fb.stop(&s.gfx); fb.free();
    });
    // #128 X6d: Apple's SDP DisplayID block (EdrVsdb.hpp), decoded with CoreDisplay's formula (PLAN-edr.md 1.2).
    struct Sdp { double minNits, maxNits, maxDim, minDim, minContrast, maxContrast; };
    auto lum = [](const uint8_t *p) {
        const unsigned e = p[1] >> 4, m = unsigned(p[1] & 15) << 8 | p[0];
        return e ? (1.0 + m / 4096.0) * std::ldexp(1.0, int(e) - 4) : m / 4096.0 * 0.125;
    };
    // The one tag-0x7e Apple type-5 version-1 SDP-type-1 block of a DisplayID extension, decoded; false when none.
    auto findSdp = [lum](const uint8_t *x, Sdp &out) {
        for (unsigned i = 5; i + 3 <= 5u + x[2] && (x[i] || x[i + 2]); i += 3u + x[i + 2]) {
            const uint8_t *b = x + i;
            if (b[0] != 0x7e || b[1] != 0 || b[2] < 7 || b[3] != 0x00 || b[4] != 0x10 || b[5] != 0xfa || b[6] != 5 ||
                b[7] != 1 || b[8] != 1) continue;
            out = Sdp{lum(b + 9), lum(b + 11), b[13] / 255.0, b[14] / 255.0, lum(b + 15), lum(b + 17)};
            return b[2] == 16;
        }
        return false;
    };
    auto sums = [](const uint8_t *x) {   // the EDID block checksum and the DisplayID section checksum
        uint8_t block = 0, section = 0;
        for (unsigned i = 0; i < 128; ++i) block = uint8_t(block + x[i]);
        for (unsigned i = 1; i < 5u + x[2] + 1; ++i) section = uint8_t(section + x[i]);
        return block == 0 && section == 0;
    };
    // The XDR test head's EDID (bigsurf-hdr-test=2), and the same with the DisplayID section padded to 121 bytes as
    // the real XDR's is (b45 x1a.edid-slot1.bin block 2: 96 bytes used, zero padding, checksum at byte 126).
    auto xdrEdid = [](bool padded) {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
        mockBootArgs()["bigsurf-hdr-test"] = 2;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        std::vector<uint8_t> e(384);
        for (unsigned i = 0; i < 3; ++i) { IOByteCount n = 128; CHECK(headsOf(s)[0]->getDDCBlock(0, i + 1, kIODDCBlockTypeEDID, 0, e.data() + 128 * i, &n) == 0); }
        fb.stop(&s.gfx); fb.free(); mockBootArgs().clear();
        if (padded) {
            uint8_t *x = e.data() + 256;
            for (unsigned i = 5u + x[2]; i < 127; ++i) x[i] = 0;
            x[2] = 121; uint8_t sec = 0; for (unsigned i = 1; i < 126; ++i) sec = uint8_t(sec + x[i]); x[126] = uint8_t(0x100 - sec);
            uint8_t blk = 0; for (unsigned i = 0; i < 127; ++i) blk = uint8_t(blk + x[i]); x[127] = uint8_t(0x100 - blk);
        }
        return e;
    };
    auto setNativeSdpType = [](std::vector<uint8_t> &e, uint8_t type) {
        uint8_t *x = e.data() + 256;
        bool found = false;
        for (unsigned i = 5; i + 9 <= 5u + x[2]; i += 3u + x[i + 2]) {
            if (x[i] == 0x7f && x[i + 1] == 0 && x[i + 2] >= 6 && edrvsdb::appleOui(x + i + 3) &&
                x[i + 6] == 5 && x[i + 7] == 1) {
                x[i + 8] = type;
                found = true;
                break;
            }
        }
        CHECK(found);
        x[5 + x[2]] = 0;
        x[127] = 0;
        uint8_t section = 0;
        for (unsigned i = 1; i < 5u + x[2]; ++i) section = uint8_t(section + x[i]);
        x[5 + x[2]] = uint8_t(0x100 - section);
        uint8_t block = 0;
        for (unsigned i = 0; i < 127; ++i) block = uint8_t(block + x[i]);
        x[127] = uint8_t(0x100 - block);
    };
    test("kms.x6d_native_type_2_blocks_type_1_injection", [findSdp, sums, xdrEdid, setNativeSdpType] {
        for (bool padded : {false, true}) {
            std::vector<uint8_t> e = xdrEdid(padded), before = e;
            CHECK(sums(e.data() + 256));
            CHECK(!edrvsdb::add(e.data(), 384, 600));
            CHECK(e == before);

            setNativeSdpType(e, 0);
            before = e;
            const unsigned usedBefore = padded ? 121u : e[258];
            CHECK(edrvsdb::add(e.data(), 384, 600));
            CHECK(std::equal(e.begin(), e.begin() + 256, before.begin()));
            const uint8_t *x = e.data() + 256;
            CHECK(sums(x) && x[2] == (padded ? 121u : usedBefore + 19u) && x[0] == 0x70);
            CHECK(std::equal(e.begin() + 261, e.begin() + 261 + 71, before.begin() + 261));
            Sdp sdp{}; CHECK(findSdp(x, sdp));
            CHECK(sdp.minNits == 4 && sdp.maxNits == 600 && sdp.maxDim == 1.0 && std::fabs(sdp.minDim - 0.33) < 0.003 &&
                  sdp.minContrast == 1.0 && sdp.maxContrast == 1.0);
            CHECK(!edrvsdb::add(e.data(), 384, 600));
        }
        std::vector<uint8_t> e = xdrEdid(true); setNativeSdpType(e, 0);
        CHECK(edrvsdb::add(e.data(), 384, 2000)); Sdp sdp{}; CHECK(findSdp(e.data() + 256, sdp) && sdp.maxNits == 2000);
        e = xdrEdid(true); setNativeSdpType(e, 0); CHECK(edrvsdb::add(e.data(), 384, 4095));
        CHECK(findSdp(e.data() + 256, sdp) && sdp.maxNits > 4094 && sdp.maxNits < 4096);
        // Refused: another vendor; no Apple type-5 block; a section without room.
        e = xdrEdid(true); e[9] = 0x11; CHECK(!edrvsdb::add(e.data(), 384, 600));
        e = xdrEdid(false); { uint8_t *x = e.data() + 256; for (unsigned i = 5; i < 5u + x[2]; i += 3u + x[i + 2]) if (x[i] == 0x7f && x[i + 6] == 5) x[i + 6] = 6; }
        CHECK(!edrvsdb::add(e.data(), 384, 600));
        e = xdrEdid(true); setNativeSdpType(e, 0); { uint8_t *x = e.data() + 256; x[5 + 71] = 0x20; x[5 + 73] = 30; std::memset(x + 5 + 74, 1, 30); }
        CHECK(!edrvsdb::add(e.data(), 384, 600));
        CHECK(edrvsdb::maxNitsFromSwitch(1) == 600 && edrvsdb::maxNitsFromSwitch(2000) == 2000 && !edrvsdb::maxNitsFromSwitch(2) &&
              !edrvsdb::maxNitsFromSwitch(0) && !edrvsdb::maxNitsFromSwitch(5000));
    });
    // The test XDR carries its native type-2 declaration; the opt-in switch reports it and leaves the EDID unchanged.
    test("kms.x6d_hdr_test_3_preserves_the_xdr_type_2_declaration", [findSdp, sums] {
        Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1; mockBootArgs()["bigsurf-hdr-test"] = 3;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        auto head = headsOf(s)[0];
        CHECK(head->string("BigSurfHeadExperiment") == "apple-xdr-sdp" && head->string("BigSurfEDRVSDB") == "native-type-2 max=600");
        UInt8 b[128], x[128]; IOByteCount n = 128;
        CHECK(head->getDDCBlock(0, 1, kIODDCBlockTypeEDID, 0, b, &n) == 0 && b[10] == 0x42 && b[11] == 0xae && b[126] == 2);
        n = 128; CHECK(head->getDDCBlock(0, 3, kIODDCBlockTypeEDID, 0, x, &n) == 0 && sums(x));
        CHECK(std::string(reinterpret_cast<const char *>(x + 8), 16) == "BigSurfXDRTest01");
        Sdp sdp{}; CHECK(!findSdp(x, sdp));
        fb.stop(&s.gfx); fb.free();
    });
    // A native Apple SDP declaration wins over the opt-in synthetic type-1 block. A legacy Apple type-5 block with
    // no declared SDP type still gets the type-1 block; the bridge's snapshot stays byte-for-byte native in both cases.
    test("kms.x6d_real_head_preserves_native_sdp_type", [findSdp, xdrEdid, setNativeSdpType] {
        for (uint8_t nativeType : {uint8_t(2), uint8_t(0)}) for (int vsdb : {0, 1}) {
            std::vector<uint8_t> sink = xdrEdid(true); setNativeSdpType(sink, nativeType);
            Surface s; KmsDouble d; BigSurfIntelFramebuffer fb;
            mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-edid"] = 1;
            if (vsdb) mockBootArgs()["bigsurf-edr-vsdb"] = vsdb;
            dpSink(d); d.live.edidBytes = 384; std::memcpy(d.live.edid, sink.data(), 384);
            CHECK(fb.start(&s.gfx)); auto head = headsOf(s)[0];
            CHECK(head->callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
            UInt8 x[128]; IOByteCount n = 128; Sdp sdp{};
            CHECK(head->getDDCBlock(0, 3, kIODDCBlockTypeEDID, 0, x, &n) == 0);
            const bool synthetic = nativeType == 0 && vsdb == 1;
            CHECK(findSdp(x, sdp) == synthetic);
            CHECK(synthetic || !std::memcmp(x, sink.data() + 256, 128));
            CHECK(!std::memcmp(d.live.edid, sink.data(), 384));
            CHECK((head->getProperty("BigSurfEDRVSDB") != nullptr) == (vsdb == 1));
            fb.stop(&s.gfx); fb.free(); mockBootArgs().clear();
        }
    });
    // The framebuffer forwards the Intel type-1 packet only when its served EDID declares type 1. Native type 2 and
    // a head with no declaration refuse it before the bridge; the bridge ABI itself remains version-gated.
    test("kms.x6e_edr_sdp_selector_requires_a_type_1_declaration", [xdrEdid, setNativeSdpType] {
        OSSymbol sel(bsaccel::kEdrSdpSelector);
        bsaccel::EdrSdpRequest r{bsaccel::kEdrSdpRequestVersion, {0, 0x04, 0x20, 0, 0x10, 0x08, 0xff}};
        for (uint8_t nativeType : {uint8_t(2), uint8_t(0)}) {
            std::vector<uint8_t> sink = xdrEdid(true); setNativeSdpType(sink, nativeType);
            Surface s; KmsDouble d; BigSurfIntelFramebuffer fb;
            mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-edid"] = 1; mockBootArgs()["bigsurf-edr-vsdb"] = 1;
            dpSink(d); d.live.edidBytes = 384; std::memcpy(d.live.edid, sink.data(), 384);
            CHECK(fb.start(&s.gfx)); auto head = headsOf(s)[0];
            CHECK(head->callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
            const IOReturn expected = nativeType == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
            CHECK(head->callPlatformFunction(&sel, false, &r, nullptr, nullptr, nullptr) == expected);
            CHECK(d.sdps == (nativeType == 0 ? 1u : 0u));
            fb.stop(&s.gfx); fb.free(); mockBootArgs().clear();
        }
        {
            Slot1 b;
            CHECK(b.head->callPlatformFunction(&sel, false, &r, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
            CHECK(b.d.sdps == 0);
            bsaccel::EdrSdpRequest bad = r; bad.version = 2;
            CHECK(b.head->callPlatformFunction(&sel, false, &bad, nullptr, nullptr, nullptr) == kIOReturnBadArgument);
            b.end();
        }
        {
            KmsDouble d; dpSink(d); d.maxVersion = 3; DeadClient c; KmsHead kms;
            CHECK(kms.init(c.client()) && kms.bind(&d, 1, nullptr, 0) == kIOReturnSuccess && d.bindCalls == 8 && kms.version() == 3);
            CHECK(kms.sdp(r.sdp) == kIOReturnUnsupported && d.sdps == 0);
            kms.unbind(); kms.free();
        }
        {
            Surface s; mockBootArgs()["bigsurf-heads"] = 2; mockBootArgs()["bigsurf-head-test"] = 1;
            BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
            CHECK(headsOf(s)[0]->callPlatformFunction(&sel, false, &r, nullptr, nullptr, nullptr) == kIOReturnUnsupported);
            fb.stop(&s.gfx); fb.free();
        }
    });
    // External DP link-training fallback and dark-head reporting on BigSurfHeadFramebuffer + KmsHead (#675):
    // 1. Same-timing fallback where reduced DP link rate/lanes drop pipeBpp from 30 to 24 (no DSC): Latch immediately
    //    commits a 'BGRA' head buffer and clears HDR10 on the bridge, clamping depth to 0 so getPixelInformation and
    //    the shown buffer stay in lockstep.
    // 2. VRR withdrawal on the current timing commits fixed-rate mode without kBsxeKmsModeVrr.
    // 3. Mode-pruned fallback to a smaller timing where the old 5K buffer cannot relight (current = -1, dead link):
    //    BigSurfKmsHead reports "dark", getCurrentDisplayMode reports offlineMode/0, and WindowServer's setDisplayMode
    //    commits the pruned SDR mode in 'BGRA' and restores "bound"; unbind with an in-flight dead callback removes
    //    BigSurfKmsHead cleanly.
    test("kms.675_link_fallback_clamps_depth_clears_twins_and_replaces_l10r_buffer", [] {
        Slot1 a(false, 2, 0x2, 11, 0, 0, 1, 0x2);
        a.d.hdrSink = true; a.d.live.vrr = kBsxeKmsVrrCapable | 30 | 60 << 12;
        a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        IODisplayModeID sdr[kBsxeKmsMaxModes]{}, hdr[kBsxeKmsMaxModes]{};
        KmsHead::listIds(a.d.live.modes, 2, sdr, hdr);
        const IODisplayModeID hdrTwin = hdr[0] | KmsHead::idTwin;
        CHECK(a.head->setDisplayMode(hdrTwin, 1) == 0 && a.d.shownFormat == kBsxeKmsFormatL10R && a.d.hdrOn);
        IODisplayModeID current = 0; IOIndex depth = -1; IOPixelInformation pix{};
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == hdrTwin && depth == 1);
        CHECK(a.head->getPixelInformation(current, depth, kIOFBSystemAperture, &pix) == 0 && pix.bitsPerComponent == 10);

        // Fallback recommits mode 0 at 24 bpp: Latch itself commits 'BGRA' and clears hdrOn on the bridge.
        a.d.deepBpp[0] = 24; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(!a.d.hdrOn && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == sdr[0] && depth == 0);
        CHECK(a.head->getPixelInformation(current, depth, kIOFBSystemAperture, &pix) == 0 && pix.bitsPerComponent == 8);
        CHECK(a.head->number(bsaccel::kScanoutL10rKey) == 0);
        // A later reprobe at 30 bpp without a new setMode does not resurrect hdr10Current_ or depth 1.
        a.d.deepBpp[0] = 30; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == sdr[0] && depth == 0 && !a.d.hdrOn);

        // VRR twin lit at 30 bpp; when a snapshot withdraws VRR, Latch commits fixed-rate mode and clears vrrOn.
        CHECK(a.head->setDisplayMode(sdr[0] | KmsHead::idTwin, 1) == 0 && a.d.vrrOn && a.d.shownFormat == kBsxeKmsFormatL10R);
        a.d.live.vrr = 0; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(!a.d.vrrOn && a.d.shownFormat == kBsxeKmsFormatL10R);

        // Pruned fallback where 5K60 is gone and 2560x1440@60 does not fit the 5K buffer (current = -1, link dead):
        // head stays "dark" across Latch (preferred mode reported at depth 0) until WindowServer sets the surviving mode.
        a.d.live.vrr = kBsxeKmsVrrCapable | 30 | 60 << 12; a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(a.head->setDisplayMode(sdr[0] | KmsHead::idTwin, 1) == 0 && a.d.vrrOn && a.d.shownFormat == kBsxeKmsFormatL10R);
        a.d.live.modes[0] = a.d.live.modes[1];
        a.d.live.modes[0].flags |= kBsxeKmsModePreferred;
        a.d.live.modes[0].flags &= ~kBsxeKmsModeCurrent;
        a.d.live.modeCount = 1; a.d.current = -1; a.d.deepBpp[0] = 24;
        a.d.die();
        CHECK(a.head->string("BigSurfKmsHead") == "dark");
        a.d.hotplug(); attribute(*a.head, kConnectionChanged);
        CHECK(a.head->string("BigSurfKmsHead") == "dark" && a.d.current == -1);
        IODisplayModeID relit[kBsxeKmsMaxModes]{};
        KmsHead::listIds(a.d.live.modes, 1, relit);
        CHECK(a.head->getCurrentDisplayMode(&current, &depth) == 0 && current == relit[0] && !(current & KmsHead::idTwin) && depth == 0);
        CHECK(a.head->setDisplayMode(relit[0], 0) == 0 && a.d.current == 0 && !a.d.vrrOn && a.d.shownFormat == kBsxeKmsFormatBGRA);
        CHECK(a.head->string("BigSurfKmsHead") == "bound");

        // An in-flight dead callback during bsxeKmsUnbind never leaves a stale "dark" property after unbind finishes.
        a.d.duringUnbind = [&] { a.d.die(); };
        CHECK(a.head->callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0);
        a.d.duringUnbind = nullptr;
        CHECK(a.head->getProperty("BigSurfKmsHead") == nullptr);
        a.end();
    });
    // Two external monitors on slots 1 and 2 beside the panel on slot 0 (#626), sharing one 3-pipe Xe2_LPD pool:
    // - Open lid: BigSurfKmsLid tracks "open externals 1" / "open externals 2"; panel (1 pipe) + two 1-pipe externals
    //   all light, while a 2-pipe joined external mode is refused (-ENOSPC -> kIOReturnIOError) until a pipe frees.
    // - Closed lid: panel goes offline and frees pipe A so joined 5K120 (2 pipes) + 5K60 (1 pipe) light together;
    //   opening the lid while all 3 pipes are held keeps the panel disconnected via reclaim until XDR drops to 1 pipe;
    //   stopping the last external head under a closed lid updates BigSurfKmsLid and reclaims the panel.
    test("kms.626_two_external_heads_update_clamshell_in_slot_order", [] {
        PipePool pool;
        Slot0 a(-ENODEV, 0, 0, 0, 11);
        a.d.pool = &pool;
        a.d.current = 0; pool.used[0] = 1; attribute(a.fb, kConnectionChanged);
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.fb.string("BigSurfKmsLid") == "open externals 0");
        auto heads = headsOf(a.s);
        CHECK(heads.size() >= 2);
        auto *h1 = heads[0], *h2 = heads[1];
        KmsDouble xdr, skg;
        dpSink(xdr); xdr.maxVersion = 11; xdr.pool = &pool;
        xdr.live.modes[1].flags |= kBsxeKmsModeJoined; // mode 1 on XDR is joined 5K120 (needs 2 pipes)
        dpSink(skg); skg.maxVersion = 11; skg.pool = &pool;
        unsigned panelSnaps = a.d.snapshots, panelConnects = a.connect.calls;
        CHECK(h1->callPlatformFunction(&bindSymbol(), false, &xdr, nullptr, nullptr, nullptr) == 0 && xdr.bound);
        CHECK(a.fb.string("BigSurfKmsLid") == "open externals 1");
        CHECK(h2->callPlatformFunction(&bindSymbol(), false, &skg, nullptr, nullptr, nullptr) == 0 && skg.bound);
        CHECK(a.fb.string("BigSurfKmsLid") == "open externals 2");
        CHECK(a.d.snapshots == panelSnaps && a.d.reclaims == 0 && a.d.unwanted == 0 && a.connect.calls == panelConnects);

        // Lid open (panel uses 1 pipe): two 1-pipe externals light (3 pipes total), while joined 2-pipe mode is refused.
        CHECK(h1->setDisplayMode(idOf(xdr, 0), 0) == 0 && h2->setDisplayMode(idOf(skg, 0), 0) == 0);
        CHECK(h1->setDisplayMode(idOf(xdr, 1), 0) == kIOReturnIOError);

        auto asyncPass = [&] {
            attribute(a.fb, kConnectionChanged);
            (void)attribute(a.fb, kConnectionCheckEnable);
            attribute(*h1, kConnectionChanged);
            (void)attribute(*h1, kConnectionCheckEnable);
            attribute(*h2, kConnectionChanged);
            (void)attribute(*h2, kConnectionCheckEnable);
        };

        // Close lid beside two external monitors: panel marked unwanted and taken offline (freeing pipe A); XDR lights joined 5K120!
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.fb.string("BigSurfKmsLid") == "closed externals 2" && a.d.unwanted == 1 && attribute(a.fb, kConnectionCheckEnable) == 0);
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.current == -1 && pool.used[0] == 0);
        CHECK(h1->setDisplayMode(idOf(xdr, 1), 0) == 0 && pool.used[1] == 2 && pool.used[2] == 1);

        // Open lid while XDR (2 pipes) + SKG (1 pipe) hold all 3 pipes: reclaim holds panel disconnected until XDR drops to 1 pipe.
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.fb.string("BigSurfKmsLid") == "open externals 2" && a.d.reclaims == 1);
        attribute(a.fb, kConnectionChanged);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0);
        CHECK(h1->setDisplayMode(idOf(xdr, 0), 0) == 0 && pool.used[1] == 1);
        panelSink(a.d); a.d.live.epoch += 1; a.d.hotplug(); attribute(a.fb, kConnectionChanged);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 1 && a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0);

        // Close lid again; unplug XDR (slot 1) while SKG (slot 2) stays online: panel remains unwanted and offline.
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.fb.setDisplayMode(KmsHead::offlineMode, 0) == 0 && a.d.unwanted == 2);
        xdr.live.connected = 0; xdr.live.modeCount = 0; ++xdr.live.epoch; xdr.hotplug();
        panelConnects = a.connect.calls;
        asyncPass();
        CHECK(h1->setDisplayMode(KmsHead::offlineMode, 0) == 0 && pool.used[1] == 0);
        CHECK(a.fb.string("BigSurfKmsLid") == "closed externals 1" && a.d.reclaims == 1 && a.d.unwanted == 2);
        CHECK(attribute(a.fb, kConnectionCheckEnable) == 0 && a.connect.calls == panelConnects);

        // Independent stop() of the remaining online external (SKG, slot 2) under closed lid updates BigSurfKmsLid
        // to "closed externals 0", reclaims slot 0, and raises slot 0's connect change (#626).
        panelConnects = a.connect.calls;
        h2->stop(&a.s.gfx);
        CHECK(a.fb.string("BigSurfKmsLid") == "closed externals 0" && a.d.reclaims == 2 && a.connect.calls == panelConnects + 1);
        CHECK(attribute(*h2, kConnectionCheckEnable) == 0 && attribute(a.fb, kConnectionCheckEnable) == 1);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 0), 0) == 0 && a.d.current == 0 && a.fb.string("BigSurfKmsHead") == "bound");
        a.end();
    });
    flipCases<Slot0Flip>("slot0");
    flipCases<Slot1Flip>("slot1");
    flipCases<Slot0Flip8>("slot0-v8");
}
