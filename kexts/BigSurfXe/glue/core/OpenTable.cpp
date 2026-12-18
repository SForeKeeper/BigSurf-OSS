// SPDX-License-Identifier: MIT
#include "OpenTable.hpp"

#include "UapiGate.hpp"  // errno values

namespace bsxe {

namespace {
constexpr int32_t kFree = 0;
constexpr int32_t kDeleted = -1;

unsigned home(int32_t minor) { return static_cast<unsigned>(minor) % OpenTable::kSlots; }
}  // namespace

void OpenTable::init() { byteZero(this, sizeof *this); }

int OpenTable::slotOf(int32_t minor) const {
    if (minor < kMinorFirst || minor >= kMinorEnd) return -1;
    for (unsigned i = 0, s = home(minor); i < kSlots; ++i, s = (s + 1) % kSlots) {
        if (slots_[s].minor == kFree) return -1;  // end of the probe chain
        if (slots_[s].minor == minor) return static_cast<int>(s);
    }
    return -1;
}

int OpenTable::insert(int32_t minor, const void *task, int32_t pid, const char *name) {
    if (minor < kMinorFirst || minor >= kMinorEnd || !task) return kEINVAL;
    if (slotOf(minor) >= 0) return kEEXIST;
    if (live_ >= kSlots) return kENFILE;
    for (unsigned i = 0, s = home(minor); i < kSlots; ++i, s = (s + 1) % kSlots) {
        OpenRecord &r = slots_[s];
        if (r.minor != kFree && r.minor != kDeleted) continue;
        byteZero(&r, sizeof r);
        r.minor = minor;
        r.task = task;
        r.pid = pid;
        r.serial = ++serial_;
        copyStr(r.name, sizeof r.name, name ? name : "");
        ++live_;
        return 0;
    }
    return kENFILE;
}

int OpenTable::acquire(int32_t minor) {
    const int s = slotOf(minor);
    if (s < 0 || slots_[s].closing) return kEBADF;
    ++slots_[s].refs;
    return 0;
}

uint32_t OpenTable::release(int32_t minor) {
    const int s = slotOf(minor);
    if (s < 0 || slots_[s].refs == 0) return 0;
    return --slots_[s].refs;
}

int OpenTable::beginClose(int32_t minor, uint32_t &refsOut) {
    refsOut = 0;
    const int s = slotOf(minor);
    if (s < 0) return kEBADF;
    slots_[s].closing = true;
    refsOut = slots_[s].refs;
    return 0;
}

uint32_t OpenTable::refs(int32_t minor) const {
    const int s = slotOf(minor);
    return s < 0 ? 0 : slots_[s].refs;
}

bool OpenTable::remove(int32_t minor, const void *&taskOut) {
    taskOut = nullptr;
    const int s = slotOf(minor);
    if (s < 0) return false;
    taskOut = slots_[s].task;
    byteZero(&slots_[s], sizeof slots_[s]);
    // A free slot ends probe chains: mark it deleted unless the next slot is free too (then no chain passes it).
    slots_[s].minor = slots_[(static_cast<unsigned>(s) + 1) % kSlots].minor == kFree ? kFree : kDeleted;
    --live_;
    return true;
}

bool OpenTable::ownedBy(int32_t minor, const void *task) const {
    const int s = slotOf(minor);
    return s >= 0 && task != nullptr && slots_[s].task == task;
}

bool OpenTable::noteMap(int32_t minor, int countDelta, int64_t bytesDelta) {
    const int s = slotOf(minor);
    if (s < 0) return false;
    OpenRecord &r = slots_[s];
    r.maps = static_cast<uint32_t>(static_cast<int64_t>(r.maps) + countDelta);
    r.mapBytes = static_cast<uint64_t>(static_cast<int64_t>(r.mapBytes) + bytesDelta);
    return true;
}

const OpenRecord *OpenTable::find(int32_t minor) const {
    const int s = slotOf(minor);
    return s < 0 ? nullptr : &slots_[s];
}

unsigned OpenTable::countTask(const void *task) const {
    unsigned n = 0;
    for (const OpenRecord &r : slots_)
        if (r.minor > 0 && r.task == task) ++n;
    return n;
}

}  // namespace bsxe
