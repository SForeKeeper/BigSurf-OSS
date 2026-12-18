// SPDX-License-Identifier: MIT
#include "DrmClientCore.hpp"

namespace bsxe {

DrmClientAdmit drmClientAdmit(const DrmClientCaller &who) {
    if (who.type != kDrmClientType) return DrmClientAdmit::WrongType;
    if (!who.is64) return DrmClientAdmit::Not64Bit;
    if (!who.root && !who.admin) return DrmClientAdmit::NotAdmin;
    return DrmClientAdmit::Ok;
}

void DrmClientCore::init(const DrmClientOps &ops) {
    ops_ = ops;
    __atomic_store_n(&minor_, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&state_, 0u, __ATOMIC_RELEASE);
}

bool DrmClientCore::enter() {
    uint32_t s = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    for (;;) {
        if (s & (kClosed | kRevoked)) return false;
        if ((s & kCountMask) == kCountMask) return false;  // cannot happen with IOKit's thread counts
        if (__atomic_compare_exchange_n(&state_, &s, s + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
}

void DrmClientCore::leave() { __atomic_fetch_sub(&state_, 1u, __ATOMIC_ACQ_REL); }

int DrmClientCore::start() {
    if (!enter()) return kDrmENXIO;
    int err = 0;
    if (minor() >= 0) {
        err = kDrmEBUSY;
    } else {
        int m = -1;
        err = ops_.open(ops_.ctx, kDrmClientNode, &m);
        if (err == 0 && m < 0) err = kDrmENXIO;
        if (err == 0) __atomic_store_n(&minor_, m, __ATOMIC_RELEASE);
    }
    leave();
    return err;
}

namespace {

DrmClientStatus answer(DrmClientCall &c, int err, uint32_t written) {
    c.scalarOut[0] = static_cast<uint64_t>(err);
    c.scalarOutCount = 1;
    c.structOutSize = written;
    return DrmClientStatus::Done;
}

DrmClientStatus refuse(DrmClientCall &c, DrmClientStatus s) {
    c.structOutSize = 0;
    return s;
}

}  // namespace

DrmClientStatus DrmClientCore::call(DrmClientCall &c) {
    if (c.selector != kDrmClientSelectorIoctl) return refuse(c, DrmClientStatus::Unsupported);
    if (c.scalarInCount != 1 || !c.scalarIn || c.scalarOutCount < 1 || !c.scalarOut)
        return refuse(c, DrmClientStatus::BadArgument);
    if (c.scalarIn[0] > 0xffffffffull) return refuse(c, DrmClientStatus::BadArgument);
    const uint32_t cmd = static_cast<uint32_t>(c.scalarIn[0]);
    const uint32_t len = drmIocLen(cmd);
    // Rule 1's bound: the word itself is refused, whatever came with it (its argument went out of line).
    if (len > kDrmClientArgMax) return answer(c, kDrmENOTTY, 0);
    if (c.structInDescriptor || c.structOutDescriptor) return refuse(c, DrmClientStatus::BadArgument);
    const uint32_t wantIn = (cmd & kDrmIocIn) ? len : 0;
    const uint32_t wantOut = (cmd & kDrmIocOut) ? len : 0;
    if (c.structInSize != wantIn || c.structOutSize != wantOut) return refuse(c, DrmClientStatus::BadArgument);
    if ((wantIn && !c.structIn) || (wantOut && !c.structOut)) return refuse(c, DrmClientStatus::BadArgument);

    if (!enter()) return answer(c, kDrmENXIO, 0);
    const int m = minor();
    if (m < 0) {
        leave();
        return answer(c, kDrmENXIO, 0);
    }
    // XNU's ioctl(2) hands the driver a zeroed kernel buffer for a word without IOC_IN, and a word of length 0 still
    // gets a pointer to scratch space.
    uint64_t small = 0;
    void *data = len ? ops_.alloc(ops_.ctx, len) : &small;
    if (!data) {
        leave();
        return answer(c, kDrmENOMEM, 0);
    }
    if (wantIn)
        byteCopy(data, c.structIn, len);
    else if (len)
        byteZero(data, len);
    int err = ops_.ioctl(ops_.ctx, m, cmd, data);
    if (err < 0) err = kDrmEINTR;
    uint32_t written = 0;
    if (err == 0 && wantOut) {
        byteCopy(c.structOut, data, wantOut);
        written = wantOut;
    }
    if (len) ops_.release(ops_.ctx, data, len);
    leave();
    return answer(c, err, written);
}

void DrmClientCore::revoke() { __atomic_fetch_or(&state_, kRevoked, __ATOMIC_ACQ_REL); }

bool DrmClientCore::close() {
    const uint32_t before = __atomic_fetch_or(&state_, kClosed, __ATOMIC_ACQ_REL);
    if (before & kClosed) return false;
    while (inflight() != 0) ops_.pause(ops_.ctx);
    const int m = __atomic_exchange_n(&minor_, -1, __ATOMIC_ACQ_REL);
    if (m >= 0) ops_.close(ops_.ctx, m);
    return true;
}

}  // namespace bsxe
