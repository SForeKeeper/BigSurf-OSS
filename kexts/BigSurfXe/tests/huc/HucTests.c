// SPDX-License-Identifier: MIT
/*
 * #112 K1: HuC on the Lunar Lake media GT, run through the code the kext compiles: the fork-edited xe_uc_fw.c
 * (table, selection, request, CPD/CSS parse, copy, DMA upload), xe_huc.c (init, upload, GuC authentication),
 * xe_uc.c (xe_uc_init, xe_uc_init_hw: Linux's order), xe_guc.c xe_guc_auth_huc, xe_query.c query_uc_fw_version
 * the HuC switch of glue/xe/bsxe_xe_module.c and xe_device_probe's two GT loops with the G2/G3 gate edits (the
 * order the port brings the GTs up in). tools/tests/test_xe_huc.py pastes them in for the ACTUAL_* lines and
 * passes the pinned xe/lnl_huc.bin.
 *
 * Doubles: an MMIO register file per GT with a write log and the uC DMA engine; a GuC that answers
 * AUTHENTICATE_HUC; the embedded firmware table behind request_firmware (bsxe_fw_lookup, as the kext's
 * E-SHIM-FW route); GGTT-placed BOs; the GuC/GSC/WOPCM steps of xe_uc_init/_init_hw as a call log.
 *
 * Hardware faults: the GuC refuses the authentication (CT error), the GuC accepts but the HuC never reports
 * HUC_LOAD_SUCCESSFUL, the DMA never clears START_DMA. Kit states: blob absent from the table, entry failing
 * its SHA-256.
 *
 * Usage: huc <lnl_huc.bin> <major.minor.patch>        all scenarios, prints "huc PASS"
 *        huc <lnl_huc.bin> trace-off                 the switch-off trace only (compared across fork variants)
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/types.h>

#include <drm/xe_drm.h>

unsigned warn_count;
static unsigned checks, failures;
#define CHECK(c)                                                                         \
	do {                                                                             \
		++checks;                                                                \
		if (!(c)) {                                                              \
			++failures;                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
		}                                                                        \
	} while (0)

#define __packed __attribute__((packed))
#define __user
#define fallthrough __attribute__((fallthrough))
#define unlikely(x) (x)
#define BIT(n) (1u << (n))
#define GENMASK(h, l) ((u32)((~0u >> (31 - (h))) & (~0u << (l))))
#define REG_BIT BIT
#define REG_GENMASK GENMASK
#define FIELD_PREP(m, v) ((((u32)(v)) << __builtin_ctz(m)) & (m))
#define FIELD_GET(m, v) ((((u32)(v)) & (m)) >> __builtin_ctz(m))
#define REG_FIELD_PREP FIELD_PREP
#define lower_32_bits(v) ((u32)(v))
#define upper_32_bits(v) ((u32)((u64)(v) >> 32))
#define _MASKED_BIT_ENABLE(a) (((a) << 16) | (a))
#define _MASKED_BIT_DISABLE(a) ((a) << 16)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define SZ_1K 1024u
#define SZ_4K 4096u
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define __stringify_1(x) #x
#define __stringify(x) __stringify_1(x)
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
#define MODULE_FIRMWARE(name) extern int bsxe_test_module_firmware
#define ALLOW_ERROR_INJECTION(fn, kind) extern int bsxe_test_error_injection

#include "xe_platform_types.h"
#include "xe_uc_fw.h"
#include "xe_huc_types.h"
#include "xe_huc.h"
#include "abi/guc_actions_abi.h"

/* xe_guc.h */
#define MAKE_GUC_VER(maj, min, pat) (((maj) << 16) | ((min) << 8) | (pat))
#define MAKE_GUC_VER_STRUCT(ver) MAKE_GUC_VER((ver).major, (ver).minor, (ver).patch)

/* ---- registers (regs/xe_guc_regs.h, regs/xe_gsc_regs.h) ---------------------------------------------------- */
struct xe_reg { u32 addr; };
#define XE_REG(r) ((const struct xe_reg){ .addr = (r) })
// ACTUAL_REGS

/* ---- device, tile, GT, uC (the members the pasted code reads) ---------------------------------------------- */
struct device { int unused; };
struct drm_device { struct device *dev; };
struct iosys_map { void *vaddr; };
struct xe_bo { struct iosys_map vmap; size_t size; u32 ggtt; };
struct xe_guc_ct { int unused; };
struct xe_guc_pc { int unused; };
struct xe_guc { struct xe_uc_fw fw; struct xe_guc_ct ct; struct xe_guc_pc pc; };
struct xe_gsc { struct xe_uc_fw fw; u32 security_version; };
struct xe_wopcm { u32 guc_upload, huc_upload; };
struct xe_uc { struct xe_guc guc; struct xe_huc huc; struct xe_gsc gsc; struct xe_wopcm wopcm; };
struct xe_mmio { int unused; };
struct xe_tile;
#define NREGS 32
struct xe_gt {
	struct xe_tile *tile;
	struct xe_mmio mmio;
	struct xe_uc uc;
	struct { u8 id; } info;
	struct { u32 addr, val; } regs[NREGS];
	unsigned nregs;
};
struct xe_tile { struct xe_device *xe; struct xe_gt *primary_gt, *media_gt; };
struct xe_device {
	struct drm_device drm;
	struct { enum xe_platform platform; u8 media_ver; } info;
	struct xe_tile tiles[1];
};

#define gt_to_tile(gt) ((gt)->tile)
#define gt_to_xe(gt) ((gt)->tile->xe)
#define gt_to_fw(gt) ((void *)(gt))
#define xe_force_wake_assert_held(fw, d) ((void)(fw))
#define IS_SRIOV_VF(xe) ((void)(xe), false)
#define IS_DGFX(xe) ((void)(xe), false)
#define MEDIA_VER(xe) ((xe)->info.media_ver)
#define xe_device_uc_enabled(xe) ((void)(xe), true)
#define for_each_tile(tile__, xe__, id__) \
	for ((id__) = 0; (id__) < ARRAY_SIZE((xe__)->tiles) && (((tile__) = &(xe__)->tiles[(id__)]), 1); (id__)++)
/* CONFIG_DRM_XE_DEBUG is off in the kext (build-config.json config_off): asserts only type-check */
#define xe_assert(xe, c) ((void)(xe), BUILD_BUG_ON_INVALID(c))
#define xe_gt_assert(gt, c) ((void)(gt), BUILD_BUG_ON_INVALID(c))

/* ---- message capture --------------------------------------------------------------------------------------- */
static char msgs[16384];
static void say(const char *level, const char *fmt, ...)
{
	size_t n = strlen(msgs);
	va_list ap;

	if (n + 256 >= sizeof(msgs))
		return;
	n += (size_t)snprintf(msgs + n, sizeof(msgs) - n, "%s: ", level);
	va_start(ap, fmt);
	vsnprintf(msgs + n, sizeof(msgs) - n, fmt, ap);
	va_end(ap);
}
struct drm_printer { int unused; };
static struct drm_printer drm_info_printer(struct device *dev) { (void)dev; return (struct drm_printer){ 0 }; }
#define drm_printf(p, ...) ((void)(p), say("info", __VA_ARGS__))
#define drm_err(d, ...) ((void)(d), say("err", __VA_ARGS__))
#define drm_warn(d, ...) ((void)(d), say("warn", __VA_ARGS__))
#define drm_notice(d, ...) ((void)(d), say("notice", __VA_ARGS__))
#define drm_info(d, ...) ((void)(d), say("info", __VA_ARGS__))
#define drm_dbg(d, ...) ((void)(d), say("dbg", __VA_ARGS__))
#define xe_gt_err(gt, ...) ((void)(gt), say("err", __VA_ARGS__))
#define xe_gt_info(gt, ...) ((void)(gt), say("info", __VA_ARGS__))
#define xe_gt_notice(gt, ...) ((void)(gt), say("notice", __VA_ARGS__))
#define xe_gt_dbg(gt, ...) ((void)(gt), say("dbg", __VA_ARGS__))

/* ---- trace: every MMIO write, DMA, CT action and uC step, in order ------------------------------------------- */
static char trace[16384];
static void tr(const char *fmt, ...)
{
	size_t n = strlen(trace);
	va_list ap;

	if (n + 128 >= sizeof(trace))
		return;
	va_start(ap, fmt);
	vsnprintf(trace + n, sizeof(trace) - n, fmt, ap);
	va_end(ap);
	strcat(trace, "\n");
}

/* ---- MMIO register file and the uC DMA engine ---------------------------------------------------------------- */
static int dma_stuck;	/* fault: START_DMA never clears */
static struct { u32 src_lo, src_hi, dst_lo, dst_hi, size, flags; int done; } dma;

static u32 *reg_slot(struct xe_gt *gt, u32 addr)
{
	for (unsigned i = 0; i < gt->nregs; i++)
		if (gt->regs[i].addr == addr)
			return &gt->regs[i].val;
	if (gt->nregs == NREGS)
		abort();
	gt->regs[gt->nregs].addr = addr;
	gt->regs[gt->nregs].val = 0;
	return &gt->regs[gt->nregs++].val;
}

static u32 xe_mmio_read32(struct xe_mmio *mmio, struct xe_reg reg)
{
	return *reg_slot(container_of(mmio, struct xe_gt, mmio), reg.addr);
}

static void xe_mmio_write32(struct xe_mmio *mmio, struct xe_reg reg, u32 val)
{
	struct xe_gt *gt = container_of(mmio, struct xe_gt, mmio);
	u32 *r = reg_slot(gt, reg.addr);

	tr("gt%u mmio 0x%x=0x%x", gt->info.id, reg.addr, val);
	if (reg.addr != DMA_CTRL.addr) {
		*r = val;
		return;
	}
	*r = (*r & ~(val >> 16)) | (val & (val >> 16));	/* masked register */
	if ((*r & START_DMA) && (val >> 16) & START_DMA) {
		dma.src_lo = *reg_slot(gt, DMA_ADDR_0_LOW.addr);
		dma.src_hi = *reg_slot(gt, DMA_ADDR_0_HIGH.addr);
		dma.dst_lo = *reg_slot(gt, DMA_ADDR_1_LOW.addr);
		dma.dst_hi = *reg_slot(gt, DMA_ADDR_1_HIGH.addr);
		dma.size = *reg_slot(gt, DMA_COPY_SIZE.addr);
		dma.flags = *r & ~START_DMA;
		if (!dma_stuck) {
			*r &= ~START_DMA;
			dma.done = 1;
			tr("gt%u dma-done", gt->info.id);
		}
	}
}

/* The hardware settles before the poll in every case here, so one read decides (xe_mmio.c polls until it does). */
static int xe_mmio_wait32(struct xe_mmio *mmio, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us,
			  u32 *out_val, bool atomic)
{
	struct xe_gt *gt = container_of(mmio, struct xe_gt, mmio);
	u32 v = xe_mmio_read32(mmio, reg);

	(void)timeout_us;
	(void)atomic;
	tr("gt%u wait 0x%x mask=0x%x want=0x%x got=0x%x", gt->info.id, reg.addr, mask, val, v);
	if (out_val)
		*out_val = v;
	return (v & mask) == val ? 0 : -ETIMEDOUT;
}

/* ---- GuC: AUTHENTICATE_HUC over CT ---------------------------------------------------------------------------- */
enum { GUC_AUTH_OK, GUC_AUTH_REFUSED, GUC_AUTH_SILENT } guc_auth;
static u32 auth_rsa;
static int auth_calls;

static int xe_guc_ct_send_block(struct xe_guc_ct *ct, const u32 *action, u32 len)
{
	struct xe_guc *guc = container_of(ct, struct xe_guc, ct);
	struct xe_uc *uc = container_of(guc, struct xe_uc, guc);
	struct xe_gt *gt = container_of(uc, struct xe_gt, uc);

	tr("gt%u ct action=0x%x len=%u arg=0x%x", gt->info.id, action[0], len, len > 1 ? action[1] : 0);
	if (action[0] != XE_GUC_ACTION_AUTHENTICATE_HUC || len != 2)
		return -EPROTO;
	++auth_calls;
	auth_rsa = action[1];
	switch (guc_auth) {
	case GUC_AUTH_OK:
		/* the GuC verifies the RSA signature of the image the DMA put in WOPCM and sets the HuC status */
		if (dma.done)
			*reg_slot(gt, HUC_KERNEL_LOAD_INFO.addr) |= HUC_LOAD_SUCCESSFUL;
		return 0;
	case GUC_AUTH_REFUSED:
		return -EIO;	/* the GuC's error reply (xe_guc_ct.c parse_g2h_response) */
	case GUC_AUTH_SILENT:
		return 0;
	}
	return -EINVAL;
}

// ACTUAL_GUC_AUTH

/* ---- uC steps around HuC in xe_uc_init / xe_uc_init_hw ---------------------------------------------------------- */
#define UC_GT(member, p) container_of(p, struct xe_gt, uc.member)
static int xe_guc_init(struct xe_guc *guc)
{
	tr("gt%u guc-init", UC_GT(guc, guc)->info.id);
	guc->fw.type = XE_UC_FW_TYPE_GUC;
	guc->fw.ucode_size = 0x55000;
	guc->fw.versions.found[XE_UC_FW_VER_COMPATIBILITY] = (struct xe_uc_fw_version){ 1, 18, 0, 0 };
	xe_uc_fw_change_status(&guc->fw, XE_UC_FIRMWARE_LOADABLE);
	return 0;
}
static int xe_gsc_init(struct xe_gsc *gsc)
{
	/* the port removes the LNL GSC entry (E-FW-GSC): GSC is not supported */
	tr("gt%u gsc-init", UC_GT(gsc, gsc)->info.id);
	gsc->fw.type = XE_UC_FW_TYPE_GSC;
	xe_uc_fw_change_status(&gsc->fw, XE_UC_FIRMWARE_NOT_SUPPORTED);
	return 0;
}
static int xe_wopcm_init(struct xe_wopcm *wopcm)
{
	struct xe_gt *gt = UC_GT(wopcm, wopcm);

	wopcm->guc_upload = xe_uc_fw_get_upload_size(&gt->uc.guc.fw);
	wopcm->huc_upload = xe_uc_fw_get_upload_size(&gt->uc.huc.fw);
	tr("gt%u wopcm guc=%u huc=%u", gt->info.id, wopcm->guc_upload, wopcm->huc_upload);
	return 0;
}
static int xe_guc_upload(struct xe_guc *guc)
{
	tr("gt%u guc-upload", UC_GT(guc, guc)->info.id);
	xe_uc_fw_change_status(&guc->fw, XE_UC_FIRMWARE_RUNNING);
	return 0;
}
static int xe_guc_enable_communication(struct xe_guc *guc)
{
	tr("gt%u guc-ct-enable", UC_GT(guc, guc)->info.id);
	return 0;
}
static int xe_gt_record_default_lrcs(struct xe_gt *gt)
{
	tr("gt%u default-lrcs", gt->info.id);
	return 0;
}
static int xe_guc_post_load_init(struct xe_guc *guc)
{
	tr("gt%u guc-post-load", UC_GT(guc, guc)->info.id);
	return 0;
}
static int xe_guc_pc_start(struct xe_guc_pc *pc)
{
	tr("gt%u guc-pc-start", UC_GT(guc.pc, pc)->info.id);
	return 0;
}
static void xe_gsc_load_start(struct xe_gsc *gsc)
{
	tr("gt%u gsc-load-start", UC_GT(gsc, gsc)->info.id);
}
static int vf_uc_init_hw(struct xe_uc *uc)
{
	(void)uc;
	abort();	/* not a VF */
}
static int huc_auth_via_gsccs(struct xe_huc *huc)
{
	(void)huc;
	abort();	/* GSC authentication is for protected content; xe_uc_init_hw asks for the GuC one */
}

/* ---- BOs in GGTT, firmware table, request_firmware ------------------------------------------------------------- */
#define XE_BO_FLAG_SYSTEM BIT(1)
#define XE_BO_FLAG_GGTT BIT(5)
#define XE_BO_FLAG_GGTT_INVALIDATE BIT(14)
static u32 next_ggtt;
static struct xe_bo *bo_new(size_t size)
{
	struct xe_bo *bo = calloc(1, sizeof(*bo));

	bo->vmap.vaddr = calloc(1, size);
	bo->size = size;
	bo->ggtt = next_ggtt;
	next_ggtt += (u32)((size + SZ_4K - 1) & ~(size_t)(SZ_4K - 1));
	return bo;
}
static struct xe_bo *xe_managed_bo_create_from_data(struct xe_device *xe, struct xe_tile *tile, const void *data,
						    size_t size, u32 flags)
{
	struct xe_bo *bo = bo_new(size);

	(void)xe;
	(void)tile;
	CHECK((flags & (XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT)) == (XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT));
	memcpy(bo->vmap.vaddr, data, size);
	return bo;
}
static struct xe_bo *xe_managed_bo_create_pin_map(struct xe_device *xe, struct xe_tile *tile, size_t size, u32 flags)
{
	(void)xe;
	(void)tile;
	(void)flags;
	return bo_new(size);
}
static int xe_managed_bo_reinit_in_vram(struct xe_device *xe, struct xe_tile *tile, struct xe_bo **bo)
{
	(void)xe;
	(void)tile;
	(void)bo;
	abort();	/* integrated: never */
}
#define xe_bo_ggtt_addr(bo) ((bo)->ggtt)
#define xe_map_memcpy_from(xe, dst, map, off, len) ((void)(xe), memcpy((dst), (char *)(map)->vaddr + (off), (len)))
#define drmm_add_action_or_reset(drm, fn, arg) ((void)(drm), (void)(fn), (void)(arg), 0)

static const u8 *blob;
static size_t blob_size;
enum { TABLE_HAS_HUC, TABLE_NO_HUC, TABLE_HUC_BAD_SHA } table;
static int lookups, requests;

/* glue/xnu/platform/bsxe_firmware.cpp contract: 0 hit, ENOENT miss, EIO entry failing its SHA-256 */
static int bsxe_fw_lookup(const char *name, const void **data, size_t *size)
{
	++lookups;
	*data = NULL;
	*size = 0;
	if (strcmp(name, "xe/lnl_huc.bin") != 0 || table == TABLE_NO_HUC)
		return ENOENT;
	if (table == TABLE_HUC_BAD_SHA)
		return EIO;
	*data = blob;
	*size = blob_size;
	return 0;
}

struct firmware { size_t size; const u8 *data; };
static struct firmware fw_obj;
/* LinuxKPI request_firmware -> nmx_xnu_firmware_load -> bsxe_fw_lookup (E-SHIM-FW), errno negated */
static int request_firmware(const struct firmware **fw, const char *name, struct device *dev)
{
	const void *data;
	size_t size;
	int err;

	(void)dev;
	++requests;
	tr("request %s", name);
	err = bsxe_fw_lookup(name, &data, &size);
	if (err) {
		*fw = NULL;
		return -err;
	}
	fw_obj.data = data;
	fw_obj.size = size;
	*fw = &fw_obj;
	return 0;
}
static void release_firmware(const struct firmware *fw) { (void)fw; }

/* ---- xe_modparam and the switch inputs ---------------------------------------------------------------------- */
struct xe_modparam { char *guc_firmware_path; char *huc_firmware_path; char *gsc_firmware_path; };
static struct xe_modparam xe_modparam = { .guc_firmware_path = NULL, .huc_firmware_path = "",
					  .gsc_firmware_path = "" };
static int huc_wanted;
static int bsxe_huc_wanted(void) { return huc_wanted; }
static char last_pairs[128];
static void bsxe_log_v1(const char *ev, int rc, const char *pairs)
{
	(void)ev;
	(void)rc;
	snprintf(last_pairs, sizeof(last_pairs), "%s", pairs);
}

// ACTUAL_HUC_SELECT

// ACTUAL_UC_FW

// ACTUAL_HUC

// ACTUAL_UC

#define copy_from_user(dst, src, n) (memcpy((dst), (src), (n)), 0)
#define copy_to_user(dst, src, n) (memcpy((dst), (src), (n)), 0)
// ACTUAL_QUERY

/* ---- scenarios ------------------------------------------------------------------------------------------------- */
static struct xe_device xe;
static struct xe_gt gts[2];

struct result {
	int init_rc[2], hw_rc[2];
	int probe_rc;
	/* the media GT's HuC when xe_device_probe parks at G3, where BigSurfXe-173 read it for its stage-3 report */
	struct { int seen, status, dma_done, auth_calls; u32 load_info; } g3;
	int query_rc;
	struct drm_xe_query_uc_fw_version resp;
};
static struct result *cur;

/*
 * xe_device_probe's two GT loops, pasted from the fork-edited xe_device.c (// ACTUAL_PROBE_*): G2 before the
 * xe_gt_init_hwconfig loop, G3 after GT0's xe_gt_init only. Of xe_gt.c only the uC calls: xe_gt_init_hwconfig ->
 * xe_uc_init (xe_gt.c:568), xe_gt_init -> all_fw_domain_init -> xe_uc_init_hw (xe_gt.c:522).
 */
#define for_each_gt(gt__, xe__, id__)                                                                        \
	for ((id__) = 0; (id__) < 2 &&                                                                       \
	     (((gt__) = (id__) == 0 ? (xe__)->tiles[0].primary_gt : (xe__)->tiles[0].media_gt), 1); (id__)++)
enum { BSXE_GATE_2 = 2, BSXE_GATE_3 = 3 };

static int bsxe_gate(int gate)
{
	struct xe_gt *media = xe.tiles[0].media_gt;

	tr("gate %d", gate);
	if (gate == BSXE_GATE_3) {
		cur->g3.seen = 1;
		cur->g3.status = media->uc.huc.fw.status;
		cur->g3.dma_done = dma.done;
		cur->g3.auth_calls = auth_calls;
		cur->g3.load_info = xe_mmio_read32(&media->mmio, HUC_KERNEL_LOAD_INFO);
	}
	return 0;
}

static int xe_gt_init_hwconfig(struct xe_gt *gt)
{
	int err = xe_uc_init(&gt->uc);

	cur->init_rc[gt->info.id] = err;
	tr("gt%d init=%d guc=%d huc=%d", gt->info.id, err, gt->uc.guc.fw.status, gt->uc.huc.fw.status);
	return err;
}

static int xe_gt_init(struct xe_gt *gt)
{
	int err = xe_uc_init_hw(&gt->uc);

	cur->hw_rc[gt->info.id] = err;
	tr("gt%d init_hw=%d guc=%d huc=%d", gt->info.id, err, gt->uc.guc.fw.status, gt->uc.huc.fw.status);
	return err;
}

static int probe_gts(struct xe_device *xe)
{
	struct xe_gt *gt;
	u8 last_gt;
	u8 id;
	int err;

// ACTUAL_PROBE_HWCONFIG
// ACTUAL_PROBE_GT_INIT
	return 0;

err_fini_gt:
	tr("probe err=%d last_gt=%u", err, last_gt);
	return err;
}

static void boot(int wanted, int tbl, int auth, int stuck, struct result *r)
{
	memset(&xe, 0, sizeof(xe));
	memset(gts, 0, sizeof(gts));
	memset(&dma, 0, sizeof(dma));
	memset(r, 0, sizeof(*r));
	cur = r;
	trace[0] = msgs[0] = last_pairs[0] = 0;
	lookups = requests = auth_calls = 0;
	auth_rsa = 0;
	next_ggtt = 0x00a00000;
	huc_wanted = wanted;
	table = tbl;
	guc_auth = auth;
	dma_stuck = stuck;
	xe.info.platform = XE_LUNARLAKE;
	xe.info.media_ver = 20;
	xe.tiles[0].xe = &xe;
	xe.tiles[0].primary_gt = &gts[0];
	xe.tiles[0].media_gt = &gts[1];
	for (int i = 0; i < 2; i++) {
		gts[i].tile = &xe.tiles[0];
		gts[i].info.id = (u8)i;
	}

	bsxe_xe_huc_select();
	r->probe_rc = probe_gts(&xe);

	struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION, .size = sizeof(r->resp),
					 .data = (uintptr_t)&r->resp };
	r->resp.uc_type = XE_QUERY_UC_TYPE_HUC;
	r->query_rc = query_uc_fw_version(&xe, &q);
	tr("query huc rc=%d version=%u.%u.%u", r->query_rc, r->resp.major_ver, r->resp.minor_ver, r->resp.patch_ver);
}

static const char *find(const char *hay, const char *needle) { return hay ? strstr(hay, needle) : NULL; }

/* events appear in this order in the trace */
static int ordered(const char *const *events, unsigned n)
{
	const char *at = trace;

	for (unsigned i = 0; i < n; i++) {
		at = find(at, events[i]);
		if (!at) {
			fprintf(stderr, "missing or out of order: %s\n", events[i]);
			return 0;
		}
	}
	return 1;
}

static void expect_no_huc(const struct result *r)
{
	struct xe_huc *huc = &gts[1].uc.huc;

	CHECK(r->init_rc[0] == 0 && r->init_rc[1] == 0 && r->hw_rc[0] == 0 && r->hw_rc[1] == 0 && r->probe_rc == 0);
	CHECK(huc->fw.status == XE_UC_FIRMWARE_DISABLED);
	CHECK(gts[0].uc.huc.fw.status == XE_UC_FIRMWARE_NOT_SUPPORTED);
	CHECK(requests == 0 && auth_calls == 0 && !dma.done);
	CHECK(gts[1].uc.wopcm.huc_upload == 0);
	CHECK(gts[0].uc.guc.fw.status == XE_UC_FIRMWARE_RUNNING && gts[1].uc.guc.fw.status == XE_UC_FIRMWARE_RUNNING);
	CHECK(r->query_rc == -ENODEV);
	CHECK(!find(trace, "0xc300=") && !find(trace, "ct action"));
}

int main(int argc, char **argv)
{
	struct result r;
	FILE *f;
	unsigned major = 0, minor = 0, patch = 0;

	if (argc != 3 || !(f = fopen(argv[1], "rb")))
		return 2;
	fseek(f, 0, SEEK_END);
	blob_size = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	blob = malloc(blob_size);
	if (fread((void *)blob, 1, blob_size, f) != blob_size)
		return 2;
	fclose(f);

	if (!strcmp(argv[2], "trace-off")) {
		boot(0, TABLE_HAS_HUC, GUC_AUTH_OK, 0, &r);
		fputs(trace, stdout);
		return 0;
	}
	if (sscanf(argv[2], "%u.%u.%u", &major, &minor, &patch) != 3)
		return 2;

	/* 1. switch off (the default): no lookup, no request, HuC disabled, the GuC sequence alone */
	boot(0, TABLE_HAS_HUC, GUC_AUTH_OK, 0, &r);
	expect_no_huc(&r);
	CHECK(lookups == 0);
	CHECK(find(last_pairs, "wanted=0 blob=0 on=0") != NULL);
	CHECK(xe_modparam.huc_firmware_path && !*xe_modparam.huc_firmware_path);
	static char off_trace[sizeof(trace)];
	strcpy(off_trace, trace);

	/* 2. switch on, blob embedded, the GuC authenticates: Linux's order and the query's version */
	boot(1, TABLE_HAS_HUC, GUC_AUTH_OK, 0, &r);
	{
		struct xe_uc_fw *fw = &gts[1].uc.huc.fw;
		struct xe_uc_fw_version *v = &fw->versions.found[XE_UC_FW_VER_RELEASE];
		static const char *const order[] = {
			"gt1 guc-init", "request xe/lnl_huc.bin", "gt1 gsc-init", "gt1 wopcm", "gt1 mmio 0xc300=",
			"gt1 dma-done", "gt1 guc-upload", "gt1 guc-ct-enable", "gt1 default-lrcs", "gt1 guc-post-load",
			"gt1 guc-pc-start", "gt1 ct action=0x4000", "gt1 wait 0xc1dc", "gt1 gsc-load-start",
		};
		char want[64];

		CHECK(xe_modparam.huc_firmware_path == NULL);
		CHECK(find(last_pairs, "wanted=1 blob=0 on=1") != NULL);
		CHECK(r.init_rc[0] == 0 && r.init_rc[1] == 0 && r.hw_rc[0] == 0 && r.hw_rc[1] == 0);
		CHECK(requests == 1);	/* media GT only; the primary GT's HuC is not supported (xe_huc.c:75-79) */
		CHECK(gts[0].uc.huc.fw.status == XE_UC_FIRMWARE_NOT_SUPPORTED);
		CHECK(fw->status == XE_UC_FIRMWARE_RUNNING);
		CHECK(fw->has_gsc_headers && gts[1].uc.huc.gsc_pkt != NULL);
		CHECK(v->major == major && v->minor == minor && v->patch == patch);
		CHECK(fw->css_offset > 0 && fw->rsa_size > 0 && fw->ucode_size > 0);
		CHECK((size_t)fw->css_offset + sizeof(struct uc_css_header) + fw->ucode_size + fw->rsa_size <= blob_size);
		CHECK(fw->size == blob_size);
		CHECK(gts[1].uc.wopcm.huc_upload == sizeof(struct uc_css_header) + fw->ucode_size);
		CHECK(gts[0].uc.wopcm.huc_upload == 0);
		CHECK(ordered(order, ARRAY_SIZE(order)));
		/*
		 * xe_device_probe's order: both GTs' xe_uc_init after G2, GT0's xe_uc_init_hw, G3, then the media GT's
		 * xe_uc_init_hw. At G3 the media GT's HuC is LOADABLE from xe_huc_init (xe_huc.c:97), not uploaded and not
		 * authenticated: BigSurfXe-173's stage-3 report read it there (status 7, bit 0 clear, query -19).
		 */
		static const char *const probe_order[] = {
			"gate 2", "gt0 init=0", "gt1 init=0", "gt0 guc-upload", "gt0 init_hw=0", "gate 3",
			"gt1 mmio 0xc300=", "gt1 guc-upload", "gt1 ct action=0x4000", "gt1 init_hw=0 guc=10 huc=10",
		};
		CHECK(r.probe_rc == 0);
		CHECK(ordered(probe_order, ARRAY_SIZE(probe_order)));
		CHECK(r.g3.seen && r.g3.status == XE_UC_FIRMWARE_LOADABLE && !r.g3.dma_done && r.g3.auth_calls == 0);
		CHECK(!(r.g3.load_info & HUC_LOAD_SUCCESSFUL));
		/* DMA: from the BO's GGTT address plus the CSS offset, to WOPCM offset 0, header plus uCode, HuC ukernel */
		CHECK(dma.done && dma.src_lo == fw->bo->ggtt + fw->css_offset && dma.src_hi == DMA_ADDRESS_SPACE_GGTT);
		CHECK(dma.dst_lo == 0 && dma.dst_hi == DMA_ADDRESS_SPACE_WOPCM);
		CHECK(dma.size == sizeof(struct uc_css_header) + fw->ucode_size);
		CHECK(dma.flags == HUC_UKERNEL);
		CHECK(find(trace, "gt1 mmio 0xc314=0x2000000\n") != NULL);	/* HUC_UKERNEL masked off after the DMA */
		/* the GuC gets the RSA's GGTT address (xe_huc.c:253-254) */
		CHECK(auth_calls == 1 && auth_rsa == fw->bo->ggtt + xe_uc_fw_rsa_offset(fw));
		CHECK(xe_huc_is_authenticated(&gts[1].uc.huc, XE_HUC_AUTH_VIA_GUC));
		CHECK(r.query_rc == 0 && r.resp.major_ver == major && r.resp.minor_ver == minor &&
		      r.resp.patch_ver == patch && r.resp.branch_ver == 0);
		snprintf(want, sizeof(want), "Using HuC firmware from xe/lnl_huc.bin version %u.%u.%u", major, minor, patch);
		CHECK(find(msgs, want) != NULL);
		CHECK(!find(msgs, "err:"));
	}

	/* 3. the GuC refuses AUTHENTICATE_HUC: the GT stays up without HuC (xe_uc.c:213-215) */
	boot(1, TABLE_HAS_HUC, GUC_AUTH_REFUSED, 0, &r);
	CHECK(r.init_rc[1] == 0 && r.hw_rc[1] == 0);
	CHECK(gts[1].uc.huc.fw.status == XE_UC_FIRMWARE_LOAD_FAIL);
	CHECK(gts[1].uc.guc.fw.status == XE_UC_FIRMWARE_RUNNING);
	CHECK(find(trace, "gt1 gsc-load-start") && !find(trace, "gt1 wait 0xc1dc"));
	CHECK(r.query_rc == -ENODEV);
	CHECK(find(msgs, "HuC: failed to trigger auth via GuC") != NULL);

	/* 4. the GuC accepts, the HuC never reports HUC_LOAD_SUCCESSFUL: same outcome after the wait */
	boot(1, TABLE_HAS_HUC, GUC_AUTH_SILENT, 0, &r);
	CHECK(r.init_rc[1] == 0 && r.hw_rc[1] == 0);
	CHECK(gts[1].uc.huc.fw.status == XE_UC_FIRMWARE_LOAD_FAIL);
	CHECK(find(trace, "gt1 wait 0xc1dc mask=0x1 want=0x1 got=0x0") && find(trace, "gt1 gsc-load-start"));
	CHECK(r.query_rc == -ENODEV);
	CHECK(find(msgs, "HuC: firmware not verified") != NULL);

	/* 5. the DMA never completes: Linux fails this GT's uC init before the GuC upload (xe_uc.c:189-191) */
	boot(1, TABLE_HAS_HUC, GUC_AUTH_OK, 1, &r);
	CHECK(r.hw_rc[0] == 0 && r.hw_rc[1] == -ETIMEDOUT && r.probe_rc == -ETIMEDOUT && r.g3.seen);
	CHECK(gts[1].uc.huc.fw.status == XE_UC_FIRMWARE_LOAD_FAIL);
	CHECK(!find(trace, "gt1 guc-upload") && find(trace, "gt0 guc-upload"));
	CHECK(r.query_rc == -ENODEV);

	/* 6. switch on, kext without the HuC row, or an entry failing its SHA-256: today's GT, HuC disabled */
	boot(1, TABLE_NO_HUC, GUC_AUTH_OK, 0, &r);
	expect_no_huc(&r);
	CHECK(lookups == 1 && find(last_pairs, "wanted=1 blob=-2 on=0") != NULL);
	CHECK(!strcmp(trace, off_trace));
	boot(1, TABLE_HUC_BAD_SHA, GUC_AUTH_OK, 0, &r);
	expect_no_huc(&r);
	CHECK(lookups == 1 && find(last_pairs, "wanted=1 blob=-5 on=0") != NULL);
	CHECK(!strcmp(trace, off_trace));

	CHECK(warn_count == 0);
	if (failures) {
		fprintf(stderr, "%s\n---\n%s", trace, msgs);
		printf("huc FAIL %u/%u\n", failures, checks);
		return 1;
	}
	printf("huc PASS checks=%u\n", checks);
	return 0;
}
