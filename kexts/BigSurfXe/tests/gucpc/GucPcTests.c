// SPDX-License-Identifier: MIT
/*
 * #109 O2: the fork-edited xe_guc_pc.c start path (E-PC-2, E-PC-3,
 * E-PC-4), xe_gt_idle_enable_c6/disable_c6 and the E-PC-1 line of xe_pci.c, compiled as they are against a small
 * double: an MMIO register file with a write log, a forcewake reference counter, a CT double for xe_guc_ct_send and
 * xe_guc_ct_send_recv that plays the GuC's part on the shared page, and one shared page.
 *
 * Faults are the ones the hardware can produce (PLAN-gpu-power.md 1.1): SLPC never reaches RUNNING, the waiting
 * QUERY_TASK_STATE times out (-ETIME), a CT send fails (-ENODEV) on SLPC RESET or on SETUP_PC_GUCRC.
 *
 * The runtime standby's per-GT idle readout, bsxe_standby_gt of glue/xe/bsxe_xe_hooks.c, runs on the same double
 * against the same xe_gt_idle_enable_c6 and GuC PC start it reports on (#1041). Its faults: a GT forcewake domain
 * that does not acknowledge, a GT that sits in C6 when it is sampled, and a GT reset inside the standby.
 * The frequency readouts of glue/stages/bsxe_stage_xe.c (bsxe_sx_gt_freq for the display's trace, and the sample
 * behind debug.bigsurfxe_gt_freq) run against the GT the same start path left: without SLPC they still report the
 * fixed request, RPn, RPe and RP0 and answer -EAGAIN for min/max as Linux's sysfs does; with SLPC they decode the
 * GuC's task state without sending an H2G. Their fault: a forcewake domain that does not acknowledge.
 * tools/tests/test_xe_guc_pc.py replaces the ACTUAL_* lines with the source text.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;
typedef s64 ktime_t;

#define __packed __attribute__((packed))
#define BIT(n) (1u << (n))
#define REG_BIT(n) (1u << (n))
#define REG_GENMASK(h, l) ((u32)((~0u >> (31 - (h))) & (~0u << (l))))
#define FIELD_PREP(m, v) ((((u32)(v)) << __builtin_ctz(m)) & (m))
#define FIELD_GET(m, v) ((((u32)(v)) & (m)) >> __builtin_ctz(m))
#define REG_FIELD_PREP FIELD_PREP
#define REG_FIELD_GET FIELD_GET
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_CLOSEST(x, d) (((x) + ((d) / 2)) / (d))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define PAGE_SIZE 4096u
#define PAGE_ALIGN(x) (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define UINT_MAX 0xffffffffu
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define ERR_PTR(e) ((void *)(intptr_t)(e))

static unsigned checks, failures;
#define CHECK(c)                                                                         \
	do {                                                                             \
		++checks;                                                                \
		if (!(c)) {                                                              \
			++failures;                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
		}                                                                        \
	} while (0)

/* ---- registers: the defines of regs/xe_gt_regs.h and regs/xe_regs.h the code uses ------------------------- */
struct xe_reg { u32 addr; };
#define XE_REG(r) ((const struct xe_reg){ .addr = (r) })
// ACTUAL_REGS

/* ---- GuC ABI: the real header (its <linux/types.h> is the stub next to this file) --------------------------- */
#include "abi/guc_actions_slpc_abi.h"

/* ---- device double --------------------------------------------------------------------------------------- */
struct mutex { int held; };
static void mutex_lock(struct mutex *m) { CHECK(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m) { CHECK(m->held); m->held = 0; }
#define lockdep_assert_held(m) CHECK((m)->held)

// ACTUAL_PC_TYPES

enum xe_platform { XE_LUNARLAKE = 1, XE_PVC = 2 };
enum xe_gt_idle_state { GT_IDLE_C0, GT_IDLE_C6, GT_IDLE_UNKNOWN };
enum { XE_FW_GT = BIT(0), XE_FORCEWAKE_ALL = BIT(10) };

struct iosys_map { void *vaddr; bool is_iomem; };
struct xe_bo { struct iosys_map vmap; u32 ggtt; };
struct xe_tile;
struct xe_force_wake {
	int gets, puts, held;
	bool no_ack;		/* the GT domain does not acknowledge a wake request */
	struct xe_gt *c6;	/* a GT in C6: a successful wake brings it to C0 */
};
struct xe_guc_ct { int unused; };
struct xe_guc { struct xe_guc_ct ct; struct xe_guc_pc pc; };
struct xe_uc { struct xe_guc guc; };
struct xe_device {
	struct {
		enum xe_platform platform;
		u8 skip_guc_pc;
	} info;
	unsigned int graphics_verx100;
};
struct xe_mmio { int unused; };
struct xe_gt {
	struct xe_device *xe;
	struct xe_mmio mmio;
	struct xe_force_wake fw;
	struct { u8 id; bool media; } info;
	bool wa_22019338487;	/* XE_WA(gt, 22019338487): MEDIA_VERSION(2000), the media GT on LNL */
	struct xe_uc uc;
};

#define guc_to_gt(g) container_of(g, struct xe_gt, uc.guc)
#define guc_to_xe(g) (guc_to_gt(g)->xe)
#define gt_to_xe(gt) ((gt)->xe)
#define gt_to_fw(gt) (&(gt)->fw)
#define gt_to_tile(gt) ((struct xe_tile *)NULL)
#define GRAPHICS_VERx100(xe) ((xe)->graphics_verx100)
#define IS_SRIOV_VF(xe) ((void)(xe), 0)
#define XE_WA(gt, id) ((gt)->wa_##id)
#define XE_WARN_ON(x) (x)
#define xe_gt_is_media_type(gt) ((gt)->info.media)
#define xe_gt_assert(gt, c) CHECK(c)
#define xe_device_uc_enabled(xe) ((void)(xe), true)
#define xe_device_assert_mem_access(xe) ((void)(xe))
#define xe_bo_ggtt_addr(bo) ((bo)->ggtt)
#define iosys_map_rd_field(map, off, type, field) \
	(*(__typeof__(((type *)0)->field) *)((char *)(map)->vaddr + (off) + offsetof(type, field)))
#define iosys_map_wr_field(map, off, type, field, val) (iosys_map_rd_field(map, off, type, field) = (val))
#define xe_map_rd_field(xe, map, off, type, field) ((void)(xe), iosys_map_rd_field(map, off, type, field))
#define xe_map_wr_field(xe, map, off, type, field, val) ((void)(xe), iosys_map_wr_field(map, off, type, field, val))

static unsigned gt_errors, gt_warnings;
#define xe_gt_err(gt, ...) ((void)(gt), ++gt_errors)
#define xe_gt_warn(gt, ...) ((void)(gt), ++gt_warnings)

/* MMIO: a register file and a write log. */
#define NREGS 64
static struct { u32 addr, value; } regs[NREGS];
static unsigned nregs;
static struct { u32 addr, value; } writes[256];
static unsigned nwrites;
static u32 *reg_slot(u32 addr)
{
	for (unsigned i = 0; i < nregs; ++i)
		if (regs[i].addr == addr)
			return &regs[i].value;
	CHECK(nregs < NREGS);
	regs[nregs].addr = addr;
	regs[nregs].value = 0;
	return &regs[nregs++].value;
}
static unsigned nreads;
static u32 xe_mmio_read32(struct xe_mmio *m, struct xe_reg r) { (void)m; ++nreads; return *reg_slot(r.addr); }
static void xe_mmio_write32(struct xe_mmio *m, struct xe_reg r, u32 v)
{
	(void)m;
	*reg_slot(r.addr) = v;
	if (nwrites < ARRAY_SIZE(writes)) {
		writes[nwrites].addr = r.addr;
		writes[nwrites].value = v;
	}
	++nwrites;
}
static unsigned writes_to(u32 addr, unsigned from)
{
	unsigned n = 0;
	for (unsigned i = from; i < nwrites && i < ARRAY_SIZE(writes); ++i)
		n += writes[i].addr == addr;
	return n;
}

/* Forcewake: a reference count per GT; a get is woken at once (the hold case and the idle case look alike). A
 * domain that does not acknowledge returns no reference, as xe_force_wake_get drops the failed domain from its
 * result, and the put of that empty reference releases nothing. A wake takes a GT in C6 to C0, which its C-state
 * mirror register then shows. */
static void wake_from_c6(struct xe_gt *gt);
static unsigned int xe_force_wake_get(struct xe_force_wake *fw, unsigned int domains)
{
	++fw->gets;
	if (fw->no_ack)
		return 0;
	++fw->held;
	if (fw->c6)
		wake_from_c6(fw->c6);
	return domains;
}
static void xe_force_wake_put(struct xe_force_wake *fw, unsigned int ref)
{
	++fw->puts;
	if (!ref)
		return;
	CHECK(fw->held > 0);
	--fw->held;
}
#define xe_force_wake_ref_has_domain(ref, d) (((ref) & (d)) == (d))
#define xe_force_wake_assert_held(fw, d) CHECK((fw)->held > 0)

/* Clock: usleep_range advances it by its minimum (nominal sleeps, as wait_for_pc_state counts them). */
static s64 now_us;
static ktime_t ktime_get(void) { return now_us * 1000; }
#define ktime_ms_delta(a, b) (((a) - (b)) / 1000000)
static void usleep_range(unsigned long lo, unsigned long hi) { (void)hi; now_us += lo; }

static int pm_refs;
#define xe_pm_runtime_get(xe) ((void)(xe), ++pm_refs)
#define xe_pm_runtime_put(xe) ((void)(xe), --pm_refs)
/* GT0_PERF_LIMIT_REASONS as pcode writes it; the readouts mask it. */
static u32 limit_reasons;
#define xe_gt_throttle_get_limit_reasons(gt) ((void)(gt), limit_reasons)
#define xe_pcode_init_min_freq_table(tile, a, b) ((void)(tile), (void)(a), (void)(b), 0)

/* CT double: the GuC's side. RESET moves the shared page to RUNNING (unless the fault says never); QUERY fills the
 * task state with the firmware's limits; PARAMETER_SET of the global min/max changes them. */
enum fault { F_NONE, F_NEVER_RUNNING, F_QUERY_ETIME, F_RESET_ENODEV, F_GUCRC_ENODEV };
static struct {
	enum fault fault;
	struct xe_gt *gt;
	u32 fw_min_raw, fw_max_raw;	/* firmware defaults in 50/3 MHz units */
	unsigned h2g, blocking;
	u32 log[32][4];			/* action, event or mode, arg0, arg1 */
} ct;
static void h2g_log(const u32 *a, u32 len)
{
	if (ct.h2g < ARRAY_SIZE(ct.log)) {
		ct.log[ct.h2g][0] = a[0];
		ct.log[ct.h2g][1] = len > 1 ? a[1] : 0;
		ct.log[ct.h2g][2] = len > 2 ? a[2] : 0;
		ct.log[ct.h2g][3] = len > 3 ? a[3] : 0;
	}
	++ct.h2g;
}
static struct slpc_shared_data *page(void) { return ct.gt->uc.guc.pc.bo->vmap.vaddr; }
static int xe_guc_ct_send(struct xe_guc_ct *c, const u32 *a, u32 len, u32 g2h_len, u32 num_g2h)
{
	(void)c; (void)g2h_len; (void)num_g2h;
	h2g_log(a, len);
	if (a[0] == GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC)
		return ct.fault == F_GUCRC_ENODEV ? -ENODEV : 0;
	CHECK(a[0] == GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST);
	u32 ev = FIELD_GET(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, a[1]);
	if (ev == SLPC_EVENT_RESET) {
		if (ct.fault == F_RESET_ENODEV)
			return -ENODEV;
		CHECK(a[2] == xe_bo_ggtt_addr(ct.gt->uc.guc.pc.bo));
		if (ct.fault != F_NEVER_RUNNING)
			page()->header.global_state = SLPC_GLOBAL_STATE_RUNNING;
	} else if (ev == SLPC_EVENT_PARAMETER_SET) {
		u32 raw = DIV_ROUND_CLOSEST(a[3] * 3, 50);
		if (a[2] == SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ)
			ct.fw_min_raw = raw;
		if (a[2] == SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ)
			ct.fw_max_raw = raw;
	}
	return 0;
}
static int xe_guc_ct_send_recv(struct xe_guc_ct *c, const u32 *a, u32 len, u32 *resp)
{
	(void)c; (void)resp;
	h2g_log(a, len);
	++ct.blocking;
	CHECK(FIELD_GET(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, a[1]) == SLPC_EVENT_QUERY_TASK_STATE);
	if (ct.fault == F_QUERY_ETIME) {
		now_us += 1000000;	/* wait_event_timeout(..., HZ) */
		return -ETIME;
	}
	page()->task_state_data.freq = FIELD_PREP(SLPC_MIN_UNSLICE_FREQ_MASK, ct.fw_min_raw) |
				       FIELD_PREP(SLPC_MAX_UNSLICE_FREQ_MASK, ct.fw_max_raw);
	return 0;
}
#define xe_guc_ct_send_block(c, a, l) xe_guc_ct_send_recv(c, a, l, NULL)	/* xe_guc_ct.h */

/* Glue hooks of the fork edits (bsxe_hooks.h). */
static int test_level;
static unsigned fallback_calls;
static int fallback_gt = -1, fallback_err = 99;
static unsigned h2g_at_fallback, writes_at_fallback;
static int bsxe_gpu_power_slpc(void) { return test_level >= 1; }
static int bsxe_gpu_power_rc6(void) { return test_level >= 2; }
static void bsxe_guc_pc_start_failed(unsigned int gt, int err)
{
	++fallback_calls;
	fallback_gt = (int)gt;
	fallback_err = err;
	h2g_at_fallback = ct.h2g;
	writes_at_fallback = nwrites;
}

/* ---- the code under test ------------------------------------------------------------------------------------ */
// ACTUAL_GT_IDLE_C6

// ACTUAL_GUC_PC

/* glue/xe/bsxe_xe_hooks.c's own helper, replaced: xe's forcewake record at the moment it is called. */
#include "BigSurfXeStandbyABI.h"
static void bsxe_standby_forcewake(struct xe_gt *gt, u16 *awake, u16 *refs)
{
	*awake = gt->fw.held ? XE_FW_GT : 0;
	*refs = (u16)gt->fw.held;
}

// ACTUAL_STANDBY_GT

// ACTUAL_STANDBY_C6

struct xe_desc { u8 skip_guc_pc; };
static void e_pc_1(struct xe_device *xe, const struct xe_desc *desc)
{
// ACTUAL_E_PC_1
}

/* ---- fixture ------------------------------------------------------------------------------------------------- */
#define RAW(mhz) DIV_ROUND_CLOSEST((mhz) * 3, 50)
#define GT0_RP0 1850u
#define GT0_RPN 400u
#define GT0_RPE 800u
#define MEDIA_RP0 1300u
#define MEDIA_RPN 400u
#define MEDIA_RPE 600u

static struct xe_device xe;
static struct xe_gt gt;
static struct xe_bo bo;
static _Alignas(4096) unsigned char shared[PAGE_ALIGN(sizeof(struct slpc_shared_data))];

/* A GT as xe has it after the GuC load: fused values read (init_early) and the RP0 (or MERT-capped) request of
 * xe_guc_pc_raise_unslice latched, under XE_FW_GT. */
static struct xe_guc_pc *setup(int level, bool media, enum fault fault)
{
	memset(&xe, 0, sizeof(xe));
	memset(&gt, 0, sizeof(gt));
	memset(&ct, 0, sizeof(ct));
	memset(shared, 0xa5, sizeof(shared));
	nregs = nwrites = nreads = 0;
	gt_errors = gt_warnings = 0;
	now_us = 0;
	pm_refs = 0;
	limit_reasons = 0;
	fallback_calls = 0;
	fallback_gt = -1;
	fallback_err = 99;
	test_level = level;

	struct xe_desc desc = { 0 };
	xe.info.platform = XE_LUNARLAKE;
	xe.graphics_verx100 = media ? 2000 : 2004;
	e_pc_1(&xe, &desc);
	gt.xe = &xe;
	gt.info.id = media ? 1 : 0;
	gt.info.media = media;
	gt.wa_22019338487 = media;
	struct xe_guc_pc *pc = &gt.uc.guc.pc;
	bo.vmap.vaddr = shared;
	bo.ggtt = 0x00ab0000;
	/* xe_guc_pc_init returns before allocating the page and the lock under skip_guc_pc (L xe_guc_pc.c:1143). */
	pc->bo = xe.info.skip_guc_pc ? NULL : &bo;
	ct.gt = &gt;
	ct.fault = fault;
	ct.fw_max_raw = RAW(media ? MEDIA_RP0 : GT0_RP0);
	ct.fw_min_raw = RAW(media ? MEDIA_RPE : GT0_RPE);

	*reg_slot(MTL_RP_STATE_CAP.addr) = REG_FIELD_PREP(MTL_RP0_CAP_MASK, RAW(GT0_RP0)) |
					   REG_FIELD_PREP(MTL_RPN_CAP_MASK, RAW(GT0_RPN));
	*reg_slot(MTL_MEDIAP_STATE_CAP.addr) = REG_FIELD_PREP(MTL_RP0_CAP_MASK, RAW(MEDIA_RP0)) |
					       REG_FIELD_PREP(MTL_RPN_CAP_MASK, RAW(MEDIA_RPN));
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = RAW(GT0_RPE);
	*reg_slot(MTL_MPE_FREQUENCY.addr) = RAW(MEDIA_RPE);
	*reg_slot(RC_CONTROL.addr) = 0x12345678;	/* not what any path writes: a write shows */

	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_guc_pc_init_early(pc);
	xe_guc_pc_raise_unslice(pc);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	nwrites = 0;
	gt.fw.gets = gt.fw.puts = 0;
	return pc;
}

static u32 request_mhz(void) { return DIV_ROUND_CLOSEST(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) * 50, 3); }
static u32 cap_mhz(bool media) { return media ? min(800u, MEDIA_RP0) : GT0_RP0; }

static unsigned h2g_count(u32 action, u32 ev_or_mode)
{
	unsigned n = 0;
	for (unsigned i = 0; i < ct.h2g && i < ARRAY_SIZE(ct.log); ++i) {
		if (ct.log[i][0] != action)
			continue;
		if (action == GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC)
			n += ct.log[i][1] == ev_or_mode;
		else
			n += FIELD_GET(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, ct.log[i][1]) == ev_or_mode;
	}
	return n;
}

static void common_after(void)
{
	CHECK(gt.fw.held == 0);
	CHECK(gt.fw.gets == gt.fw.puts);
	CHECK(pm_refs == 0);
	CHECK(!gt.uc.guc.pc.freq_lock.held);
}

/* Level 0 (E-PC-1 keeps skip_guc_pc, E-PC-2): no H2G, RC6 off on the host, the load's RP0 request stays. */
static void level0(void)
{
	struct xe_guc_pc *pc = setup(0, false, F_NONE);
	CHECK(xe.info.skip_guc_pc);
	CHECK(xe_guc_pc_start(pc) == 0);
	CHECK(ct.h2g == 0);
	CHECK(*reg_slot(RC_CONTROL.addr) == 0);
	CHECK(*reg_slot(RC_STATE.addr) == 0);
	CHECK(writes_to(RC_CONTROL.addr, 0) == 1 && writes_to(RPNSWREQ.addr, 0) == 0);
	CHECK(nwrites == 2);	/* budget: RC_CONTROL and RC_STATE, nothing else */
	CHECK(request_mhz() == GT0_RP0);
	CHECK(fallback_calls == 0);
	CHECK(!pc->freq_ready);
	common_after();
}

/* Levels 1 and 2 on GT0, and level 2 on the media GT (the MERT cap of Wa_22019338487). */
static void success(int level, bool media)
{
	struct xe_guc_pc *pc = setup(level, media, F_NONE);
	CHECK(!xe.info.skip_guc_pc);
	CHECK(xe_guc_pc_start(pc) == 0);
	CHECK(fallback_calls == 0);
	CHECK(pc->freq_ready);
	CHECK(gt_errors == 0 && gt_warnings == 0);
	CHECK(h2g_count(GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST, SLPC_EVENT_RESET) == 1);
	CHECK(ct.log[0][0] == GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST);
	CHECK(pc->rp0_freq == (media ? MEDIA_RP0 : GT0_RP0));
	CHECK(pc->rpe_freq == (media ? MEDIA_RPE : GT0_RPE));
	CHECK(pc->rpn_freq == (media ? MEDIA_RPN : GT0_RPN));
	const unsigned gucrc_fw = h2g_count(GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC, GUCRC_FIRMWARE_CONTROL);
	const unsigned gucrc_host = h2g_count(GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC, GUCRC_HOST_CONTROL);
	if (level == 1) {
		/* E-PC-4: Linux's PVC branch, RC6 stays with the host and off. */
		CHECK(gucrc_host == 1 && gucrc_fw == 0);
		CHECK(writes_to(RC_CONTROL.addr, 0) == 1 && *reg_slot(RC_CONTROL.addr) == 0);
	} else {
		CHECK(gucrc_fw == 1 && gucrc_host == 0);
		CHECK(writes_to(RC_CONTROL.addr, 0) == 0);	/* the GuC owns RC6 */
	}
	CHECK(writes_to(RPNSWREQ.addr, 0) == 0);	/* SLPC picks the frequency; no host request */
	if (media) {
		/* min = min(RPe, 800), max = min(RP0, 800) */
		CHECK(DIV_ROUND_CLOSEST(ct.fw_min_raw * 50, 3) == min(MEDIA_RPE, 800u));
		CHECK(DIV_ROUND_CLOSEST(ct.fw_max_raw * 50, 3) == 800);
		CHECK(pc->stashed_min_freq == MEDIA_RPE && pc->stashed_max_freq == MEDIA_RP0);
	}
	/* Budget: RESET, QUERY, SETUP_GUCRC on GT0; the media GT adds two QUERYs and three PARAMETER_SETs. */
	CHECK(ct.h2g == (media ? 8u : 3u));
	CHECK(ct.blocking == (media ? 3u : 1u));
	CHECK(nwrites == (level == 1 ? 2u : 0u));	/* level 1: RC_CONTROL, RC_STATE */
	CHECK(gt.fw.gets == (level == 1 ? 2 : 1));	/* XE_FW_GT; level 1 adds gucrc_disable's XE_FORCEWAKE_ALL */
	common_after();
}

/* E-PC-5 (#780): after the load (xe_gt_sanitize_freq) a GT without SLPC raises its fixed request from the
 * Wa_22019338487 MERT cap to RP0, under XE_FW_GT and with no H2G: level 0 and a failed start, media GT and GT0. */
static void sanitize_without_slpc(int level, bool media, enum fault fault)
{
	struct xe_guc_pc *pc = setup(level, media, fault);
	CHECK(xe_guc_pc_start(pc) == 0);
	CHECK(request_mhz() == cap_mhz(media));	/* the load's request: 800 MHz on the media GT */
	const unsigned h2g = ct.h2g, writes = nwrites;
	gt.fw.gets = gt.fw.puts = 0;
	CHECK(xe_guc_pc_restore_stashed_freq(pc) == 0);
	CHECK(request_mhz() == (media ? MEDIA_RP0 : GT0_RP0));
	CHECK(writes_to(RPNSWREQ.addr, writes) == 1);
	CHECK(ct.h2g == h2g);
	CHECK(gt.fw.gets == 1);
	common_after();
}

/* E-PC-3: each failure returns 0, reports once, leaves host RC6 off and the RP0 request, and sends nothing more. */
static void failure(int level, bool media, enum fault fault, int want_err)
{
	struct xe_guc_pc *pc = setup(level, media, fault);
	CHECK(xe_guc_pc_start(pc) == 0);
	CHECK(fallback_calls == 1);
	CHECK(fallback_gt == (media ? 1 : 0));
	CHECK(fallback_err == want_err);
	CHECK(ct.h2g == h2g_at_fallback);	/* no H2G after the failure */
	CHECK(*reg_slot(RC_CONTROL.addr) == 0);
	CHECK(*reg_slot(RC_STATE.addr) == 0);
	CHECK(writes_to(RPNSWREQ.addr, writes_at_fallback) == 1);
	CHECK(request_mhz() == cap_mhz(media));
	CHECK(*reg_slot(RP_CONTROL.addr) == RPSWCTL_DISABLE);
	CHECK(gt_errors >= 1);
	if (fault == F_NEVER_RUNNING)
		CHECK(ct.h2g == 1 && !pc->freq_ready);
	if (fault == F_RESET_ENODEV)
		CHECK(ct.h2g == 1);
	if (fault == F_GUCRC_ENODEV)
		CHECK(pc->freq_ready && h2g_count(GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC, GUCRC_FIRMWARE_CONTROL) == 1);
	common_after();
}

/* #109 O6 (PLAN-gpu-power.md 10.3, 10.5): xe_guc_pc_set_min_freq as the waitboost calls it. Each call is two
 * non-waiting PARAMETER_SETs, IGNORE_EFFICIENT_FREQUENCY 0 then the global minimum; the value is recorded and a GT
 * restart (stop, start) sends it again. */
static bool min_set_at(unsigned i, u32 mhz)
{
	return i + 1 < ct.h2g && i + 1 < ARRAY_SIZE(ct.log) &&
	       ct.log[i][0] == GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST &&
	       FIELD_GET(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, ct.log[i][1]) == SLPC_EVENT_PARAMETER_SET &&
	       ct.log[i][2] == SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY && ct.log[i][3] == 0 &&
	       ct.log[i + 1][0] == GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST &&
	       FIELD_GET(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, ct.log[i + 1][1]) == SLPC_EVENT_PARAMETER_SET &&
	       ct.log[i + 1][2] == SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ && ct.log[i + 1][3] == mhz;
}

static unsigned min_sets_from(unsigned from, u32 mhz)
{
	unsigned n = 0;
	for (unsigned i = from; i < ct.h2g; ++i)
		n += min_set_at(i, mhz);
	return n;
}

static void min_freq(void)
{
	struct xe_guc_pc *pc = setup(1, false, F_NONE);
	CHECK(xe_guc_pc_set_min_freq(pc, xe_guc_pc_get_rp0_freq(pc)) == -EAGAIN);	/* before freq_ready */
	CHECK(ct.h2g == 0);
	CHECK(xe_guc_pc_start(pc) == 0 && pc->freq_ready);

	unsigned h = ct.h2g, b = ct.blocking;
	CHECK(xe_guc_pc_set_min_freq(pc, xe_guc_pc_get_rp0_freq(pc)) == 0);		/* boost */
	CHECK(ct.h2g == h + 2 && min_set_at(h, GT0_RP0) && ct.blocking == b);
	CHECK(pc->user_requested_min == GT0_RP0);

	h = ct.h2g;
	CHECK(xe_guc_pc_set_min_freq(pc, GT0_RP0 + 50) == -EINVAL);
	CHECK(xe_guc_pc_set_min_freq(pc, GT0_RPN - 50) == -EINVAL);
	CHECK(ct.h2g == h && pc->user_requested_min == GT0_RP0);

	CHECK(xe_guc_pc_stop(pc) == 0 && !pc->freq_ready);				/* GT reset while boosted */
	h = ct.h2g;
	CHECK(xe_guc_pc_set_min_freq(pc, xe_guc_pc_get_rpe_freq(pc)) == -EAGAIN && ct.h2g == h);
	CHECK(xe_guc_pc_start(pc) == 0 && pc->freq_ready);
	CHECK(min_sets_from(h, GT0_RP0) == 1);

	h = ct.h2g;
	b = ct.blocking;
	CHECK(xe_guc_pc_set_min_freq(pc, xe_guc_pc_get_rpe_freq(pc)) == 0);		/* drop to the live RPe */
	CHECK(ct.h2g == h + 2 && min_set_at(h, GT0_RPE) && ct.blocking == b);
	CHECK(xe_guc_pc_stop(pc) == 0);
	h = ct.h2g;
	CHECK(xe_guc_pc_start(pc) == 0);
	CHECK(min_sets_from(h, GT0_RPE) == 1 && min_sets_from(h, GT0_RP0) == 0);
	CHECK(gt_errors == 0);
	common_after();
}

/* ---- the standby's per-GT idle readout (bsxe_standby_gt) ------------------------------------------------------ */
#define C_STATE(c) REG_FIELD_PREP(MTL_CC_MASK, c)
static void wake_from_c6(struct xe_gt *g) { (void)g; *reg_slot(MTL_MIRROR_TARGET_WP1.addr) = C_STATE(GT_C0); }

static struct bsxe_standby_snapshot sample(unsigned int id)
{
	struct bsxe_standby_snapshot out;

	memset(&out, 0, sizeof(out));
	nreads = 0;
	bsxe_standby_gt(&gt, id, &out);
	CHECK(out.read_ops == nreads && nreads <= BSXE_STANDBY_GT_READS);
	return out;
}

/* A level-0 GT through one standby: the session's forcewake reference held and RC6 off, then the reference
 * released and host RC6 enabled, then asleep in C6 at the exit sample. */
static void standby_readout(bool media)
{
	struct xe_guc_pc *pc = setup(0, media, F_NONE);
	const u32 id = media ? 1 : 0;
	const struct xe_reg counter = media ? MTL_MEDIA_MC6 : GT_GFX_RC6;
	struct bsxe_standby_snapshot s;

	CHECK(xe_guc_pc_start(pc) == 0);
	*reg_slot(GT_GFX_RC6.addr) = media ? 111 : 34393550;
	*reg_slot(MTL_MEDIA_MC6.addr) = media ? 33526427 : 222;
	*reg_slot(MTL_MIRROR_TARGET_WP1.addr) = C_STATE(GT_C0);

	unsigned int hold = xe_force_wake_get(gt_to_fw(&gt), XE_FORCEWAKE_ALL);	/* the session reference */
	s = sample(id);
	CHECK(s.rc6_valid_mask == BIT(id) && s.rc6_residency[id] == (media ? 33526427u : 34393550u));
	CHECK(s.gt_c_valid_mask == BIT(id) && s.gt_c_state[id] == BSXE_STANDBY_GT_C0);
	CHECK(s.rc_reg_valid_mask == BIT(id) && s.rc_control[id] == 0 && s.rc_state[id] == 0);
	CHECK(s.fw_refs[id] == 1 && s.read_ops == BSXE_STANDBY_GT_READS);	/* the hold, without the readout's own */
	CHECK(gt.fw.held == 1);

	/* bsxe_sx_hold(0), then bsxe_sx_c6(1): xe_gt_idle_enable_c6 under the GT domain. */
	xe_force_wake_put(gt_to_fw(&gt), hold);
	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_gt_idle_enable_c6(&gt);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	s = sample(id);
	CHECK((RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE) == 0x90040000u);	/* the value the ABI documents */
	CHECK(s.rc_reg_valid_mask == BIT(id) && s.rc_control[id] == 0x90040000u && s.rc_state[id] == 0);
	CHECK(s.fw_refs[id] == 0 && s.fw_awake[id] == 0 && gt.fw.held == 0);

	/* The GT idled into C6 and its counter ran. The readout's own wake must come after both readings. */
	*reg_slot(counter.addr) += 46875000;
	*reg_slot(MTL_MIRROR_TARGET_WP1.addr) = C_STATE(GT_C6);
	gt.fw.c6 = &gt;
	s = sample(id);
	CHECK(s.gt_c_state[id] == BSXE_STANDBY_GT_C6);
	CHECK(s.rc6_residency[id] == (media ? 33526427u : 34393550u) + 46875000u);
	CHECK(s.rc_control[id] == 0x90040000u && s.fw_refs[id] == 0);
	CHECK(*reg_slot(MTL_MIRROR_TARGET_WP1.addr) == C_STATE(GT_C0));	/* the RC_CONTROL read woke it */
	gt.fw.c6 = NULL;
	common_after();
}

/* The GT forcewake domain does not acknowledge: RC_CONTROL and RC_STATE have no reading and are not read, the
 * mirror registers still are, and no reference is left behind. */
static void standby_readout_no_ack(void)
{
	struct xe_guc_pc *pc = setup(0, false, F_NONE);
	struct bsxe_standby_snapshot s;

	CHECK(xe_guc_pc_start(pc) == 0);
	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_gt_idle_enable_c6(&gt);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	*reg_slot(GT_GFX_RC6.addr) = 5;
	*reg_slot(MTL_MIRROR_TARGET_WP1.addr) = C_STATE(GT_C6);
	gt.fw.no_ack = true;
	s = sample(0);
	CHECK(s.rc_reg_valid_mask == 0 && s.rc_control[0] == 0 && s.rc_state[0] == 0);
	CHECK(s.rc6_valid_mask == 1 && s.rc6_residency[0] == 5);
	CHECK(s.gt_c_valid_mask == 1 && s.gt_c_state[0] == BSXE_STANDBY_GT_C6);
	CHECK(s.read_ops == 2);
	gt.fw.no_ack = false;
	common_after();
}

/* A GT reset inside the standby: xe_guc_pc_start runs again and E-PC-2 turns RC6 off, which the exit sample shows.
 * A C state the register does not name as C0 or C6 is reported as neither. */
static void standby_readout_after_reset(void)
{
	struct xe_guc_pc *pc = setup(0, false, F_NONE);
	struct bsxe_standby_snapshot s;

	CHECK(xe_guc_pc_start(pc) == 0);
	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_gt_idle_enable_c6(&gt);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	CHECK(sample(0).rc_control[0] == 0x90040000u);

	/* xe_gt.c gt_reset holds every forcewake domain across the uC stop and the restart. */
	unsigned int all = xe_force_wake_get(gt_to_fw(&gt), XE_FORCEWAKE_ALL);
	CHECK(xe_guc_pc_stop(pc) == 0);
	CHECK(xe_guc_pc_start(pc) == 0);
	xe_force_wake_put(gt_to_fw(&gt), all);
	*reg_slot(MTL_MIRROR_TARGET_WP1.addr) = C_STATE(1);
	s = sample(0);
	CHECK(s.rc_reg_valid_mask == 1 && s.rc_control[0] == 0 && s.rc_state[0] == 0);
	CHECK(s.gt_c_state[0] == BSXE_STANDBY_GT_C_OTHER);
	common_after();
}

/* Runtime standby GT bracket (bsxe_sx_standby_gt_c6, #1041):
 *   - without active SLPC (level 0 skip_guc_pc or a level-1 SLPC start failure), enter requests RPe (from
 *     pc->rpe_freq or fused MTL_GT_RPE_FREQUENCY / MTL_MPE_FREQUENCY, with rpn_freq fallback), writes 1.00 ms
 *     RC_IDLE_HYSTERSIS (0x30D) immediately before latching RC_CONTROL while leaving xe_gt_idle_enable_c6's own 5 s
 *     write for Stage R intact, and exit disables RC6 and restores rp0_freq;
 *   - with active SLPC (level 1, freq_ready), enter and exit program RC6 and 1.00 ms hysteresis without reading the
 *     fused RPe register or writing RPNSWREQ over SLPC's dynamic range. */
static void standby_c6_bracket(int level, bool media, enum fault fault)
{
	struct xe_guc_pc *pc = setup(level, media, fault);
	const bool host_freq = (level == 0) || (fault != F_NONE);
	const u32 want_rpe = media ? MEDIA_RPE : GT0_RPE;
	const u32 want_rp0 = media ? MEDIA_RP0 : GT0_RP0;

	CHECK(xe_guc_pc_start(pc) == 0);
	if (host_freq || media)
		CHECK(xe_guc_pc_restore_stashed_freq(pc) == 0);
	if (host_freq) {
		CHECK(pc->rpe_freq == 0);
		CHECK(request_mhz() == want_rp0);
	} else {
		CHECK(!xe.info.skip_guc_pc && pc->freq_ready);
	}

	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	nwrites = 0;
	const unsigned reads_enter = nreads, h2g_enter = ct.h2g;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(BSXE_STANDBY_RC_HYSTERESIS == 0x30Du);
	CHECK(*reg_slot(RC_IDLE_HYSTERSIS.addr) == BSXE_STANDBY_RC_HYSTERESIS);
	CHECK(*reg_slot(RC_CONTROL.addr) == (RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE));
	CHECK(nwrites >= 2 && writes[nwrites - 2].addr == RC_IDLE_HYSTERSIS.addr &&
	      writes[nwrites - 2].value == 0x30Du);
	CHECK(writes[nwrites - 1].addr == RC_CONTROL.addr &&
	      writes[nwrites - 1].value == (RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE));
	CHECK(ct.h2g == h2g_enter);
	if (host_freq) {
		CHECK(nreads == reads_enter + 1);
		CHECK(writes_to(RPNSWREQ.addr, 0) == 1);
		CHECK(request_mhz() == want_rpe);
		CHECK(*reg_slot(RP_CONTROL.addr) == RPSWCTL_DISABLE);
	} else {
		CHECK(nreads == reads_enter);
		CHECK(writes_to(RPNSWREQ.addr, 0) == 0 && writes_to(RP_CONTROL.addr, 0) == 0);
	}

	/* Stage R's direct xe_gt_idle_enable_c6 still programs the 5 s bring-up hysteresis. */
	xe_gt_idle_enable_c6(&gt);
	CHECK(*reg_slot(RC_IDLE_HYSTERSIS.addr) == 0x3B9ACAu);
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(*reg_slot(RC_IDLE_HYSTERSIS.addr) == 0x30Du);

	const unsigned writes_exit = nwrites;
	bsxe_sx_standby_gt_c6(&gt, 0);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	CHECK(*reg_slot(RC_CONTROL.addr) == 0 && *reg_slot(RC_STATE.addr) == 0);
	if (host_freq) {
		CHECK(writes_to(RPNSWREQ.addr, writes_exit) == 1);
		CHECK(request_mhz() == want_rp0);
		CHECK(*reg_slot(RP_CONTROL.addr) == RPSWCTL_DISABLE);
	} else {
		CHECK(writes_to(RPNSWREQ.addr, writes_exit) == 0 && writes_to(RP_CONTROL.addr, writes_exit) == 0);
	}
	common_after();
}

/* Lunar Lake fused RPe decoding, populated pc->rpe_freq preference, zero-RPe fallback to rpn_freq, and [rpn, rp0]
 * clamping on the standby GT path (#1041). */
static void standby_c6_fused_and_bounds(void)
{
	/* 1. Primary GT0 on Lunar Lake: RP0 = 1850 MHz, RPN = 100 MHz, pc->rpe_freq = 0, fused MTL_GT_RPE_FREQUENCY =
	 *    800 MHz (ratio 48), with upper non-MTL_RPE_MASK bits set and media MPE set to 400 MHz (ratio 24). */
	struct xe_guc_pc *pc = setup(0, false, F_NONE);
	*reg_slot(MTL_RP_STATE_CAP.addr) = REG_FIELD_PREP(MTL_RP0_CAP_MASK, RAW(1850u)) |
					   REG_FIELD_PREP(MTL_RPN_CAP_MASK, RAW(100u));
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = 0xFFFFFE00u | REG_FIELD_PREP(MTL_RPE_MASK, 48u);
	*reg_slot(MTL_MPE_FREQUENCY.addr) = 0xFFFFFE00u | REG_FIELD_PREP(MTL_RPE_MASK, 24u);
	unsigned int ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_guc_pc_init_early(pc);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	CHECK(xe_guc_pc_start(pc) == 0 && xe_guc_pc_restore_stashed_freq(pc) == 0);
	CHECK(pc->rp0_freq == 1850u && pc->rpn_freq == 100u && pc->rpe_freq == 0 && request_mhz() == 1850u);

	ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	nwrites = 0;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 48u && request_mhz() == 800u);
	CHECK(nwrites == 7);
	CHECK(writes[5].addr == RC_IDLE_HYSTERSIS.addr && writes[5].value == 0x30Du);
	CHECK(writes[6].addr == RC_CONTROL.addr &&
	      writes[6].value == (RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE));
	bsxe_sx_standby_gt_c6(&gt, 0);
	CHECK(*reg_slot(RC_CONTROL.addr) == 0 && *reg_slot(RC_STATE.addr) == 0);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 111u && request_mhz() == 1850u);

	/* 2. Populated pc->rpe_freq (750 MHz, ratio 45) is used directly without reading MTL_GT_RPE_FREQUENCY. */
	pc->rpe_freq = 750u;
	nwrites = 0;
	unsigned reads_before = nreads;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(nreads == reads_before);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 45u && request_mhz() == 750u);
	bsxe_sx_standby_gt_c6(&gt, 0);
	CHECK(request_mhz() == 1850u);

	/* 3. Zero pc->rpe_freq and zero MTL_RPE_MASK fall back to pc->rpn_freq (100 MHz, ratio 6) without mutating
	 *    pc->rpn_freq; when pc->rpn_freq is also zero, RPNSWREQ is left untouched. */
	pc->rpe_freq = 0;
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = 0xFFFFFE00u;
	nwrites = 0;
	reads_before = nreads;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(nreads == reads_before + 1);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 6u && request_mhz() == 100u);
	CHECK(pc->rpn_freq == 100u);
	bsxe_sx_standby_gt_c6(&gt, 0);
	CHECK(request_mhz() == 1850u);

	pc->rpn_freq = 0;
	nwrites = 0;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(writes_to(RPNSWREQ.addr, 0) == 0 && *reg_slot(RC_IDLE_HYSTERSIS.addr) == 0x30Du);
	bsxe_sx_standby_gt_c6(&gt, 0);
	CHECK(request_mhz() == 1850u);

	/* 4. Out-of-bounds fused RPe clamps into [pc->rpn_freq, pc->rp0_freq]. */
	pc->rpn_freq = 300u;
	pc->rp0_freq = 1850u;
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = REG_FIELD_PREP(MTL_RPE_MASK, 9u);	/* 150 MHz < 300 MHz */
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 18u && request_mhz() == 300u);
	bsxe_sx_standby_gt_c6(&gt, 0);

	pc->rpn_freq = 100u;
	pc->rp0_freq = 1200u;
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = REG_FIELD_PREP(MTL_RPE_MASK, 96u);	/* 1600 MHz > 1200 MHz */
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 72u && request_mhz() == 1200u);
	bsxe_sx_standby_gt_c6(&gt, 0);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	common_after();

	/* 5. Media GT1 on Lunar Lake: RP0 = 1200 MHz, RPN = 100 MHz, pc->rpe_freq = 0, fused MTL_MPE_FREQUENCY =
	 *    400 MHz (ratio 24), while MTL_GT_RPE_FREQUENCY holds 800 MHz (ratio 48). */
	pc = setup(0, true, F_NONE);
	*reg_slot(MTL_MEDIAP_STATE_CAP.addr) = REG_FIELD_PREP(MTL_RP0_CAP_MASK, RAW(1200u)) |
					       REG_FIELD_PREP(MTL_RPN_CAP_MASK, RAW(100u));
	*reg_slot(MTL_MPE_FREQUENCY.addr) = 0xFFFFFE00u | REG_FIELD_PREP(MTL_RPE_MASK, 24u);
	*reg_slot(MTL_GT_RPE_FREQUENCY.addr) = 0xFFFFFE00u | REG_FIELD_PREP(MTL_RPE_MASK, 48u);
	ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	xe_guc_pc_init_early(pc);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	CHECK(xe_guc_pc_start(pc) == 0 && xe_guc_pc_restore_stashed_freq(pc) == 0);
	CHECK(pc->rp0_freq == 1200u && pc->rpn_freq == 100u && pc->rpe_freq == 0 && request_mhz() == 1200u);

	ref = xe_force_wake_get(gt_to_fw(&gt), XE_FW_GT);
	nwrites = 0;
	bsxe_sx_standby_gt_c6(&gt, 1);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 24u && request_mhz() == 400u);
	CHECK(nwrites == 7);
	CHECK(writes[5].addr == RC_IDLE_HYSTERSIS.addr && writes[5].value == 0x30Du);
	CHECK(writes[6].addr == RC_CONTROL.addr &&
	      writes[6].value == (RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE));
	bsxe_sx_standby_gt_c6(&gt, 0);
	xe_force_wake_put(gt_to_fw(&gt), ref);
	CHECK(*reg_slot(RC_CONTROL.addr) == 0 && *reg_slot(RC_STATE.addr) == 0);
	CHECK(REG_FIELD_GET(REQ_RATIO_MASK, *reg_slot(RPNSWREQ.addr)) == 72u && request_mhz() == 1200u);
	common_after();
}

/* ---- the frequency readouts of bsxe_stage_xe.c ------------------------------------------------------------- */
#include "bsxe_stage_xe.h"
#ifndef READ_ONCE
#define READ_ONCE(x) (x)
#endif
static struct xe_device *bsxe_sx_xe(void) { return &xe; }
static struct xe_gt *bsxe_sx_gt(struct xe_device *x, unsigned int id) { return x == &xe && id == gt.info.id ? &gt : NULL; }

// ACTUAL_GT_SAMPLE

static void gt_readouts(int level, bool no_ack)
{
	struct xe_guc_pc *pc = setup(level, false, F_NONE);
	CHECK(xe_guc_pc_start(pc) == 0);
	/* the GT runs at RP0 in C0; pcode reports PL2 plus a bit outside the status mask (bit 27) */
	*reg_slot(MTL_MIRROR_TARGET_WP1.addr) = REG_FIELD_PREP(MTL_CAGF_MASK, RAW(GT0_RP0)) | C_STATE(GT_C0);
	limit_reasons = POWER_LIMIT_2_MASK | BIT(27);
	const bool slpc = level >= 1;
	const unsigned h = ct.h2g, w = nwrites, gets = gt.fw.gets;
	unsigned int freq[5] = { 9, 9, 9, 9, 9 };

	CHECK(bsxe_sx_gt_freq(0, 0, freq) == 0 && freq[0] == GT0_RP0 && freq[1] == 9);
	CHECK(bsxe_sx_gt_freq(0, 1, freq) == (slpc ? 0 : -EAGAIN));
	CHECK(freq[3] == GT0_RPE && freq[4] == GT0_RP0);
	if (slpc)
		CHECK(freq[1] == GT0_RPE && freq[2] == GT0_RP0);	/* the GuC's task state after pc_init_freqs */
	else
		CHECK(freq[1] == 0 && freq[2] == 0);
	CHECK(bsxe_sx_gt_freq(1, 1, freq) == -ERANGE);
	CHECK(gt.fw.gets == gets);				/* the pipe-gate path takes no forcewake */

	gt.fw.no_ack = no_ack;					/* cur cannot be read */
	struct bsxe_sx_gt_sample smp;
	memset(&smp, 0xa5, sizeof(smp));
	CHECK(bsxe_sx_gt_sample_one(&gt, &smp) == (no_ack ? -ETIMEDOUT : 0));
	CHECK(smp.act == GT0_RP0);
	CHECK(smp.cur == (no_ack ? 0 : slpc ? request_mhz() : GT0_RP0));	/* level 0: the fixed RP0 request */
	CHECK(smp.rpn == GT0_RPN && smp.rpe == GT0_RPE && smp.rp0 == GT0_RP0);
	CHECK(smp.minmax_err == (slpc ? 0 : -EAGAIN));
	CHECK(smp.min == (slpc ? GT0_RPE : 0) && smp.max == (slpc ? GT0_RP0 : 0));
	CHECK(smp.reasons == POWER_LIMIT_2_MASK);
	CHECK(smp.c_state == GT_IDLE_C0);
	CHECK(ct.h2g == h && nwrites == w);			/* no H2G and no register write */
	CHECK(pc->rpe_freq == (slpc ? GT0_RPE : 0) && pc->rpn_freq == GT0_RPN);	/* xe's cached values untouched */
	gt.fw.no_ack = 0;
	common_after();
}

int main(void)
{
	standby_readout(false);
	standby_readout(true);
	standby_readout_no_ack();
	standby_readout_after_reset();
	standby_c6_bracket(0, false, F_NONE);
	standby_c6_bracket(0, true, F_NONE);
	standby_c6_bracket(1, false, F_QUERY_ETIME);
	standby_c6_bracket(1, true, F_NEVER_RUNNING);
	standby_c6_bracket(1, false, F_NONE);
	standby_c6_bracket(1, true, F_NONE);
	standby_c6_fused_and_bounds();
	level0();
	success(1, false);
	success(2, false);
	success(3, false);
	success(1, true);
	success(2, true);
	for (int level = 1; level <= 3; ++level) {
		failure(level, false, F_NEVER_RUNNING, 0);
		failure(level, false, F_QUERY_ETIME, -ETIME);
		failure(level, false, F_RESET_ENODEV, -ENODEV);
		failure(level, true, F_QUERY_ETIME, -ETIME);
	}
	failure(2, false, F_GUCRC_ENODEV, -ENODEV);
	failure(3, true, F_GUCRC_ENODEV, -ENODEV);
	sanitize_without_slpc(0, true, F_NONE);
	sanitize_without_slpc(0, false, F_NONE);
	sanitize_without_slpc(2, true, F_QUERY_ETIME);
	min_freq();
	gt_readouts(0, false);
	gt_readouts(1, false);
	gt_readouts(0, true);
	printf("{\"suite\":\"guc-pc\",\"PASS\":%u,\"FAIL\":%u}\n", checks - failures, failures);
	if (failures)
		return 1;
	printf("guc pc PASS\n");
	return 0;
}
