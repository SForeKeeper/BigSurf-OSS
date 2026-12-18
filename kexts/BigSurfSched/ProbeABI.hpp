// Binary records of kern.bigsurf_sched.thread and kern.bigsurf_sched.snapshot, shared with the CLI.
#pragma once
#include <stdint.h>

namespace bss {
// kern.bigsurf_sched.thread: write a uint32 thread port name of the calling task, read this record.
struct ThreadRecord {
    uint32_t version;          // ThreadRecordVersion
    int32_t perfcontrolClass;  // thread_get_perfcontrol_class: 1 IDLE 2 KERNEL 3 REALTIME 4 BACKGROUND 5 UTILITY
                               // 6 NONUI 7 UI 8 ABOVEUI 9 USER_INITIATED
    int32_t effectiveQoS;      // proc_get_effective_thread_policy(thread, TASK_POLICY_QOS 0x35): THREAD_QOS_*
    int16_t basePri, schedPri; // thread +0x436, +0x434
    uint32_t schedMode;        // thread +0x41c: 1 REALTIME 2 FIXED 3 TIMESHARE
    uint64_t tid;              // thread_tid
};
constexpr uint32_t ThreadRecordVersion = 1;

// kern.bigsurf_sched.snapshot: one unlocked read of each processor's cached state.
struct SnapshotEntry { int32_t cpuId, state, currentPri, perfcontrolClass, urgency, reserved; };
struct Snapshot {
    uint32_t version, count;   // SnapshotVersion, entries filled
    uint64_t timeNs;           // mach_absolute_time in ns at the read
    SnapshotEntry cpu[16];
};
constexpr uint32_t SnapshotVersion = 1;
}  // namespace bss
