// SPDX-License-Identifier: MIT
#include "KmsHead.hpp"
#include "EdrVsdb.hpp"
#include "XdrAlias.hpp"
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <sys/errno.h>

namespace BigSurfDisplay {
bool KmsProcs::init() { if (!lock_) lock_ = IORecursiveLockAlloc(); return lock_ != nullptr; }
void KmsProcs::free() { if (lock_) { IORecursiveLockFree(lock_); lock_ = nullptr; } }
KmsProcs::Slot *KmsProcs::slotOf(void *handle) {
    for (auto &slot : vbl_) if (&slot == handle && slot.proc) return &slot;
    return &connect_ == handle && connect_.proc ? &connect_ : nullptr;
}
IOReturn KmsProcs::add(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **handle) {
    if (type != kIOFBVBLInterruptType && type != kIOFBConnectInterruptType) return kIOReturnUnsupported;
    if (!proc || !handle) return kIOReturnBadArgument;
    if (!lock_) return kIOReturnNotReady;
    IOReturn result = kIOReturnNoResources;
    lock();
    if (type == kIOFBConnectInterruptType) {
        if (!connect_.proc) {
            connect_ = Slot{proc, target, ref, true}; *handle = &connect_; result = kIOReturnSuccess;
            handPending();
        }
    } else {
        for (auto &slot : vbl_) if (!slot.proc) { slot = Slot{proc, target, ref, true}; *handle = &slot; result = kIOReturnSuccess; break; }
    }
    unlock();
    return result;
}
IOReturn KmsProcs::remove(void *handle) {
    if (!lock_) return kIOReturnNotReady;
    lock();
    Slot *slot = slotOf(handle);
    if (slot) *slot = Slot{};
    unlock();
    return slot ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn KmsProcs::setState(void *handle, UInt32 state) {
    if (!lock_) return kIOReturnNotReady;
    if (state > 1) return kIOReturnBadArgument;
    lock();
    Slot *slot = slotOf(handle);
    if (slot) slot->enabled = state != 0;
    if (slot == &connect_) handPending();
    unlock();
    return slot ? kIOReturnSuccess : kIOReturnBadArgument;
}
// #595: a raise with no enabled connect proc is handed once the proc is registered or enabled. The bind raises before
// IOFramebuffer::open registers its proc (IOFramebuffer.cpp:9254), and WindowServer reads a display's preset
// container only at a connect change (CoreDisplay _complete_connect_change, 25G241 0x7ff8053f02d6), so a dropped
// bind raise leaves the XDR with no presets for the whole boot.
void KmsProcs::handPending() {
    if (!pending_ || !connect_.proc || !connect_.enabled) return;
    pending_ = false;
    ++handed_;
    connect_.proc(connect_.target, connect_.ref);
}
void KmsProcs::clear() {
    if (!lock_) return;
    lock();
    for (auto &slot : vbl_) slot = Slot{};
    connect_ = Slot{};
    unlock();
}
bool KmsProcs::vblWanted() const {
    for (const auto &slot : vbl_) if (slot.proc && slot.enabled) return true;
    return false;
}
void KmsProcs::dispatchVBL() {
    for (auto &slot : vbl_) if (slot.proc && slot.enabled) slot.proc(slot.target, slot.ref);
}
void KmsProcs::raiseConnect() {
    if (!lock_) return;
    lock();
    if (connect_.proc && connect_.enabled) { ++handed_; connect_.proc(connect_.target, connect_.ref); }
    else { ++dropped_; pending_ = true; }
    unlock();
}
void publishConnectRaises(IORegistryEntry *entry, uint32_t handed, uint32_t dropped) {
    char text[40];
    snprintf(text, sizeof text, "handed %u dropped %u", unsigned(handed), unsigned(dropped));
    entry->setProperty("BigSurfConnectRaises", text);
}

IOReturn KmsHead::result(int error) {
    switch (error) {
    case 0: return kIOReturnSuccess;
    case -EINVAL: return kIOReturnUnsupported;   // flip: the caller copies
    case -EBUSY: return kIOReturnBusy;
    case -ENODEV: return kIOReturnNotReady;      // offline
    case -ESTALE: return kIOReturnNotReady;      // an old epoch's mode ID
    case -ENOMEM: return kIOReturnNoMemory;
    default: return kIOReturnIOError;
    }
}
bool KmsHead::init(const Client &client) {
    client_ = client;
    if (!stateLock_) stateLock_ = IOLockAlloc();
    if (!flipLock_) flipLock_ = IOSimpleLockAlloc();
    return stateLock_ && flipLock_;
}
void KmsHead::free() {
    if (bound()) unbind();
    if (flipLock_) { IOSimpleLockFree(flipLock_); flipLock_ = nullptr; }
    if (stateLock_) { IOLockFree(stateLock_); stateLock_ = nullptr; }
}
// #762: cursor version 7 first, then 6 when gamma is enabled, 5, 4, 3 and 2; a bridge
// that predates a version refuses it as a bad argument (bsxe_kms_bind -EINVAL),
// and the same request binds as the next older one (version 2's setMode never
// answers 1, below 4 there is no sdp op, below 5 only 'BGRA' and no deep head).
template <class Bind> IOReturn KmsHead::bindVersions(Bind bindOnce, BsxeKmsBind &request) {
    // #762: try cursor version 7 even without gamma. An older bridge still gets version 5
    // when gamma is off, preserving #604's opt-in contract (skip version 6).
    IOReturn status = bindOnce(request);
    for (uint32_t older : kBsxeKmsVersionsPrevious) {
        if (older >= request.version || (older == 6 && !gammaAllowed_)) continue;
        if (status != kIOReturnBadArgument) break;
        request.version = older;
        status = bindOnce(request);
    }
    if (status == kIOReturnSuccess) version_ = request.version;
    return status;
}
IOReturn KmsHead::bind(IOService *nub, uint32_t slot, void *memory, uint64_t pitch, bool deep) {
    if (!nub || !stateLock_ || bound()) return kIOReturnBadArgument;
    BsxeKmsBind request{kBsxeKmsVersion, slot, {this, &KmsHead::onConnect, &KmsHead::onVblank}, memory, pitch,
                        nullptr, nullptr, &KmsHead::onDead, kBsxeKmsFormatBGRA, deep ? 1u : 0u};
    const IOReturn status = bindVersions([nub](BsxeKmsBind &r) {
        return nub->callPlatformFunction(kBsxeKmsBindSelector, false, &r, nullptr, nullptr, nullptr);
    }, request);
    if (status == kIOReturnSuccess) { nub->retain(); nub_ = nub; }
    return finishBind(status, request);
}
IOReturn KmsHead::bindLocal(int (*bindFn)(void *, BsxeKmsBind *), void (*unbindFn)(void *, void *), void *ctx,
                            uint32_t slot, void *memory, uint64_t pitch) {
    if (!bindFn || !stateLock_ || bound()) return kIOReturnBadArgument;
    BsxeKmsBind request{kBsxeKmsVersion, slot, {this, &KmsHead::onConnect, &KmsHead::onVblank}, memory, pitch,
                        nullptr, nullptr, &KmsHead::onDead, kBsxeKmsFormatBGRA, 0};
    const IOReturn status = bindVersions([bindFn, ctx](BsxeKmsBind &r) {
        const int error = bindFn(ctx, &r);
        return error == -EINVAL ? kIOReturnBadArgument : result(error);   // as the nub answers it
    }, request);
    if (status == kIOReturnSuccess) { unbindLocal_ = unbindFn; localCtx_ = ctx; }
    return finishBind(status, request);
}
IOReturn KmsHead::finishBind(IOReturn status, const BsxeKmsBind &request) {
    if (status != kIOReturnSuccess) return status;
    ops_ = request.ops; head_ = request.head;
    for (auto &record : records_) record = Record{false, nullptr, nullptr, this};
    IOLockLock(stateLock_);
    bound_ = true; cur_ = BsxeKmsSnapshot{}; current_ = kBsxeKmsMaxModes; twinCurrent_ = hdr10Current_ = false; dead_ = 0;
    defaultPin_ = DefaultPin{};
    IOLockUnlock(stateLock_);
    latch();
    IOLockLock(stateLock_);
    raised_ = cur_.epoch;
    IOLockUnlock(stateLock_);
    if (client_.bound) client_.bound(client_.ctx);
    // The mode list and the online state changed for IOFramebuffer: one connect.
    if (client_.connect) client_.connect(client_.ctx);
    return kIOReturnSuccess;
}
void KmsHead::unbind() {
    if (!bound()) return;
    if (nub_) {
        nub_->callPlatformFunction(kBsxeKmsUnbindSelector, false, head_, nullptr, nullptr, nullptr);
        nub_->release(); nub_ = nullptr;
    } else if (unbindLocal_) {
        unbindLocal_(localCtx_, head_);
    }
    unbindLocal_ = nullptr; localCtx_ = nullptr;
    // No event follows the unbind: an accepted flip the bridge did not complete
    // ends now, so it completes exactly once.
    endRecords(mach_absolute_time());
    IOLockLock(stateLock_);
    bound_ = false; ops_ = nullptr; head_ = nullptr; current_ = kBsxeKmsMaxModes; twinCurrent_ = hdr10Current_ = false; cur_.connected = 0;
    scaledNow_ = ScaledMode{}; scaledCount_ = scaledSent_ = scaledCapped_ = 0;   // #1043: the bridge and its head buffer are gone
    IOLockUnlock(stateLock_);
}
bool KmsHead::bound() const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_); const bool value = bound_; IOLockUnlock(stateLock_);
    return value;
}
bool KmsHead::hardwareCursor() const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_);
    const bool value = bound_ && version_ >= 7 && ops_ && ops_->cursor;
    IOLockUnlock(stateLock_);
    return value;
}
bool KmsHead::cursorScale(CursorScale &scale) const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_);
    const bool scaled = scaledNow_.id && scaledActiveWidth_ && scaledActiveHeight_;
    if (scaled) scale = CursorScale{scaledActiveWidth_, scaledNow_.width, scaledActiveHeight_, scaledNow_.height};
    IOLockUnlock(stateLock_);
    return scaled;
}
IOReturn KmsHead::cursor(const BsxeKmsCursor &request) {
    if (!hardwareCursor()) return kIOReturnUnsupported;
    BsxeKmsCursor plane = request;
    CursorScale scale{};
    if (cursorScale(scale)) {
        // Rounded down for a negative coordinate too (a cursor partly off the left or top edge), so the image's
        // top-left corner moves evenly across zero. 64-bit: IOFramebuffer's coordinate times a width up to 5120.
        auto convert = [](int32_t v, uint32_t to, uint32_t from) {
            const int64_t n = int64_t(v) * to;
            return int32_t(n >= 0 ? n / from : -((-n + from - 1) / from));
        };
        plane.x = convert(request.x, scale.width, scale.sourceWidth);
        plane.y = convert(request.y, scale.height, scale.sourceHeight);
    }
    const int error = ops_->cursor(head_, &plane);
    return error == -EINVAL ? kIOReturnBadArgument : result(error);
}
bool KmsHead::online() const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_); const bool value = bound_ && cur_.connected && cur_.modeCount; IOLockUnlock(stateLock_);
    return value;
}
uint32_t KmsHead::epoch() const {
    IOLockLock(stateLock_); const uint32_t value = cur_.epoch; IOLockUnlock(stateLock_);
    return value;
}
namespace {
bool sameModeTiming(const BsxeKmsMode &a, const BsxeKmsMode &b) {
    return a.clockHz == b.clockHz && a.hActive == b.hActive && a.hTotal == b.hTotal &&
           a.hSyncStart == b.hSyncStart && a.hSyncEnd == b.hSyncEnd && a.vActive == b.vActive &&
           a.vTotal == b.vTotal && a.vSyncStart == b.vSyncStart && a.vSyncEnd == b.vSyncEnd &&
           a.sync == b.sync;
}
}
// kConnectionChanged (IOFramebuffer.cpp:7681), on the framebuffer's work-loop gate:
// the newest snapshot becomes what IOFramebuffer sees. A failed snapshot keeps the
// latched one. When a link-training fallback or hotplug disconnects the sink, switches
// the active timing (bsxe_kms_client_hotplug), or lowers pipeBpp/VRR so a twin is no
// longer offered on the current timing, the twin state from an earlier setMode drops
// with that snapshot (#675).
IOReturn KmsHead::latch() {
    if (!ops_) return kIOReturnNotReady;
    const int error = ops_->snapshot(head_, &next_);
    if (error) return result(error);
    if (next_.modeCount > kBsxeKmsMaxModes) next_.modeCount = kBsxeKmsMaxModes;
    if (next_.edidBytes > kBsxeKmsEdidMax) next_.edidBytes = 0;
    // Only the copy served to macOS may gain the legacy block; Linux's connector snapshot keeps the sink EDID.
    const bool added = edrVsdbNits_ && edrvsdb::add(next_.edid, next_.edidBytes, edrVsdbNits_);
    const uint8_t sdpType = edrvsdb::declaredSdpType(next_.edid, next_.edidBytes);
    // Likewise only macOS sees the alias; the bridge's connector keeps the sink's own product ID.
    const bool aliased = hdr10Offer_ && xdralias::apply(next_.edid, next_.edidBytes);
    IOLockLock(stateLock_);
    const bool hadCurrent = cur_.connected && current_ < cur_.modeCount;
    const BsxeKmsMode prev = hadCurrent ? cur_.modes[current_] : BsxeKmsMode{};
    cur_ = next_;
    edrVsdbAdded_ = added;
    edrSdpType_ = sdpType;
    hdr10Aliased_ = aliased;
    current_ = kBsxeKmsMaxModes;
    for (unsigned i = 0; i < cur_.modeCount; ++i) if (cur_.modes[i].flags & kBsxeKmsModeCurrent) { current_ = i; break; }
    listIds(cur_.modes, cur_.modeCount, ids_, hdrIds_);
    if (!hadCurrent || !cur_.connected || current_ >= cur_.modeCount || !sameModeTiming(prev, cur_.modes[current_])) {
        twinCurrent_ = hdr10Current_ = false;
    } else if (hdr10Current_ && !hdr10Offered(current_)) {
        // An HDR10 VRR twin ran at fixed rate without kBsxeKmsModeVrr; dropping HDR10 returns to fixed SDR (#675).
        twinCurrent_ = hdr10Current_ = false;
    } else {
        twinCurrent_ = twinCurrent_ && twinOffered(current_);
        hdr10Current_ = hdr10Current_ && hdr10Offered(current_);
    }
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
// #969: FNV-1a 32 over hActive, vActive and refreshMilliHz as little-endian uint32, xor-folded to 27 bits. #1028: an
// HDR10 twin hashes a fourth word, kIODynamicRangeHDR10 (2), so its ID differs from the mode's in the hash alone.
IODisplayModeID KmsHead::stableId(const BsxeKmsMode &m, bool twin, bool hdr10) {
    const uint32_t words[] = {m.hActive, m.vActive, m.refreshMilliHz, uint32_t(kIODynamicRangeHDR10)};
    uint32_t h = 2166136261u;
    for (unsigned w = 0; w < (hdr10 ? 4u : 3u); ++w)
        for (unsigned b = 0; b < 4; ++b) { h ^= (words[w] >> (8 * b)) & 0xff; h *= 16777619u; }
    const uint32_t hash = ((h >> 27) ^ h) & idHashMask;
    return IODisplayModeID(uint32_t(idBase) | (twin ? uint32_t(idTwin) : 0) |
                           ((m.flags & kBsxeKmsModeJoined) ? uint32_t(idJoined) : 0) | hash);
}
namespace {
// #969: the order of modes that share a base ID: timing first, the list position only between equal timings.
bool timingBefore(const BsxeKmsMode &a, unsigned ai, const BsxeKmsMode &b, unsigned bi) {
    const uint64_t ka[] = {a.clockHz, a.hTotal, a.vTotal, a.hSyncStart, a.hSyncEnd, a.vSyncStart, a.vSyncEnd, a.sync, ai};
    const uint64_t kb[] = {b.clockHz, b.hTotal, b.vTotal, b.hSyncStart, b.hSyncEnd, b.vSyncStart, b.vSyncEnd, b.sync, bi};
    for (unsigned k = 0; k < sizeof(ka) / sizeof(ka[0]); ++k) if (ka[k] != kb[k]) return ka[k] < kb[k];
    return false;
}
}
// #969, once per latch: each mode's fixed ID. A mode whose base ID no other listed mode shares keeps it, whatever else
// is listed. Modes that share one (same size, mHz and pipe class with another timing, or a hash collision) keep it in
// timing order: the first the base, the next base+1, +2 ... within the hash bits, skipping values that are another
// listed mode's base or already given; groups go in base order. Only such colliding modes may depend on which of them
// (and of the modes whose bases they probe) are listed. No allocation; at most kBsxeKmsMaxModes^2 compares per pass.
// The HDR10 twins' IDs come from a second pass of the same rule over their own bases, in which every SDR ID
// is taken as well; the first pass never looks at them, so the SDR IDs are what they are without HDR10.
void KmsHead::listIds(const BsxeKmsMode *modes, unsigned count, IODisplayModeID *ids, IODisplayModeID *hdrIds) {
    const unsigned n = count < kBsxeKmsMaxModes ? count : kBsxeKmsMaxModes;
    assign(modes, n, ids, false, nullptr);
    if (hdrIds) assign(modes, n, hdrIds, true, ids);
}
// One pass of listIds: ids[i] from stableId(modes[i], false, hdr10); values in reserved[0..n) are never given.
void KmsHead::assign(const BsxeKmsMode *modes, unsigned n, IODisplayModeID *ids, bool hdr10, const IODisplayModeID *reserved) {
    IODisplayModeID base[kBsxeKmsMaxModes];
    bool done[kBsxeKmsMaxModes];
    for (unsigned i = 0; i < n; ++i) { base[i] = stableId(modes[i], false, hdr10); done[i] = false; }
    auto taken = [&](IODisplayModeID v) {
        for (unsigned j = 0; j < n; ++j) if (base[j] == v || (done[j] && ids[j] == v) || (reserved && reserved[j] == v)) return true;
        return false;
    };
    for (unsigned i = 0; i < n; ++i) {   // the first of each group keeps its base, unless the base is reserved
        bool first = true;
        for (unsigned j = 0; j < n && first; ++j)
            if ((j != i && base[j] == base[i] && timingBefore(modes[j], j, modes[i], i)) ||
                (reserved && reserved[j] == base[i])) first = false;
        if (first) { ids[i] = base[i]; done[i] = true; }
    }
    IODisplayModeID group = 0, last = 0;   // the group in hand and the value it gave last
    for (;;) {   // the rest: the lowest base, then the earliest in timing order
        unsigned next = n;
        for (unsigned i = 0; i < n; ++i) {
            if (done[i]) continue;
            if (next == n || uint32_t(base[i]) < uint32_t(base[next]) ||
                (base[i] == base[next] && timingBefore(modes[i], i, modes[next], next)))
                next = i;
        }
        if (next == n) break;
        if (base[next] != group) { group = base[next]; last = group; }
        IODisplayModeID v = last;
        do v = IODisplayModeID((uint32_t(v) & ~idHashMask) | ((uint32_t(v) + 1) & idHashMask)); while (taken(v));
        ids[next] = last = v; done[next] = true;
    }
}
bool KmsHead::indexOf(IODisplayModeID mode, unsigned &index, bool *twin, bool *hdr10) const {
    if (!bound_ || !cur_.connected || (uint32_t(mode) & ~uint32_t(idTwin | idJoined | idHashMask)) != uint32_t(idBase))
        return false;
    const bool asTwin = (uint32_t(mode) & uint32_t(idTwin)) != 0;
    const IODisplayModeID fixed = IODisplayModeID(uint32_t(mode) & ~uint32_t(idTwin));
    for (unsigned i = 0; i < cur_.modeCount && i < kBsxeKmsMaxModes; ++i) {
        const bool asHdr = ids_[i] != fixed && hdrIds_[i] == fixed;   // #1028
        if (ids_[i] != fixed && !asHdr) continue;
        if ((asTwin && !twinOffered(i)) || (asHdr && !hdr10Offered(i))) return false;
        index = i;
        if (twin) *twin = asTwin;
        if (hdr10) *hdr10 = asHdr;
        return true;
    }
    return false;
}
bool KmsHead::modeIndex(IODisplayModeID mode, unsigned &index, bool *twin, bool *hdr10) const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_);
    const bool listed = indexOf(mode, index, twin, hdr10);
    IOLockUnlock(stateLock_);
    return listed;
}
// The bridge flags the mode for HDR10 (a version-11 bridge on a deep head) and the head offers it.
bool KmsHead::hdr10Offered(unsigned index) const {
    return hdr10Offer_ && version_ >= 11 && index < cur_.modeCount && index < kBsxeKmsMaxModes &&
           (cur_.modes[index].flags & kBsxeKmsModeHdr10Capable);
}
unsigned KmsHead::hdr10Modes() const {
    IOLockLock(stateLock_);
    unsigned n = 0;
    for (unsigned i = 0; live() && i < cur_.modeCount; ++i) n += hdr10Offered(i);
    IOLockUnlock(stateLock_);
    return n;
}
bool KmsHead::hdr10Aliased() const {
    IOLockLock(stateLock_);
    const bool aliased = hdr10Aliased_;
    IOLockUnlock(stateLock_);
    return aliased;
}
bool KmsHead::hdr10Current() const {
    IOLockLock(stateLock_);
    const bool hdr = live() && hdr10Current_ && current_ < cur_.modeCount && hdr10Offered(current_);
    IOLockUnlock(stateLock_);
    return hdr;
}
bool KmsHead::twinCurrent() const {
    IOLockLock(stateLock_);
    const bool twin = live() && twinCurrent_ && current_ < cur_.modeCount && twinOffered(current_);
    IOLockUnlock(stateLock_);
    return twin;
}
bool KmsHead::hasCurrentMode() const {
    IOLockLock(stateLock_);
    const bool has = live() && current_ < cur_.modeCount;
    IOLockUnlock(stateLock_);
    return has;
}
// #838: CoreDisplay's CalculateRefreshLines for the sink's minimum (CONTRACT.md (a)); 6000 on the panel's 120 Hz timing.
uint32_t KmsHead::extensionOf(unsigned index) const {
    const BsxeKmsMode &m = cur_.modes[index];
    const uint32_t lo = bsxeKmsVrrMinHz(cur_.vrr);
    if (!lo || !m.hTotal) return 0;
    const uint64_t lines = m.clockHz / (uint64_t(m.hTotal) * lo);
    return lines > m.vTotal ? uint32_t(lines - m.vTotal) : 0;
}
// #838/#843: a mode Linux can run variable: at or below the range's maximum (+1 Hz) so its vtotal is VMIN, and with an
// extension that reaches the minimum. #968: joined modes too (the bridge runs Linux's VRR on joined pipes, fork edit
// E-DISP-VRR-JOINER).
bool KmsHead::twinEligible(unsigned index) const {
    const BsxeKmsMode &m = cur_.modes[index];
    const uint32_t lo = bsxeKmsVrrMinHz(cur_.vrr), hi = bsxeKmsVrrMaxHz(cur_.vrr);
    if (!lo || lo >= hi || m.refreshMilliHz > hi * 1000 + 1000) return false;
    return extensionOf(index) > 0;
}
// The highest eligible rate at each size gets the twin (the first listed of equal rates), separately for joined and
// one-pipe modes (#968), so the joined twin leaves the one-pipe twins as they were: the panel's 120 Hz mode (its 60 Hz
// modes are 120 Hz timings with a longer vblank), the XDR's 5K120 (joined) and 5K69, 4K120 and 2560x1440@120.
bool KmsHead::twinOffered(unsigned index) const {
    if (!vrrOffer_ || !(cur_.vrr & kBsxeKmsVrrCapable) || index >= cur_.modeCount || index >= kBsxeKmsMaxModes ||
        !twinEligible(index)) return false;
    const BsxeKmsMode &m = cur_.modes[index];
    for (unsigned j = 0; j < cur_.modeCount && j < kBsxeKmsMaxModes; ++j) {
        const BsxeKmsMode &o = cur_.modes[j];
        if (j == index || o.hActive != m.hActive || o.vActive != m.vActive ||
            ((o.flags ^ m.flags) & kBsxeKmsModeJoined) || !twinEligible(j)) continue;
        if (o.refreshMilliHz > m.refreshMilliHz || (o.refreshMilliHz == m.refreshMilliHz && j < index)) return false;
    }
    return true;
}
unsigned KmsHead::twinCount() const {
    unsigned n = 0;
    for (unsigned i = 0; i < cur_.modeCount; ++i) n += twinOffered(i);
    return n;
}
// #843: the range covers every offered twin (the XDR offers several timings), each field from its smallest to its
// largest value; with one twin (the panel) it is that twin's timing.
bool KmsHead::vrrRange(IODisplayTimingRangeV2 &r) const { return rangeOver(r, false); }
bool KmsHead::timingRange(IODisplayTimingRangeV2 &r) const { return rangeOver(r, true); }
// hdr10 false: the VRR twins alone. true: the HDR10-capable modes too, each as its fixed timing; the frame-rate
// bounds are then the sink's VRR range widened to those modes' rates (theirs alone without a VRR twin).
bool KmsHead::rangeOver(IODisplayTimingRangeV2 &r, bool hdr10) const {
    IOLockLock(stateLock_);
    bool found = false, vrr = false, hdr = false;
    for (unsigned i = 0; live() && i < cur_.modeCount; ++i) {
        const bool asTwin = twinOffered(i), asHdr = hdr10 && hdr10Offered(i);
        if (!asTwin && !asHdr) continue;
        const BsxeKmsMode &m = cur_.modes[i];
        const uint32_t ext = asTwin ? extensionOf(i) : 0, line = uint32_t(m.clockHz / m.hTotal);
        const uint32_t rateLo = asTwin ? bsxeKmsVrrMinHz(cur_.vrr) : m.refreshMilliHz / 1000;
        const uint32_t rateHi = asTwin ? bsxeKmsVrrMaxHz(cur_.vrr) : (m.refreshMilliHz + 999) / 1000;
        vrr = vrr || asTwin; hdr = hdr || asHdr;
        const uint32_t hBlank = m.hTotal - m.hActive, hOffset = m.hSyncStart - m.hActive, hPulse = m.hSyncEnd - m.hSyncStart;
        const uint32_t vOffset = m.vSyncStart - m.vActive, vPulse = m.vSyncEnd - m.vSyncStart;
        auto widen = [found](auto &lo, auto &hi, auto a, auto b) {
            if (!found || a < lo) lo = a;
            if (!found || b > hi) hi = b;
        };
        if (!found) {
            bzero(&r, sizeof(r));
            r.version = kIOTimingRangeV2;
            r.supportedSyncFlags = kIORangeSupportsSeparateSyncs;
            r.charSizeHorizontalActive = r.charSizeHorizontalBlanking = r.charSizeHorizontalSyncOffset = 1;
            r.charSizeHorizontalSyncPulse = r.charSizeVerticalActive = r.charSizeVerticalBlanking = 1;
            r.charSizeVerticalSyncOffset = r.charSizeVerticalSyncPulse = r.charSizeHorizontalBorderLeft = 1;
            r.charSizeHorizontalBorderRight = r.charSizeVerticalBorderTop = r.charSizeVerticalBorderBottom = 1;
            r.charSizeHorizontalTotal = r.charSizeVerticalTotal = 1;
            r.maxNumLinks = 1;
            r.supportedPixelEncoding = kIOPixelEncodingRGB444;
            r.supportedBitsPerColorComponent = kIOBitsPerColorComponent8;
            r.supportedColorimetryModes = kIOColorimetryNativeRGB;
            r.supportedDynamicRangeModes = kIODynamicRangeSDR;
        }
        widen(r.minFrameRate, r.maxFrameRate, rateLo, rateHi);
        widen(r.minPixelClock, r.maxPixelClock, m.clockHz, m.clockHz);
        widen(r.minLineRate, r.maxLineRate, line, line);
        if (!found || m.hTotal > r.maxHorizontalTotal) r.maxHorizontalTotal = m.hTotal;
        if (!found || m.vTotal + ext > r.maxVerticalTotal) r.maxVerticalTotal = m.vTotal + ext;
        widen(r.minHorizontalActiveClocks, r.maxHorizontalActiveClocks, m.hActive, m.hActive);
        widen(r.minHorizontalBlankingClocks, r.maxHorizontalBlankingClocks, hBlank, hBlank);
        widen(r.minHorizontalSyncOffsetClocks, r.maxHorizontalSyncOffsetClocks, hOffset, hOffset);
        widen(r.minHorizontalPulseWidthClocks, r.maxHorizontalPulseWidthClocks, hPulse, hPulse);
        widen(r.minVerticalActiveClocks, r.maxVerticalActiveClocks, m.vActive, m.vActive);
        widen(r.minVerticalBlankingClocks, r.maxVerticalBlankingClocks, m.vTotal - m.vActive, m.vTotal + ext - m.vActive);
        widen(r.minVerticalSyncOffsetClocks, r.maxVerticalSyncOffsetClocks, vOffset, vOffset);
        widen(r.minVerticalPulseWidthClocks, r.maxVerticalPulseWidthClocks, vPulse, vPulse);
        found = true;
    }
    if (found && vrr) r.supportedSyncFlags |= kBsRangeSupportsVRR;
    if (found && hdr) {
        r.supportedBitsPerColorComponent |= kIOBitsPerColorComponent10;
        r.supportedColorimetryModes |= kIOColorimetryBT2020;
        r.supportedDynamicRangeModes |= kIODynamicRangeHDR10;
    }
    IOLockUnlock(stateLock_);
    return found;
}
IOItemCount KmsHead::modeCount() const {
    IOLockLock(stateLock_);
    IOItemCount count = 1;
    if (live()) {
        count = cur_.modeCount + twinCount() + (clamshell_ ? 1 : 0);
        for (unsigned i = 0; i < cur_.modeCount; ++i) if (hdr10Offered(i)) count += twinOffered(i) ? 2 : 1;   // #1028
    }
    IOLockUnlock(stateLock_);
    return count;
}
IOReturn KmsHead::modes(IODisplayModeID *ids) const {
    if (!ids) return kIOReturnBadArgument;
    IOLockLock(stateLock_);
    if (live()) {
        unsigned n = 0;
        for (unsigned i = 0; i < cur_.modeCount; ++i) ids[n++] = idAt(i, false);
        for (unsigned i = 0; i < cur_.modeCount; ++i) if (twinOffered(i)) ids[n++] = idAt(i, true);  // #838
        for (unsigned i = 0; i < cur_.modeCount; ++i) {   // After every SDR mode, so those keep their places (#1028)
            if (!hdr10Offered(i)) continue;
            ids[n++] = idAt(i, false, true);
            if (twinOffered(i)) ids[n++] = idAt(i, true, true);
        }
        if (clamshell_) ids[n] = offlineMode;   // #572: after the connector's modes
    } else {
        ids[0] = offlineMode;
    }
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
namespace {
uint32_t refresh1616(const BsxeKmsMode &m) { return uint32_t((uint64_t(m.refreshMilliHz) << 16) / 1000); }
}
IOReturn KmsHead::information(IODisplayModeID mode, IODisplayModeInformation *info) const {
    if (!info) return kIOReturnBadArgument;
    if (mode == currentAlias) currentMode(&mode);  // the listed current mode, or the offline one
    IOLockLock(stateLock_);
    unsigned index = 0;
    uint32_t width = 0, height = 0;
    const ScaledMode *scaled = nullptr;
    bool hdr10 = false;
    const bool listed = resolve(mode, index, nullptr, width, height, &scaled, &hdr10);
    const bool offline = offlineListed();
    IOReturn status = kIOReturnBadArgument;
    if (listed || (offline && mode == offlineMode)) {
        bzero(info, sizeof(*info));
        info->maxDepthIndex = 0;
        info->flags = kDisplayModeValidFlag;
        if (scaled) {
            // #1043: the buffer's size, as IONDRVFramebuffer::getResInfoForDetailed reports a scaled timing. Not
            // Native or Default, and CoreDisplay decides HiDPI for it from the override entry that asked for it.
            info->nominalWidth = width; info->nominalHeight = height;
            info->refreshRate = refresh1616(cur_.modes[index]);
            info->flags |= kDisplayModeSafeFlag;
            info->imageWidth = UInt16(cur_.widthMm > 0xffff ? 0 : cur_.widthMm);
            info->imageHeight = UInt16(cur_.heightMm > 0xffff ? 0 : cur_.heightMm);
        } else if (listed) {
            const BsxeKmsMode &m = cur_.modes[index];
            info->nominalWidth = m.hActive; info->nominalHeight = m.vActive;
            info->refreshRate = refresh1616(m);
            info->flags |= kDisplayModeSafeFlag;
            // #47 G9: every refresh rate at the preferred mode's size is HiDPI-capable;
            // the preferred mode alone is Native. #120: Default is the mode the bridge
            // flags as the claim's (the one already running), else the preferred one.
            for (uint32_t i = 0; i < cur_.modeCount && i < kBsxeKmsMaxModes; ++i) {
                const BsxeKmsMode &p = cur_.modes[i];
                if ((p.flags & kBsxeKmsModePreferred) && p.hActive == m.hActive && p.vActive == m.vActive) {
                    info->flags |= kDisplayModeValidForHiResFlag;
                    break;
                }
            }
            // Not on an HDR10 twin (#1028): Native and Default name the mode a display comes up in, and the head
            // sets an HDR10 twin with the 'l10r' buffer alone (BigSurfHeadFramebuffer::setModeGated refuses it at
            // depth 0). macOS reaches the twin from the SDR mode, by the dynamic range it asks for.
            if ((m.flags & kBsxeKmsModePreferred) && !hdr10) info->flags |= kDisplayModeNativeFlag;
            if (index == defaultIndex() && !hdr10) info->flags |= kDisplayModeDefaultFlag;
            // #120 H: the sink's size in mm (Linux's display_info, from the EDID), as
            // AppleIntelFramebuffer reports it. WindowServer's CoreDisplay (25G241
            // build_mode_list_if_needed 0x7ff8053e2e8f, isDisplayDeviceHIDPI
            // 0x7ff8053e361b) calls a built-in display HiDPI when the current mode is at
            // least 2048x1536 and these give more than 160 dpi; then the Default flag of
            // each mode moves to its 2x copy, so with no stored setting the desktop
            // comes up at 1440x960 2x on whichever mode is current. Without a size it
            // stays 1x.
            info->imageWidth = UInt16(cur_.widthMm > 0xffff ? 0 : cur_.widthMm);
            info->imageHeight = UInt16(cur_.heightMm > 0xffff ? 0 : cur_.heightMm);
        }
        status = kIOReturnSuccess;
    }
    IOLockUnlock(stateLock_);
    return status;
}
IOReturn KmsHead::pixelInformation(IODisplayModeID mode, IOPixelInformation *info) const {
    if (!info) return kIOReturnBadArgument;
    if (mode == currentAlias) currentMode(&mode);  // the listed current mode, or the offline one
    IOLockLock(stateLock_);
    unsigned index = 0;
    uint32_t width = 0, height = 0;   // the head buffer's: the active size, or a scaled mode's (#1043); 0 offline
    const bool listed = resolve(mode, index, nullptr, width, height);
    const bool offline = offlineListed();
    IOReturn status = kIOReturnBadArgument;
    if (listed || (offline && mode == offlineMode)) {
        bzero(info, sizeof(*info));
        info->bytesPerRow = uint32_t(pitchFor(width)); info->bitsPerPixel = 32;
        info->pixelType = kIORGBDirectPixels; info->componentCount = 3; info->bitsPerComponent = 8;
        info->componentMasks[0] = 0x00ff0000; info->componentMasks[1] = 0x0000ff00; info->componentMasks[2] = 0x000000ff;
        strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
        info->activeWidth = width; info->activeHeight = height;
        status = kIOReturnSuccess;
    }
    IOLockUnlock(stateLock_);
    return status;
}
// BsxeKmsMode → detailed timing V2, as the panel timing (min = max = the clock);
// offline: the timing IOGraphics takes as the offline mode (F:7778-7822).
IOReturn KmsHead::timing(IODisplayModeID mode, IOTimingInformation *info) const {
    if (!info) return kIOReturnBadArgument;
    if (mode == currentAlias) currentMode(&mode);  // the listed current mode, or the offline one
    IOLockLock(stateLock_);
    unsigned index = 0;
    bool twin = false, hdr10 = false;
    uint32_t width = 0, height = 0;
    const ScaledMode *scaled = nullptr;
    const bool listed = resolve(mode, index, &twin, width, height, &scaled, &hdr10);
    const bool offline = offlineListed();
    IOReturn status = kIOReturnBadArgument;
    if (offline && mode == offlineMode) {
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDApple_0x0_0hz_Offline;
        status = kIOReturnSuccess;
    } else if (listed) {
        fillTiming(cur_.modes[index], index, twin, hdr10, info);
        if (scaled) {   // #1043: the timing CoreDisplay sent: the listed one with the buffer's size and its mode ID
            auto &d = info->detailedInfo.v2;
            info->flags |= kIOScalingInfoValid;
            d.horizontalScaled = width; d.verticalScaled = height; d.scalerFlags = scaled->scalerFlags;
            d.__reservedA[0] = uint32_t(scaled->id);   // detailedTimingModeID (IOGraphicsTypesPrivate.h)
        }
        status = kIOReturnSuccess;
    }
    IOLockUnlock(stateLock_);
    return status;
}
// Under stateLock_: a listed mode's detailed timing V2 (its twin's with the blanking extension).
void KmsHead::fillTiming(const BsxeKmsMode &m, unsigned index, bool twin, bool hdr10, IOTimingInformation *info) const {
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags = kIODetailedTimingValid;
    auto &d = info->detailedInfo.v2;
    d.pixelClock = d.minPixelClock = d.maxPixelClock = m.clockHz;
    d.horizontalActive = m.hActive; d.horizontalBlanking = m.hTotal - m.hActive;
    d.horizontalSyncOffset = m.hSyncStart - m.hActive; d.horizontalSyncPulseWidth = m.hSyncEnd - m.hSyncStart;
    d.verticalActive = m.vActive; d.verticalBlanking = m.vTotal - m.vActive;
    d.verticalSyncOffset = m.vSyncStart - m.vActive; d.verticalSyncPulseWidth = m.vSyncEnd - m.vSyncStart;
    d.horizontalSyncConfig = (m.sync & kBsxeKmsSyncHPos) ? kIOSyncPositivePolarity : 0;
    d.verticalSyncConfig = (m.sync & kBsxeKmsSyncVPos) ? kIOSyncPositivePolarity : 0;
    d.signalConfig = kIODigitalSignal;
    if (twin) {   // #838: WindowServer's VRR flag (extension != 0, SDR-class dynamic range; CONTRACT.md (a))
        d.verticalBlankingExtension = extensionOf(index);
        d.dynamicRange = kIODynamicRangeSDR;
    }
    if (hdr10Offered(index)) {   // The mode and its HDR10 twin differ in colorimetry and dynamic range alone (#1028)
        d.pixelEncoding = kIOPixelEncodingRGB444;
        d.bitsPerColorComponent = kIOBitsPerColorComponent10;
        d.colorimetry = hdr10 ? kIOColorimetryBT2020 : kIOColorimetryNativeRGB;
        d.dynamicRange = hdr10 ? kIODynamicRangeHDR10 : kIODynamicRangeSDR;
    }
}
// #1043, under stateLock_ (declared in KmsHead.hpp).
bool KmsHead::resolve(IODisplayModeID mode, unsigned &index, bool *twin, uint32_t &width, uint32_t &height,
                      const ScaledMode **scaled, bool *hdr10) const {
    if (scaled) *scaled = nullptr;
    if (hdr10) *hdr10 = false;   // a scaled mode's base is a listed SDR timing (scaledTiming)
    if (indexOf(mode, index, twin, hdr10)) {
        width = cur_.modes[index].hActive; height = cur_.modes[index].vActive;
        return true;
    }
    const ScaledMode *found = nullptr;
    for (unsigned i = 0; i < scaledCount_ && !found; ++i) if (scaled_[i].id == mode) found = &scaled_[i];
    if (!found && scaledNow_.id && scaledNow_.id == mode) found = &scaledNow_;   // lit, and left out of a later list
    if (!found || !indexOf(found->base, index, twin)) return false;
    width = found->width; height = found->height;
    if (scaled) *scaled = found;
    return true;
}
bool KmsHead::scaledTiming(const IODetailedTimingInformationV2 &d, unsigned &index, bool &twin) const {
    if (!scalerReady() || !cur_.connected) return false;
    const uint32_t width = d.horizontalScaled, height = d.verticalScaled;
    if (!width || !height || width > scalerMaxWidth || height > scalerMaxHeight) return false;
    // Stretch-to-fit is the only scaler flag taken: the whole buffer always fills the whole panel.
    if (d.horizontalScaledInset || d.verticalScaledInset || (d.scalerFlags & ~uint32_t(kIOScaleStretchToFit))) return false;
    for (unsigned i = 0; i < cur_.modeCount && i < kBsxeKmsMaxModes; ++i) {
        const BsxeKmsMode &m = cur_.modes[i];
        if (d.pixelClock != m.clockHz || d.horizontalActive != m.hActive || d.verticalActive != m.vActive ||
            d.horizontalBlanking != m.hTotal - m.hActive || d.verticalBlanking != m.vTotal - m.vActive ||
            d.horizontalSyncOffset != m.hSyncStart - m.hActive || d.verticalSyncOffset != m.vSyncStart - m.vActive ||
            d.horizontalSyncPulseWidth != m.hSyncEnd - m.hSyncStart || d.verticalSyncPulseWidth != m.vSyncEnd - m.vSyncStart)
            continue;
        const bool asTwin = d.verticalBlankingExtension != 0;
        if (asTwin && (!twinOffered(i) || d.verticalBlankingExtension != extensionOf(i))) continue;
        if (width == m.hActive && height == m.vActive) return false;   // not scaled: the listed mode itself
        // The buffer keeps the panel's aspect ratio (its height is the width's, rounded to a line), so the plane
        // scaler uses one factor for both axes; 2560x1706 on 2880x1920 passes, 1024x768 does not.
        const uint64_t a = uint64_t(height) * m.hActive, b = uint64_t(width) * m.vActive;
        if ((a > b ? a - b : b - a) > m.hActive) return false;
        index = i; twin = asTwin;
        return true;
    }
    return false;
}
bool KmsHead::scalerInfo(IODisplayScalerInformation &info) const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_);
    const bool ready = scalerReady();
    IOLockUnlock(stateLock_);
    if (!ready) return false;
    bzero(&info, sizeof(info));
    info.scalerFeatures = kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels;
    info.maxHorizontalPixels = scalerMaxWidth; info.maxVerticalPixels = scalerMaxHeight;
    return true;
}
IOReturn KmsHead::validateDetailedTiming(void *description, IOByteCount size) const {
    if (!description || !stateLock_) return kIOReturnBadArgument;
    // The timing is copied out and the info copied in: IOFBDisplayModeDescription is packed to 4 bytes, so its
    // members are not aligned for their types.
    const bool full = size == sizeof(IOFBDisplayModeDescription);
    IODetailedTimingInformationV2 d;
    if (full) memcpy(&d, static_cast<const uint8_t *>(description) + offsetof(IOFBDisplayModeDescription, timingInfo) +
                             offsetof(IOTimingInformation, detailedInfo), sizeof(d));
    else if (size == sizeof(d)) memcpy(&d, description, sizeof(d));
    else return kIOReturnBadArgument;
    IOLockLock(stateLock_);
    unsigned index = 0; bool twin = false;
    const bool taken = scaledTiming(d, index, twin);
    if (taken && full) {   // as IONDRVFramebuffer::getResInfoForDetailed: the scaled size is the mode's size
        IODisplayModeInformation info;
        bzero(&info, sizeof(info));
        info.nominalWidth = d.horizontalScaled; info.nominalHeight = d.verticalScaled;
        info.refreshRate = refresh1616(cur_.modes[index]);
        info.maxDepthIndex = 0;
        info.flags = kDisplayModeValidFlag | kDisplayModeSafeFlag;
        info.imageWidth = UInt16(cur_.widthMm > 0xffff ? 0 : cur_.widthMm);
        info.imageHeight = UInt16(cur_.heightMm > 0xffff ? 0 : cur_.heightMm);
        memcpy(static_cast<uint8_t *>(description) + offsetof(IOFBDisplayModeDescription, info), &info, sizeof(info));
    }
    IOLockUnlock(stateLock_);
    return taken ? kIOReturnSuccess : kIOReturnUnsupported;
}
IOReturn KmsHead::setDetailedTimings(OSArray *timings) {
    if (!stateLock_) return kIOReturnNotReady;
    IOLockLock(stateLock_);
    scaledCount_ = scaledCapped_ = 0;
    scaledSent_ = timings ? timings->getCount() : 0;
    // Every entry is checked, also past maxScaled, so the tally tells a capped entry from a refused one.
    for (unsigned i = 0; i < scaledSent_; ++i) {
        const OSData *data = OSDynamicCast(OSData, timings->getObject(i));
        if (!data || data->getLength() < sizeof(IODetailedTimingInformationV2)) continue;
        IODetailedTimingInformationV2 d;   // copied out: an OSData's bytes carry no alignment
        memcpy(&d, data->getBytesNoCopy(), sizeof(d));
        const IODisplayModeID id = IODisplayModeID(d.__reservedA[0]);   // detailedTimingModeID
        unsigned index = 0; bool twin = false;
        // Only IDs of Apple's reserved range (kIODisplayModeIDReservedBase and up) are kept: they cannot be a
        // listed ID, the offline mode or the current alias.
        if (uint32_t(id) < 0x80000000u || !scaledTiming(d, index, twin)) continue;
        if (scaledCount_ == maxScaled) { ++scaledCapped_; continue; }
        scaled_[scaledCount_++] = ScaledMode{id, idAt(index, twin), d.horizontalScaled, d.verticalScaled, d.scalerFlags};
    }
    // The lit scaled mode under its ID in the new list (CoreDisplay renumbers on a rebuild), as
    // IONDRVFramebuffer::setDetailedTimings looks the current timing up again.
    for (unsigned i = 0; scaledNow_.id && i < scaledCount_; ++i) {
        const ScaledMode &s = scaled_[i];
        if (s.base == scaledNow_.base && s.width == scaledNow_.width && s.height == scaledNow_.height) { scaledNow_ = s; break; }
    }
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
KmsHead::ScaledTally KmsHead::scaledTally() const {
    if (!stateLock_) return ScaledTally{};
    IOLockLock(stateLock_);
    const ScaledTally t{scaledSent_, scaledCount_, scaledCapped_};
    IOLockUnlock(stateLock_);
    return t;
}
bool KmsHead::scaledMode(IODisplayModeID mode) const {
    if (!stateLock_) return false;
    unsigned index = 0; uint32_t width = 0, height = 0;
    const ScaledMode *scaled = nullptr;
    IOLockLock(stateLock_); resolve(mode, index, nullptr, width, height, &scaled); IOLockUnlock(stateLock_);
    return scaled != nullptr;
}
bool KmsHead::scaledCurrent() const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_); const bool value = scaledNow_.id != 0; IOLockUnlock(stateLock_);
    return value;
}
IOReturn KmsHead::currentMode(IODisplayModeID *mode) const {
    if (!mode) return kIOReturnBadArgument;
    IOLockLock(stateLock_);
    const bool offline = !live();
    // Online before the first modeset: the preferred mode (listed first) [inferred, S2v]. #572: a lid-closed head
    // keeps its lit mode until the offline set disables it, then reports offlineMode.
    const bool twin = !offline && twinCurrent_ && current_ < cur_.modeCount && twinOffered(current_);   // #838
    const bool hdr10 = !offline && hdr10Current_ && current_ < cur_.modeCount && hdr10Offered(current_);   // #1028
    *mode = offline || (clamshell_ && current_ >= cur_.modeCount)
                ? offlineMode
                : idAt(current_ < cur_.modeCount ? current_ : 0, twin, hdr10);
    // #1043: a scaled mode is current under its own ID while its timing is the lit one
    unsigned index = 0; bool scaledTwin = false; uint32_t width = 0, height = 0;
    if (*mode != offlineMode && scaledNow_.id && resolve(scaledNow_.id, index, &scaledTwin, width, height) &&
        index == current_ && scaledTwin == twin)
        *mode = scaledNow_.id;
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
// stateLock_ held: the pinned mode (#529) while listed, else the snapshot's Default-flagged mode, else the preferred one;
// kBsxeKmsMaxModes when neither is listed.
unsigned KmsHead::defaultIndex() const {
    for (unsigned i = 0; defaultPin_.set && i < cur_.modeCount && i < kBsxeKmsMaxModes; ++i) {
        const BsxeKmsMode &m = cur_.modes[i];
        if (m.hActive == defaultPin_.hActive && m.vActive == defaultPin_.vActive &&
            m.refreshMilliHz == defaultPin_.refreshMilliHz)
            return i;
    }
    unsigned preferred = kBsxeKmsMaxModes;
    for (unsigned i = 0; i < cur_.modeCount && i < kBsxeKmsMaxModes; ++i) {
        if (cur_.modes[i].flags & kBsxeKmsModeDefault) return i;
        if ((cur_.modes[i].flags & kBsxeKmsModePreferred) && preferred == kBsxeKmsMaxModes) preferred = i;
    }
    return preferred;
}
void KmsHead::setDefaultMode(IODisplayModeID mode) {
    IOLockLock(stateLock_);
    unsigned index = 0;
    if (indexOf(mode, index)) {
        const BsxeKmsMode &m = cur_.modes[index];
        defaultPin_ = DefaultPin{true, m.hActive, m.vActive, m.refreshMilliHz};
    }
    IOLockUnlock(stateLock_);
}
IOReturn KmsHead::startupMode(IODisplayModeID *mode) const {
    if (!mode) return kIOReturnBadArgument;
    IOLockLock(stateLock_);
    const unsigned d = defaultIndex();
    *mode = bound_ && cur_.connected && cur_.modeCount ? idAt(d < cur_.modeCount ? d : 0, false) : offlineMode;
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
// #595: the Valid, Safe and Default bits WindowServer gets for a mode. IOFramebuffer::extGetInformationForDisplayMode
// replaces those three bits of information()'s flags with IODisplay::getConnectFlagsForDisplayMode's answer
// (IOFramebuffer.cpp:11478-11485), which is the framebuffer's connectFlags, or Valid|Safe when it is unsupported
// (IODisplay.cpp:916-941). Without this the Default flag never left the driver and CoreDisplay chose its own.
IOReturn KmsHead::connectFlags(IODisplayModeID mode, IOOptionBits *flags) const {
    if (!flags) return kIOReturnBadArgument;
    if (mode == currentAlias) currentMode(&mode);
    IOLockLock(stateLock_);
    unsigned index = 0;
    bool twin = false;   // #838: a twin is never the Default mode
    uint32_t width = 0, height = 0;
    const ScaledMode *scaled = nullptr;   // #1043: nor is a scaled mode
    bool hdr10 = false;                   // #1028: nor is an HDR10 twin (see information)
    const bool listed = resolve(mode, index, &twin, width, height, &scaled, &hdr10);
    if (listed)
        *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                 (!twin && !scaled && !hdr10 && index == defaultIndex() ? kDisplayModeDefaultFlag : 0);
    IOLockUnlock(stateLock_);
    return listed ? kIOReturnSuccess : kIOReturnUnsupported;   // the offline mode keeps IODisplay's Valid|Safe
}
bool KmsHead::geometry(IODisplayModeID mode, uint32_t &width, uint32_t &height, uint64_t &pitch, uint32_t &epoch) const {
    IOLockLock(stateLock_);
    unsigned index = 0;
    const bool listed = resolve(mode, index, nullptr, width, height);
    if (listed) { pitch = pitchFor(width); epoch = cur_.epoch; }
    IOLockUnlock(stateLock_);
    return listed;
}
bool KmsHead::currentGeometry(uint32_t &width, uint32_t &height, uint64_t &pitch) const {
    IOLockLock(stateLock_);
    const bool set = bound_ && cur_.connected && current_ < cur_.modeCount;
    if (set) {
        width = cur_.modes[current_].hActive; height = cur_.modes[current_].vActive;
        if (scaledNow_.id) { width = scaledNow_.width; height = scaledNow_.height; }   // #1043: the head buffer's size
        pitch = pitchFor(width);
    }
    IOLockUnlock(stateLock_);
    return set;
}
// The ten numbers of BigSurfPanelTiming (PanelFacts.hpp order) of the current mode.
bool KmsHead::currentTiming(PanelTiming &t) const {
    IOLockLock(stateLock_);
    const bool set = bound_ && cur_.connected && current_ < cur_.modeCount;
    if (set) {
        const BsxeKmsMode &m = cur_.modes[current_];
        t = PanelTiming{};
        t.field[PixelClockHz] = m.clockHz; t.field[HActive] = m.hActive; t.field[HTotal] = m.hTotal;
        t.field[HSyncStart] = m.hSyncStart; t.field[HSyncEnd] = m.hSyncEnd; t.field[VActive] = m.vActive;
        t.field[VTotal] = m.vTotal; t.field[VSyncStart] = m.vSyncStart; t.field[VSyncEnd] = m.vSyncEnd;
        t.field[SyncFlags] = m.sync & (kBsxeKmsSyncHPos | kBsxeKmsSyncVPos);
    }
    IOLockUnlock(stateLock_);
    return set;
}
// A blocking commit; an armed flip completes inside it (the bridge waits for
// its latch). -ESTALE: the ID belongs to an older epoch than the bridge's.
// #121 B2: 1 = only the rate changed, the plane kept its surface.
// #128 X5b-2: a format other than 'BGRA' goes through version 5's setModeFormat.
IOReturn KmsHead::setMode(uint32_t epoch, IODisplayModeID mode, void *memory, uint64_t pitch, bool *planeKept,
                          uint32_t format) {
    if (!ops_) return kIOReturnNotReady;
    const bool formatted = version_ >= 5 && ops_->setModeFormat;
    if (format != kBsxeKmsFormatBGRA && !formatted) return kIOReturnUnsupported;
    unsigned index = 0;
    bool twin = false;   // #838: the bridge turns VRR on for an SDR twin and off for every other mode
    bool hdr10 = false;  // and HDR10 on for an HDR10 twin, off for every other mode (#1028)
    uint32_t width = 0, height = 0;
    const ScaledMode *entry = nullptr;
    ScaledMode scaled{};   // #1043: the scaled mode asked for (id 0: a listed one); memory is then its buffer
    IOLockLock(stateLock_);
    const bool listed = resolve(mode, index, &twin, width, height, &entry, &hdr10), offline = !live();
    if (entry) scaled = *entry;
    const uint32_t activeWidth = listed ? cur_.modes[index].hActive : 0, activeHeight = listed ? cur_.modes[index].vActive : 0;
    const bool scalable = scalerReady();
    IOLockUnlock(stateLock_);
    // #969: an ID the latched snapshot does not list (an old position ID among them) selects nothing
    if (!listed) return offline ? kIOReturnNotReady : kIOReturnUnsupported;
    if (scaled.id && !scalable) return kIOReturnUnsupported;
    // The VRR twin of an HDR10 twin runs at the mode's fixed rate. WindowServer counts a mode as variable only when
    // its dynamicRange is 0, SDR or TraditionalGammaSDR (CoreDisplay build_mode_list_if_needed, 25G241), so it
    // sends this one no present times; with Linux's VRR on, every frame without a flip would last until vmax under
    // a client that schedules for the fixed rate.
    const uint32_t request = index | (twin && !hdr10 ? kBsxeKmsModeVrr : 0) | (hdr10 ? kBsxeKmsModeHdr10 : 0);
    auto commit = [&](uint32_t e) {
        return scaled.id ? ops_->setModeSource(head_, e, request, memory, pitch, format, width, height)
               : formatted ? ops_->setModeFormat(head_, e, request, memory, pitch, format)
                           : ops_->setMode(head_, e, request, memory, pitch);
    };
    int error = commit(epoch);
    uint32_t newer = 0;
    const bool same = error == -ESTALE && sameTimingNewer(epoch, index, newer);
    if (same) error = commit(newer);
    if (error < 0) return result(error);
    if (planeKept) *planeKept = error == 1;
    IOLockLock(stateLock_);
    if (cur_.epoch == epoch) { current_ = index; twinCurrent_ = twin; hdr10Current_ = hdr10; }   // #570: also after the newer epoch took the same timing
    scaledNow_ = scaled;   // #1043: what the bridge's head buffer is from here on, whichever epoch took it
    scaledActiveWidth_ = activeWidth; scaledActiveHeight_ = activeHeight;
    dead_ = 0;   // the bridge makes the head live again on a successful setMode
    IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
IOReturn KmsHead::disable() {
    if (!ops_) return kIOReturnNotReady;
    const int error = ops_->disable(head_);
    if (error) return result(error);
    IOLockLock(stateLock_); current_ = kBsxeKmsMaxModes; twinCurrent_ = hdr10Current_ = false; scaledNow_ = ScaledMode{}; IOLockUnlock(stateLock_);
    return kIOReturnSuccess;
}
bool KmsHead::reclaim(bool want) { return ops_ && version_ >= 10 && ops_->reclaim && ops_->reclaim(head_, want ? 1 : 0) == 1; }
void KmsHead::setClamshell(bool closed) {
    if (!stateLock_) return;
    IOLockLock(stateLock_); clamshell_ = closed; IOLockUnlock(stateLock_);
}
bool KmsHead::clamshell() const {
    if (!stateLock_) return false;
    IOLockLock(stateLock_); const bool value = clamshell_; IOLockUnlock(stateLock_);
    return value;
}
IOReturn KmsHead::power(bool on) { return ops_ ? result(ops_->power(head_, on)) : kIOReturnNotReady; }
IOReturn KmsHead::vblankEnable(bool on) { return ops_ ? result(ops_->vblankEnable(head_, on)) : kIOReturnNotReady; }
IOReturn KmsHead::backlight(bool set, uint32_t &level, uint32_t &max) {
    return ops_ ? result(ops_->backlight(head_, set ? 1 : 0, &level, &max)) : kIOReturnNotReady;
}
// The bridge always fills both version-2 ops; the S2v test head's table has none.
IOReturn KmsHead::backlightInfo(BsxeKmsBacklight &out) {
    if (!ops_) return kIOReturnNotReady;
    if (!ops_->backlightInfo) return kIOReturnUnsupported;
    return result(ops_->backlightInfo(head_, &out));
}
IOReturn KmsHead::check(uint32_t epoch, IODisplayModeID mode, BsxeKmsPlan &out) {
    if (!ops_) return kIOReturnNotReady;
    if (!ops_->check) return kIOReturnUnsupported;
    unsigned index = 0;   // #838: a twin's timing
    IOLockLock(stateLock_);
    const bool listed = indexOf(mode, index), offline = !live();
    IOLockUnlock(stateLock_);
    if (!listed) return offline ? kIOReturnNotReady : kIOReturnUnsupported;   // #969: as setMode
    int error = ops_->check(head_, epoch, index, &out);
    uint32_t newer = 0;
    if (error == -ESTALE && sameTimingNewer(epoch, index, newer)) error = ops_->check(head_, newer, index, &out);
    return result(error);
}
// #570 run N: the bridge's snapshot of the second 5K monitor moved six epochs in 2.8 s at boot while its mode list
// stayed the same, and WindowServer's one setMode carried the latched (older) epoch, so the bridge refused it and
// the head was never lit. Linux's commit takes the mode userspace hands it whatever a later reprobe found
// (drm_mode_setcrtc -> drm_crtc_convert_umode; drm_atomic_set_mode_prop_for_crtc), so an epoch matters only where a
// stale index would select another timing: an ID of the latched epoch whose index lists the same timing in the
// bridge's newest snapshot goes to the bridge once more with that epoch. Another timing (or no sink) stays refused
// (-ESTALE), and the newer epoch's connect change offers the head again. On the gate, as latch.
bool KmsHead::sameTimingNewer(uint32_t epoch, uint32_t index, uint32_t &newer) {
    IOLockLock(stateLock_);
    const bool latched = bound_ && cur_.connected && epoch == cur_.epoch && index < cur_.modeCount;
    if (latched) stale_ = cur_.modes[index];
    IOLockUnlock(stateLock_);
    if (!latched || ops_->snapshot(head_, &retry_) != 0) return false;
    if (!retry_.connected || index >= retry_.modeCount || index >= kBsxeKmsMaxModes || retry_.epoch == epoch) return false;
    if (!sameModeTiming(stale_, retry_.modes[index]))
        return false;
    newer = retry_.epoch;
    ++staleTaken_;
    return true;
}
IOReturn KmsHead::sdp(const uint8_t (&packet)[kBsxeKmsSdpBytes]) {
    if (!ops_) return kIOReturnNotReady;
    if (version_ < 4 || !ops_->sdp) return kIOReturnUnsupported;
    return result(ops_->sdp(head_, packet, kBsxeKmsSdpBytes));
}
IOReturn KmsHead::gamma(const uint16_t *lut, uint32_t entries) {
    if (!ops_) return kIOReturnNotReady;
    if (!gammaAllowed_ || version_ < 6 || !ops_->gamma) return kIOReturnUnsupported;
    if (entries ? entries != kBsxeKmsGammaEntries || !lut : lut != nullptr) return kIOReturnBadArgument;
    const int error = ops_->gamma(head_, lut, entries);
    return error == -EINVAL ? kIOReturnBadArgument : result(error);
}
uint32_t KmsHead::modePipeBpp(IODisplayModeID mode) const {
    if (!stateLock_) return 0;
    if (mode == currentAlias) currentMode(&mode);
    IOLockLock(stateLock_);
    unsigned i = 0;
    const uint32_t bpp = version_ >= 5 && indexOf(mode, i) ? cur_.modes[i].pipeBpp : 0;
    IOLockUnlock(stateLock_);
    return bpp;
}
int32_t KmsHead::deadReason() const {
    if (!stateLock_) return 0;
    IOLockLock(stateLock_); const int32_t value = dead_; IOLockUnlock(stateLock_);
    return value;
}
void KmsHead::ifLive(void (*fn)(void *ctx), void *ctx) const {
    if (!stateLock_ || !fn) return;
    IOLockLock(stateLock_);
    if (bound_ && !dead_) fn(ctx);
    IOLockUnlock(stateLock_);
}
// Two records alternate: the bridge accepts a flip only after the armed one's
// done has run (it waits for that latch inside the call), so a record is free
// again before it is reused, and each done names its own request.
IOReturn KmsHead::flip(void *pin, uint32_t width, uint32_t height, uint64_t pitch,
                       void (*done)(void *, uint64_t), void *ctx, uint32_t format, BsxeKmsFlipVrr *vrr) {
    if (vrr) { vrr->vrr = 0; vrr->outcome = kBsxeKmsPresentNone; vrr->minFrame = vrr->maxFrame = vrr->target = 0; }
    if (!ops_) return kIOReturnNotReady;
    if (format != kBsxeKmsFormatBGRA && version_ < 5) return kIOReturnUnsupported;
    IOSimpleLockLock(flipLock_);
    Record *record = !records_[0].armed ? &records_[0] : !records_[1].armed ? &records_[1] : nullptr;
    if (record) *record = Record{true, done, ctx, this};
    IOSimpleLockUnlock(flipLock_);
    if (!record) return kIOReturnBusy;
    const BsxeKmsFlip request{pin, width, height, pitch, &KmsHead::flipDone, record, format, 0,
                              version_ >= 8 ? vrr : nullptr};   // #841: the bridge acts on it only on the VRR twin
    const int error = ops_->flip(head_, &request);
    if (error) { // refused: done never runs
        IOSimpleLockLock(flipLock_); *record = Record{false, nullptr, nullptr, this}; IOSimpleLockUnlock(flipLock_);
    }
    return result(error);
}
// xe's interrupt thread, DRM's event_lock held: the leaf lock only, no op.
void KmsHead::flipDone(void *ctx, uint64_t tick) {
    auto record = static_cast<Record *>(ctx);
    KmsHead *self = record->owner;
    IOSimpleLockLock(self->flipLock_);
    const auto done = record->armed ? record->done : nullptr; const auto doneCtx = record->ctx;
    *record = Record{false, nullptr, nullptr, self};
    IOSimpleLockUnlock(self->flipLock_);
    if (done) done(doneCtx, tick);
}
void KmsHead::endRecords(uint64_t tick) {
    for (auto &record : records_) flipDone(&record, tick);
}
bool KmsHead::edrVsdbAdded() const {
    IOLockLock(stateLock_); const bool value = edrVsdbAdded_; IOLockUnlock(stateLock_);
    return value;
}
uint8_t KmsHead::edrSdpType() const {
    IOLockLock(stateLock_); const uint8_t value = edrSdpType_; IOLockUnlock(stateLock_);
    return value;
}
bool KmsHead::hasEdid() const {
    IOLockLock(stateLock_);
    const bool value = bound_ && cur_.connected && cur_.edidBytes >= 128;
    IOLockUnlock(stateLock_);
    return value;
}
// 128-byte blocks numbered from 1, as the panel EDID (stage2-notes).
IOReturn KmsHead::edidBlock(UInt32 block, UInt8 *data, IOByteCount *length) const {
    if (!data || !length) return kIOReturnBadArgument;
    IOLockLock(stateLock_);
    IOReturn status = kIOReturnNotReady;
    if (bound_ && cur_.connected && cur_.edidBytes >= 128) {
        status = kIOReturnBadArgument;
        if (block && block <= cur_.edidBytes / 128 && *length >= 128) {
            memcpy(data, cur_.edid + (block - 1) * 128, 128); *length = 128;
            status = kIOReturnSuccess;
        }
    }
    IOLockUnlock(stateLock_);
    return status;
}
void KmsHead::onConnect(void *ctx, uint32_t epoch) {
    auto self = static_cast<KmsHead *>(ctx);
    IOLockLock(self->stateLock_);
    const bool raise = epoch != self->raised_;
    self->raised_ = epoch;
    IOLockUnlock(self->stateLock_);
    if (raise && self->client_.connect) self->client_.connect(self->client_.ctx);
}
// Hotplug or sync work thread, no head mutex held; serialized under stateLock_ so unbind and setMode cannot leave
// BigSurfKmsHead stale (#675).
void KmsHead::onDead(void *ctx, int32_t reason) {
    auto self = static_cast<KmsHead *>(ctx);
    IOLockLock(self->stateLock_);
    if (self->bound_) {
        self->dead_ = reason;
        if (self->client_.dead) self->client_.dead(self->client_.ctx, reason);
    }
    IOLockUnlock(self->stateLock_);
}
void KmsHead::onVblank(void *ctx, uint64_t tick, uint64_t) {
    auto self = static_cast<KmsHead *>(ctx);
    if (self->client_.vblank) self->client_.vblank(self->client_.ctx, tick);
}
}
