// SPDX-License-Identifier: MIT
// D2 (#98) open records of the DRM node transport.
//
// One record per open of a node, keyed by its clone minor (256..65535, glue/xnu/uapi/bsxe_devfs.cpp). A record holds
// the opener's task as an identity: the transport takes a task reference before insert() and drops the one remove()
// hands back, so the task cannot be freed and its address reused while the record exists. Identity is that task, not
// the pid: a pid the system reuses for another process cannot alias a record (ownedBy compares tasks), and a record
// whose task is exiting still closes normally (nothing here touches the task). pid and name are labels only.
//
// Not thread-safe: the transport holds its own lock around every call (the table never sleeps and never calls out).
// The task reference is taken and dropped by the caller outside that lock. Zeroed storage is an empty table.
//
// refs counts entries in flight on the record (ioctl, read, poll); a close marks the record closing (no new
// acquire), waits until refs is 0, then calls the driver and removes it.
#ifndef BSXE_OPENTABLE_HPP
#define BSXE_OPENTABLE_HPP

#include "Core.hpp"

namespace bsxe {

struct OpenRecord {
    int32_t minor;      // 0 free, -1 deleted (probe chains continue past it), else the open's clone minor
    uint32_t refs;      // entries in flight
    const void *task;   // the opener's task (a reference the transport holds)
    int32_t pid;        // label
    uint32_t maps;      // user mappings made through this open and not yet released
    uint64_t mapBytes;
    uint64_t serial;    // 1, 2, ... in open order (label)
    bool closing;
    char name[17];      // label (proc_selfname, cut)
};

class OpenTable {
public:
    static constexpr unsigned kSlots = 1024;
    static constexpr int32_t kMinorFirst = 256;    // open minors start after the 256 node minors
    static constexpr int32_t kMinorEnd = 65536;    // exclusive

    void init();

    // 0; kEINVAL (minor out of range or no task); kEEXIST (a live record has this minor); kENFILE (table full).
    int insert(int32_t minor, const void *task, int32_t pid, const char *name);
    // One more entry in flight on the record: 0, or kEBADF (no such record, or it is closing).
    int acquire(int32_t minor);
    // One entry fewer; returns the entries still in flight (0 when the record is gone or had none).
    uint32_t release(int32_t minor);
    // Marks the record closing and reports its entries in flight: 0, or kEBADF (no record).
    int beginClose(int32_t minor, uint32_t &refsOut);
    uint32_t refs(int32_t minor) const;
    // Frees the record and hands back its task reference for the caller to drop. False when there is none.
    bool remove(int32_t minor, const void *&taskOut);
    // True when the record exists and was opened by this task.
    bool ownedBy(int32_t minor, const void *task) const;
    // A user mapping made (+1, +bytes) or released (-1, -bytes) through the record; false when there is none.
    bool noteMap(int32_t minor, int countDelta, int64_t bytesDelta);
    const OpenRecord *find(int32_t minor) const;
    unsigned live() const { return live_; }
    unsigned countTask(const void *task) const;

private:
    int slotOf(int32_t minor) const;
    OpenRecord slots_[kSlots];
    unsigned live_;
    uint64_t serial_;
};

}  // namespace bsxe

#endif
