// SPDX-License-Identifier: MIT
#include "UapiFilter.hpp"

namespace bsxe {

namespace {

constexpr uint64_t kNsPerMs = 1000000;
constexpr int64_t kInt64Max = INT64_MAX;

// The argument as the driver sees it: drm_ioctl zero-extends a shorter user struct to the driver's size, so bytes
// past len read as zero.
uint64_t readZeroExt(const void *arg, size_t len, uint32_t off, uint32_t size) {
    if (!arg || size == 0 || size > sizeof(uint64_t) || off >= len) return 0;
    uint64_t v = 0;  // little-endian (x86_64)
    byteCopy(&v, static_cast<const uint8_t *>(arg) + off, len - off < size ? len - off : size);
    return v;
}

uint64_t absNsToMs(int64_t ns) { return ns <= 0 ? 0 : static_cast<uint64_t>(ns) / kNsPerMs; }

// #677 runZ3: a wait whose deadline is not after its entry (a poll: timeout 0, or an absolute deadline already
// passed, as Mesa polls a syncobj) returns at once in the driver. Its overrun budget is a non-wait entry's, 10 s from
// entry: the deadline the monitor uses is entry + (kUapiEntryMaxMs - kUapiWaitGraceMs). Before, a deadline of 0 made
// every poll in flight at a monitor tick after 5 s of uptime an overrun (over-deadline-ms = uptime).
uint64_t notBeforeEntry(uint64_t deadlineMs, uint64_t nowNs) {
    const uint64_t nowMs = nowNs / kNsPerMs;
    return deadlineMs > nowMs ? deadlineMs : nowMs + (kUapiEntryMaxMs - kUapiWaitGraceMs);
}

}  // namespace

bool UapiFilter::init(const bsxe_uapi_commands &c) {
    byteZero(this, sizeof *this);
    cmds_ = c;
    const struct {
        uint32_t cmd;
        UapiRule rule;
    } rows[] = {
        {c.version, UapiRule::Basic},
        {c.getCap, UapiRule::Basic},
        {c.setClientCap, UapiRule::Basic},
        {c.gemClose, UapiRule::Basic},
        {c.getPciinfo, UapiRule::Basic},
        {c.syncobjCreate, UapiRule::Syncobj},
        {c.syncobjDestroy, UapiRule::Syncobj},
        {c.syncobjReset, UapiRule::Syncobj},
        {c.syncobjSignal, UapiRule::Syncobj},
        {c.syncobjQuery, UapiRule::Syncobj},
        {c.syncobjTransfer, UapiRule::Syncobj},
        {c.syncobjTimelineSignal, UapiRule::Syncobj},
        {c.bsxeSurfaceWriteFence, UapiRule::Syncobj},
        {c.bsxeTdrCrumb, UapiRule::Basic},
        {c.bsxeBootArgs, UapiRule::Basic},
        {c.syncobjWait, UapiRule::Wait},
        {c.syncobjTimelineWait, UapiRule::Wait},
        {c.xeWaitUserFence, UapiRule::Wait},
        {c.primeHandleToFd, UapiRule::FdTransfer},
        {c.primeFdToHandle, UapiRule::FdTransfer},
        {c.syncobjHandleToFd, UapiRule::FdTransfer},
        {c.syncobjFdToHandle, UapiRule::FdTransfer},
        {c.syncobjEventfd, UapiRule::FdTransfer},
        {c.xeDeviceQuery, UapiRule::Xe},
        {c.xeGemCreate, UapiRule::Xe},
        {c.xeGemMmapOffset, UapiRule::Xe},
        {c.xeVmCreate, UapiRule::Xe},
        {c.xeVmDestroy, UapiRule::Xe},
        {c.xeVmBind, UapiRule::Xe},
        {c.xeExecQueueCreate, UapiRule::Xe},
        {c.xeExecQueueDestroy, UapiRule::Xe},
        {c.xeExecQueueGetProperty, UapiRule::Xe},
        {c.xeExec, UapiRule::Xe},
        {c.xeObservation, UapiRule::Observation},
        {c.nmxMmap, UapiRule::Mmap},
        {c.nmxMunmap, UapiRule::Mmap},
        {c.nmxSysfsGet, UapiRule::Sysfs},
        {c.nmxSysfsPut, UapiRule::Sysfs},
        {c.nmxDebugDump, UapiRule::DebugDump},
    };
    static_assert(sizeof rows / sizeof rows[0] <= kMaxCommands, "rule table too small");
    for (const auto &r : rows) {
        if (r.cmd == 0 || lookup(r.cmd) || sameNumber(r.cmd)) {
            count_ = 0;
            return false;
        }
        // drm_ioctl dispatches every row but the port's own: GET_PCIINFO (nmx_drm_node_ioctl), the 'N' group
        // (nmx_cdev_ioctl, bsxe_surface_fence.c), which compare the exact word.
        const bool drm = uapiIocGroup(r.cmd) == 'd' && r.cmd != c.getPciinfo;
        entries_[count_++] = Entry{r.cmd, r.rule, drm};
    }
    ready_ = c.ufenceFlagsSize > 0 && c.ufenceFlagsSize <= sizeof(uint64_t) && c.ufenceAbstimeFlag != 0;
    if (!ready_) count_ = 0;
    return ready_;
}

const UapiFilter::Entry *UapiFilter::lookup(uint32_t cmd) const {
    for (unsigned i = 0; i < count_; ++i)
        if (entries_[i].cmd == cmd) return &entries_[i];
    return nullptr;
}

const UapiFilter::Entry *UapiFilter::sameNumber(uint32_t cmd) const {
    for (unsigned i = 0; i < count_; ++i)
        if ((entries_[i].cmd & 0xffff) == (cmd & 0xffff)) return &entries_[i];
    return nullptr;
}

const UapiFilter::Entry *UapiFilter::match(uint32_t cmd) const {
    if (const Entry *e = lookup(cmd)) return e;
    const Entry *v = sameNumber(cmd);
    if (!v || !v->drmSized || uapiIocLen(cmd) > kUapiArgMax) return nullptr;
    return (v->cmd & kIocDirMask) == (cmd & kIocDirMask) ? v : nullptr;
}

uint32_t UapiFilter::canonical(uint32_t cmd) const {
    const Entry *e = ready_ ? match(cmd) : nullptr;
    return e ? e->cmd : cmd;
}

UapiDecision UapiFilter::classify(uint32_t cmd, bool isRoot) const {
    UapiDecision d{0, UapiKind::Ioctl, UapiRule::None, false};
    if (!ready_) {
        d.err = kENOTTY;
        d.rule = UapiRule::Unknown;
        d.logRefusal = true;
        return d;
    }
    const Entry *e = match(cmd);
    if (uapiIocLen(cmd) > kUapiArgMax || (!e && sameNumber(cmd))) {
        d.err = kENOTTY;
        d.rule = UapiRule::Size;
        d.logRefusal = true;
        return d;
    }
    if (!e) {
        d.err = kENOTTY;
        d.rule = UapiRule::Unknown;
        d.logRefusal = true;
        return d;
    }
    d.rule = e->rule;
    switch (e->rule) {
    case UapiRule::Basic:
    case UapiRule::Syncobj:
    case UapiRule::Xe: break;
    case UapiRule::Wait: d.kind = UapiKind::Wait; break;
    case UapiRule::FdTransfer: d.err = kEOPNOTSUPP; break;
    case UapiRule::Observation: d.err = kEACCES; break;
    case UapiRule::Mmap: d.kind = UapiKind::Mmap; break;
    case UapiRule::Sysfs: d.err = kENOTSUP; break;
    case UapiRule::DebugDump: d.err = isRoot ? 0 : kEPERM; break;
    case UapiRule::None:
    case UapiRule::Size:
    case UapiRule::Unknown: d.err = kENOTTY; break;
    }
    return d;
}

int UapiFilter::checkArgs(uint32_t cmd, const void *arg, size_t len) const {
    if (!ready_ || canonical(cmd) != cmds_.xeGemMmapOffset) return 0;
    if (!arg) return kEINVAL;
    return readZeroExt(arg, len, cmds_.gemMmapOffsetFlagsOff, sizeof(uint32_t)) == 0 ? 0 : kEINVAL;
}

bool UapiFilter::isWait(uint32_t cmd) const {
    const Entry *e = ready_ ? match(cmd) : nullptr;
    return e && e->rule == UapiRule::Wait;
}

uint64_t UapiFilter::waitDeadlineMs(uint32_t cmd, const void *arg, size_t len, uint64_t nowNs) const {
    if (!isWait(cmd) || !arg) return kUapiNoDeadline;
    cmd = canonical(cmd);
    if (cmd == cmds_.syncobjWait || cmd == cmds_.syncobjTimelineWait) {
        const uint32_t off = cmd == cmds_.syncobjWait ? cmds_.syncobjWaitTimeoutOff : cmds_.syncobjTimelineWaitTimeoutOff;
        const int64_t t = static_cast<int64_t>(readZeroExt(arg, len, off, sizeof(int64_t)));
        return t == kInt64Max ? kUapiNoDeadline : notBeforeEntry(absNsToMs(t), nowNs);
    }
    // XE_WAIT_USER_FENCE
    const int64_t t = static_cast<int64_t>(readZeroExt(arg, len, cmds_.ufenceTimeoutOff, sizeof(int64_t)));
    if (t < 0 || t == kInt64Max) return kUapiNoDeadline;
    const uint64_t flags = readZeroExt(arg, len, cmds_.ufenceFlagsOff, cmds_.ufenceFlagsSize);
    if (flags & cmds_.ufenceAbstimeFlag) return notBeforeEntry(absNsToMs(t), nowNs);
    const uint64_t rel = static_cast<uint64_t>(t);
    if (rel > UINT64_MAX - nowNs) return kUapiNoDeadline;
    return notBeforeEntry((nowNs + rel) / kNsPerMs, nowNs);
}

UapiResult uapiMapResult(bool isWait, int err, bool aborted) {
    UapiResult r{err, false, false};
    if (isWait && err == kETIMEDOUT) r.err = kETIME;
    if (isWait && aborted && (err == kEINTR || err == kERESTART)) r.err = kERESTART;
    r.etime = r.err == kETIME;
    r.restart = r.err == kERESTART;
    return r;
}

UapiPageVerdict uapiPageGuard(const uint64_t *pages, size_t n, const UapiPageOps &ops, size_t *badIndex) {
    if (badIndex) *badIndex = 0;
    if (!pages || n == 0 || !ops.bar2Check || !ops.owned) return UapiPageVerdict::Invalid;
    for (size_t i = 0; i < n; ++i) {
        if (badIndex) *badIndex = i;
        if (ops.bar2Check(ops.ctx, pages[i]) != 0) return UapiPageVerdict::RefusedBar2;
        if (!ops.owned(ops.ctx, pages[i])) return UapiPageVerdict::RefusedForeign;
    }
    if (badIndex) *badIndex = n;
    return UapiPageVerdict::Ok;
}

}  // namespace bsxe
