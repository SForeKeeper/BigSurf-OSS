// SPDX-License-Identifier: MIT
#ifndef BIGSURF_XE_STANDBY_ABI_H
#define BIGSURF_XE_STANDBY_ABI_H

#include <stdint.h>

// The runtime standby's kernel-to-kernel call from BigSurfPower to BigSurfXe: turn the display off, turn it back on,
// or sample it. BigSurfPower passes one bsxe_standby_request through IOService::callPlatformFunction and owns the
// buffer for the call; BigSurfXe fills it before returning and keeps no pointer. tools/build-xe.py copies this file
// into the Xe source tree as BigSurfPowerStandbyABI.h, so both kexts compile the same layout.
//
// The display goes off through the commit BigSurfXe's framebuffer power op uses (Linux's atomic DPMS off), and the
// display engine then idles in the DC state Linux's power-domain code selects. Xe, its user-space interface and
// the framebuffer keep running: no call here suspends the device, so nothing in macOS waits for the interval.
//
// The GT follows the display, in the order of Linux's xe_pm_runtime_suspend and xe_pm_runtime_resume: once
// DISPLAY_OFF holds a head, or finds one its framebuffer keeps dark, BigSurfXe lets the GT enter RC6 for the
// interval, and DISPLAY_ON puts the GT back as the session runs it before it relights. At GPU power level 0 or 1 the session keeps a forcewake reference on every
// GT and RC6 off; the standby releases that reference and enables RC6 the way Linux's xe_guc_rc_enable does on a
// device without GuC power conservation (xe_gt_idle_enable_c6: RC6 after 5 s without GT work). From level 2 the
// GuC owns RC6 for the whole session and the standby changes nothing. gt_rc carries that step's result and never
// changes rc or transitioned, which describe the display.
//
// What RC6 enabled this way can reach on Lunar Lake: the primary GT enters RC6 once it has had no work for the
// idle time, so a client that keeps submitting holds it in C0. The media GT does not enter its C6 (MC6) at all
// while BigSurfXe loads no GSC firmware. Linux v7.3 xe_gsc_init: "Starting from BMG the GSC is no longer needed
// for MC6 entry"; on earlier platforms, Lunar Lake among them, it fails the driver load when the firmware is
// missing. BigSurfXe's fork removes the firmware (E-FW-GSC: xe_gsc.c puts its buffer in stolen memory, for which
// BigSurfXe has no CPU mapping). Read on the Lunar Lake Surface (GuC 70.72.1, no GSC firmware loaded): host RC6
// enabled on both GTs and no media work for 64 s left MTL_MEDIA_MC6 unchanged, while GT_GFX_RC6 advanced after
// every idle period of the primary GT. rc_control, rc_state and gt_c_state show each GT's hardware state.
//
// The standby also follows macOS display sleep. There the framebuffers turn their own heads off and on, each with
// its power op on IOFramebuffer's power thread after WindowServer acknowledged the change, so WindowServer has
// stopped presenting when the head goes dark. BigSurfXe reports the two edges to the function WATCH registers:
// asleep once such an op has left no bound head lit, awake when a framebuffer asks for a head back, before that
// op's commit. BigSurfPower then issues DISPLAY_SLEPT, which turns no head off and takes the GT step for
// the heads the framebuffers hold dark (heads_asleep), and on the awake edge DISPLAY_ON, which puts the GT back
// and has no head to relight; the relight is the framebuffer's own op.
#define BSXE_STANDBY_ABI_VERSION 5U
#define BSXE_STANDBY_FUNCTION "BigSurfXeStandbyV1"
#define BSXE_STANDBY_MAX_GTS 8U
#define BSXE_STANDBY_EXEC_CLIENTS 6U
// Hardware reads of one snapshot: TRANS_VRR_CTL, DC_STATE_EN, the DMC DC5 counter, one DPCD link-status transaction,
// and four registers per GT (RC6 residency, C state, RC_CONTROL, RC_STATE). Everything else in the snapshot is
// driver state, including the forcewake reference counts.
#define BSXE_STANDBY_GT_READS 4U
#define BSXE_STANDBY_READ_BUDGET (4U + BSXE_STANDBY_GT_READS * BSXE_STANDBY_MAX_GTS)

enum bsxe_standby_action {
    BSXE_STANDBY_CAPTURE = 1,     // `before` only
    BSXE_STANDBY_DISPLAY_OFF = 2, // `before`, every lit head off, `after`
    BSXE_STANDBY_DISPLAY_ON = 3,  // `before`, every head the standby still holds relit, `after`
    BSXE_STANDBY_WATCH = 4,       // registers `watch` (null: none) atomically without a shim lock; no snapshot. rc -ENODEV without the display code
    // After the watcher's asleep edge: `before`, no head changed, the GT step when heads_asleep is not 0, `after`.
    // heads_asleep 0 means a head is lit again; nothing was changed and the caller has no standby to end.
    BSXE_STANDBY_DISPLAY_SLEPT = 5,
};

// The display-sleep watcher of BSXE_STANDBY_WATCH. asleep 1: a framebuffer's power-off left no bound head lit.
// asleep 0: a framebuffer asked for a head's power back while they were all dark; the call precedes that commit.
// BigSurfXe calls it on the thread of the framebuffer's power op (IOFramebuffer's power thread) and that thread
// must not wait for the standby: the function returns at once, never blocks and makes no call into BigSurfXe.
// The calls arrive one at a time, in the order of the edges, which alternate.
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*bsxe_standby_display_fn)(uint32_t asleep);
#ifdef __cplusplus
}
#endif

// Bits of bsxe_standby_snapshot.valid: the fields each one covers hold a reading.
enum bsxe_standby_valid {
    BSXE_STANDBY_DISPLAY_STATE = 1U << 0, // crtc_active, active_pipes, vrr_committed, psr_*, link_trained
    BSXE_STANDBY_VRR_REGISTER = 1U << 1,  // vrr_hw_enabled; absent while the transcoder's power domain is off
    BSXE_STANDBY_DC_STATE = 1U << 2,      // dc_state_en (the register) and dc_state_sw (Linux's own record of it)
    BSXE_STANDBY_RC6_POLICY = 1U << 3,
    BSXE_STANDBY_RC6_RESIDENCY = 1U << 4,
    BSXE_STANDBY_DC6_ALLOWED = 1U << 5,   // dmc_dc6_allowed
    BSXE_STANDBY_DMC_COUNTER = 1U << 6,   // dmc_dc5_count; absent while the display core is off (DC9, system suspend)
    BSXE_STANDBY_BACKLIGHT = 1U << 7,     // backlight_*
    BSXE_STANDBY_LINK_STATUS = 1U << 8,   // link_status and link_ok were read from the sink
    BSXE_STANDBY_FLIPS = 1U << 9,         // flip_*, standby_*, first_flip*
    BSXE_STANDBY_FORCEWAKE = 1U << 10,    // fw_awake, fw_refs
    BSXE_STANDBY_GT_STATE = 1U << 11,     // gt_hold, gt_standby, gpu_power_level, exec_calls
    BSXE_STANDBY_RC_STATE = 1U << 12,     // gt_c_valid_mask and rc_reg_valid_mask say which GTs have a reading
    BSXE_STANDBY_FB_SLEEP = 1U << 13,     // fb_asleep, fb_sleeps, fb_wakes, fb_wake_rc
    BSXE_STANDBY_EXEC_CLIENTS_VALID = 1U << 14,  // exec_clients, exec_other, exec_last_ns: bigsurf-gpu-stats is on
};

// gt_c_state values: Linux's enum xe_gt_idle_state as xe_guc_pc_c_status returns it.
enum bsxe_standby_gt_c {
    BSXE_STANDBY_GT_C0 = 0,
    BSXE_STANDBY_GT_C6 = 6,
    BSXE_STANDBY_GT_C_OTHER = 255, // the register holds a state that is neither
};

struct bsxe_standby_snapshot {
    uint32_t valid;
    uint32_t read_ops;          // hardware reads made, at most BSXE_STANDBY_READ_BUDGET
    uint32_t crtc_active;       // pipe A's committed crtc_state->hw.active
    uint32_t active_pipes;      // bit per pipe whose committed state is active
    uint32_t vrr_committed;
    uint32_t vrr_hw_enabled;
    uint32_t psr_enabled;
    uint32_t psr_active;
    uint32_t dc_state_en;       // DC_STATE_EN as read
    uint32_t dc_state_sw;       // i915_power_domains.dc_state
    uint32_t dmc_dc5_count;     // DG1_DMC_DEBUG_DC5_COUNT: DC5 entries since the DMC program was loaded
    uint32_t dmc_dc6_allowed;   // Linux 7.3 "DC5 -> DC6 allowed count": DC5 entries made while DC6 was enabled
    uint32_t backlight_enabled; // intel_panel backlight.enabled: 0 after Linux's disable wrote level 0
    uint32_t backlight_level;   // the level Linux keeps for the next enable
    uint32_t backlight_max;
    uint32_t link_trained;      // intel_dp.link_trained of the internal panel
    int32_t link_status_rc;     // 0 read; 1 not read (link down or PSR on, where Linux's retrain check reads nothing);
                                // negative: the AUX transfer's errno
    uint32_t link_ok;           // channel equalisation and interlane alignment hold on every lane in use
    uint8_t link_status[4];     // DPCD 0x202..0x205
    uint32_t flip_count;        // the internal panel's flips committed since BigSurfXe's bridge started
    uint32_t flip_failed;       // and its flips refused or failed
    uint32_t standby_exits;     // DISPLAY_ON calls that reached the heads
    uint32_t standby_held;      // heads the standby holds off, or still owes a relight
    uint32_t first_flip;        // 1 once the internal panel's first flip after the last relight ran
    int32_t first_flip_rc;      // its result
    uint64_t first_flip_us;     // from the relight's end to that flip's return
    // 1 when the GuC owns RC6 for the session (GPU power level 2 or 3). A setting of the boot, not a hardware
    // reading: it is 0 at level 0 and 1 also while the standby has host RC6 enabled, which rc_control shows.
    uint32_t rc6_policy;
    uint32_t gt_count;
    uint32_t rc6_valid_mask;
    uint32_t gt_hold;           // 1 while BigSurfXe's session reference (every forcewake domain of every GT) is held
    // GT_GFX_RC6, or MTL_MEDIA_MC6 for a media GT: 32-bit counters in units of 1.28 us, compared modulo 2^32.
    uint64_t rc6_residency[BSXE_STANDBY_MAX_GTS];
    // Per GT, what Linux's force_wake_domains_show prints per domain (xe_gt_idle.c): fw_awake is
    // xe_force_wake.awake_domains (bit n: domain id n is awake) and fw_refs the sum of the domains' reference
    // counts, saturating at 65535. A GT whose fw_refs stays above 0 across the interval cannot enter RC6.
    uint16_t fw_awake[BSXE_STANDBY_MAX_GTS];
    uint16_t fw_refs[BSXE_STANDBY_MAX_GTS];
    uint32_t gt_standby;        // 1 while the standby has released the session reference and enabled RC6
    uint32_t gpu_power_level;   // BigSurfXe's level for this boot: 0 or 1 RC6 off outside a standby, 2 or 3 GuC RC6
    // xe_exec_ioctl calls since boot, or since the last write to debug.bigsurfxe_exec_phases, which zeroes the
    // count. Each call is GT work, and host RC6 needs 5 s without any.
    uint64_t exec_calls;
    // Per GT, RC_CONTROL and RC_STATE as read under the GT's own GT forcewake domain, the way Linux reads the
    // neighbouring power-gate registers (xe_gt_idle_pg_print). Host RC6 as xe_gt_idle_enable_c6 writes it reads
    // rc_control 0x90040000 (hardware enable, timeout mode, RC6 enable); xe_gt_idle_disable_c6 leaves both 0. A GT
    // whose domain did not acknowledge has no reading (rc_reg_valid_mask). The read wakes a GT that is in RC6, so
    // it follows the residency and C-state reads of the same snapshot.
    uint32_t rc_control[BSXE_STANDBY_MAX_GTS];
    uint32_t rc_state[BSXE_STANDBY_MAX_GTS];
    // Per GT, enum bsxe_standby_gt_c: the C state the hardware reports at the sample (Linux's gtidle idle_status;
    // MTL_MIRROR_TARGET_WP1 on this hardware, readable without forcewake).
    uint8_t gt_c_state[BSXE_STANDBY_MAX_GTS];
    uint32_t gt_c_valid_mask;   // bit n: gt_c_state[n] was read
    uint32_t rc_reg_valid_mask; // bit n: rc_control[n] and rc_state[n] were read
    // macOS display sleep as the framebuffers' power ops carried it out (the edges the watcher is told).
    uint32_t fb_asleep;         // 1 from the asleep edge until the awake edge
    uint32_t fb_sleeps;         // asleep edges since BigSurfXe's bridge started
    uint32_t fb_wakes;          // awake edges
    int32_t fb_wake_rc;         // the result of the last awake edge's relight commit; 0 while it is still running
    uint32_t exec_other;        // xe_exec_ioctl calls of the processes that found no exec_clients row
    // xe_exec_ioctl calls by process since the last DISPLAY_OFF or DISPLAY_SLEPT took its `after` snapshot, which
    // starts the count; DISPLAY_ON stops it after its `before` snapshot, and nothing is counted before the first
    // standby of a boot. The first BSXE_STANDBY_EXEC_CLIENTS processes to
    // call get a row each, in the order of their first call, and unused rows are zero. calls saturates at
    // 1048575; comm is the process name, NUL-terminated. In an interval's exit `before` snapshot the rows are
    // the processes that submitted GT work while the standby held the GT. Counted only while BigSurfXe's
    // bigsurf-gpu-stats boot argument is on, as exec_calls is; BSXE_STANDBY_EXEC_CLIENTS_VALID says it was.
    struct bsxe_standby_exec_client {
        uint32_t pid;
        uint32_t calls;
        char comm[16];
    } exec_clients[BSXE_STANDBY_EXEC_CLIENTS];
    // Uptime in nanoseconds (mach_absolute_time's clock, as the report's start_ns and end_ns) at which the newest
    // counted xe_exec_ioctl returned, in this standby or an earlier one; 0 when none was counted since boot.
    uint64_t exec_last_ns;
};

static inline int bsxe_standby_read_budget_ok(const struct bsxe_standby_snapshot *snapshot) {
    return snapshot && snapshot->read_ops <= BSXE_STANDBY_READ_BUDGET;
}

struct bsxe_standby_request {
    uint32_t version;
    uint32_t size;
    uint32_t action;
    // DISPLAY_OFF: 1 when the standby holds a head at the return, so the caller owes a DISPLAY_ON; this is also
    // set after a refused entry whose relight of an already-dark head failed. DISPLAY_SLEPT: the same answer for
    // a hold left by an earlier call; it adds none. DISPLAY_ON: 1 when no hold remains.
    uint32_t transitioned;
    int32_t rc;            // the first failure of the call, 0 when every part succeeded
    int32_t transition_rc; // negative errno of the transition: -EBUSY refused (system sleep, unload or another
                           // call in progress; nothing changed, retry later), -ENODEV without an attached device or
                           // started display, else the failed commit's error
    int32_t before_rc;
    int32_t after_rc;
    int32_t recovery_rc;   // DISPLAY_OFF that failed: the first failed relight of a head it had already turned off
    uint32_t heads_changed; // heads this call turned off or relit
    uint32_t heads_held;    // heads held at the return; after a refused call, 1 when any hold remains
    // The GT step of DISPLAY_OFF (taken only when a head is held or asleep at the return) and of DISPLAY_ON: 0 done or
    // nothing to do, -EBUSY skipped because a BigSurfXe stage was running, else the negative errno of the forcewake
    // or RC6 control call that failed (-EIO: a forcewake domain did not acknowledge).
    int32_t gt_rc;
    // DISPLAY_OFF and DISPLAY_SLEPT: heads with a CRTC that their framebuffer's own power request keeps dark. They are not held and
    // owe no relight, but the GT step is taken for them as for a held head.
    uint32_t heads_asleep;
    // 1 when at the return the GT is in the standby's state (session reference released, host RC6) or its return
    // to the session's state failed and is still owed: the caller owes a DISPLAY_ON even with no head held. Also
    // filled by a refused call.
    uint32_t gt_released;
    bsxe_standby_display_fn watch; // BSXE_STANDBY_WATCH only
    struct bsxe_standby_snapshot before;
    struct bsxe_standby_snapshot after;
};

// The two kexts are built separately and BigSurfXe rejects a request of another size, so a field added on one side
// only would refuse every call; both builds fail here first.
#ifdef __cplusplus
static_assert(sizeof(struct bsxe_standby_snapshot) == 496, "bsxe_standby_snapshot layout");
static_assert(sizeof(struct bsxe_standby_request) == 1056, "bsxe_standby_request layout");
#else
_Static_assert(sizeof(struct bsxe_standby_snapshot) == 496, "bsxe_standby_snapshot layout");
_Static_assert(sizeof(struct bsxe_standby_request) == 1056, "bsxe_standby_request layout");
#endif

#endif
