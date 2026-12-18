// Structure offsets of kernel 25G241 (UUID 1291D44A-C0CD-3AC7-A9E4-CA2749B33959) used by the probe and scheduler hooks.
// Each one is carried by an instruction inside a byte range of kernel-profile.json, so the profile check at
// patcher load covers it; addresses below are those of the release kernel (rel.s; the KC is +0xe8000).
#pragma once
#include <stdint.h>

namespace bss {
namespace abi {
namespace processor {
constexpr uint32_t State = 0x0;            // int32; IDLE 4, DISPATCHING 5, RUNNING 6: cmpl $0x4,(%r14) ffffff80002aa710
constexpr uint32_t Recommended = 0x6;      // bit 0: testb $0x1,0x6(%r14) ffffff80002aa7d5
constexpr uint32_t ActiveThread = 0x10;    // thread_t: ast_check ffffff80002ab1aa
constexpr uint32_t ProcessorSet = 0x28;    // movq 0x28(%r14) ffffff80002aa703; store in processor_init ffffff800029cc98
constexpr uint32_t CurrentPri = 0x30;      // int32: processor_state_update_from_running_thread ffffff800029d474
constexpr uint32_t CurrentClass = 0x38;    // int32: ffffff800029d48f
constexpr uint32_t CurrentUrgency = 0x40;  // int32: ffffff800029d49e
constexpr uint32_t CpuId = 0x48;           // int32: movl 0x48(%r14) ffffff80002aa767, cause_ast_check ffffff80003fab56
// sched_dualq_choose_thread, 25G241. thread_select consumes must_idle before attempting a steal.
constexpr uint32_t MustIdle = 0x71, BoundRunq = 0x268, BoundCount = 0x280;
constexpr uint32_t Primary = 0x618;        // processor_t: movq 0x618(%rsi) ffffff80002aa6ec
constexpr int32_t Running = 6;             // PROCESSOR_RUNNING: cmpl $0x6,(%rax) sched_SMT_balance KC ffffff8000391caf
constexpr int32_t Idle = 4;                // PROCESSOR_IDLE: cmpl $0x4,(%r14) ffffff80002aa710
constexpr int32_t Dispatching = 5;         // PROCESSOR_DISPATCHING (processor.h:154), the value between Idle and Running
}  // namespace processor
namespace pset {
constexpr uint32_t Id = 0x0;               // uint8: movzbl (%r15) processor_init ffffff800029d092
constexpr uint32_t Online = 0x8;           // int32: cmpl $0x0,0x8(%r13) ffffff80002aa6f3
constexpr uint32_t Low = 0xc;              // int32: processor_init ffffff800029d0bc, choose_processor_smt ffffff80002aa790
constexpr uint32_t High = 0x10;            // int32: ffffff800029d0c0, ffffff80002aa794
constexpr uint32_t Count = 0x14;           // int32 cpu_set_count: ffffff800029d0ad
constexpr uint32_t CpuMask = 0x28;         // cpu_bitmask: orq %r13,0x28(%r15) ffffff800029d08a (bit_set, processor.c:503)
constexpr uint32_t RecommendedMask = 0x30; // recommended_bitmask: orq %r13,0x30(%r15) ffffff800029d08e (processor.c:506)
// The idle-and-usable word choose_processor_smt tests (KC ffffff8000392874-ffffff800039287c):
// cpu_available_map & cpu_state_map[PROCESSOR_IDLE] & recommended_bitmask.
constexpr uint32_t IdleMap = 0x58;         // cpu_state_map[PROCESSOR_IDLE]
constexpr uint32_t AvailableMap = 0x70;    // cpu_available_map
// sched_lock (lck_ticket_t): thread_setrun locks pset+0x100 before calling choose_processor_smt (KC
// ffffff800038b7d4) and checks lck_ticket_owner at pset+0x10c against its ctid after (KC ffffff800038b8ee).
constexpr uint32_t SchedLock = 0x100;
// choose_processor_smt, 25G241, masks active candidates with pending scheduling ASTs.
constexpr uint32_t PendingUrgent = 0x858, PendingPreempt = 0x860;
constexpr uint32_t RunqHigh = 0x110;
constexpr uint32_t RunqCount = 0x128;     // pset_runq.count (int32): movl 0x128(%r8) sched_dualq_choose_thread ffffff800038a289
}  // namespace pset
namespace thread {
// state (int32): thread_select computes still_running as (state & 0x97) == TH_RUN right before it asks the
// avoid predicate (KC ffffff800038d925-ffffff800038d979, profile range ThreadBlockReason).
constexpr uint32_t State = 0x418;
constexpr uint32_t StillRunningMask = 0x97, Run = 0x4;   // TH_WAIT|TH_SUSP|TH_RUN|TH_TERMINATE|TH_IDLE; TH_RUN
constexpr uint32_t SchedMode = 0x41c;      // uint32: cmpl $0x1,0x41c(%rdi) thread_get_perfcontrol_class ffffff80002ab813
constexpr uint32_t SchedPri = 0x434;       // int16: cmpw $0x61,0x434(%r12) ffffff80002aa72a
constexpr uint32_t BasePri = 0x436;        // int16: movzwl 0x436(%rdi) ffffff80002ab81c
constexpr uint32_t BoundProcessor = 0x4b0; // processor_t: movq 0x4b0(%rsi) avoid KC ffffff800038abae, thread_select KC ffffff800038d935
constexpr uint32_t ThreadId = 0x728;       // uint64 thread_id: movq 0x728(%rdi) thread_tid ffffff80003b5d89
}  // namespace thread
namespace pm {
constexpr uint32_t ChooseCPU = 0xb8;       // pmDispatch_t.pmChooseCPU: movq 0xb8(%rcx) ffffff80002aa781
constexpr uint32_t ThreadGoingOffCore = 0xe0;  // ABI 102, kexts/BigSurfPower/PMABI.hpp (KDK DWARF); thread_dispatch
                                               // loads it at KC ffffff800038f90c and ffffff800038faa9 (#698)
}  // namespace pm
constexpr uint32_t CpuNumberGs = 0x20;     // cpu_number(): movl %gs:0x20,%eax ffffff80004e17e4
constexpr int TaskPolicyQoS = 0x35;        // TASK_POLICY_QOS; proc_get_effective_thread_policy handles 0x21..0x37
}  // namespace abi
}  // namespace bss
