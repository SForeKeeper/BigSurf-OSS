// SPDX-License-Identifier: MIT
/*
 * #675, #626: host verification of BigSurfXe's vendored i915/display functions and KMS DP glue on Xe2_LPD
 * (display version 20, Lunar Lake: pipes A/B/C with pipe_mask 0x7, 4096-block DBuf S1-S4, 38.4 MHz CDCLK ref).
 * predict_multipipe.py pastes the production code from vendor/drm-kmod/drivers/gpu/drm/i915/display and
 * glue/xe/bsxe_kms_fb.c at the ACTUAL_* markers below.
 */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
enum irqreturn { IRQ_NONE = 0, IRQ_HANDLED = 1 };
typedef enum irqreturn irqreturn_t;

#define U8_MAX 0xffu
#define U16_MAX 0xffffu
#define U32_MAX 0xffffffffu
#define BIT(n) (1u << (n))
#define BIT_ULL(n) (1ull << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define DIV_ROUND_UP_ULL(n, d) (((u64)(n) + (u64)(d) - 1) / (u64)(d))
#define DIV_ROUND_DOWN_ULL(n, d) ((u64)(n) / (u64)(d))
#define DIV64_U64_ROUND_UP(n, d) (((u64)(n) + (u64)(d) - 1) / (u64)(d))
#define DIV_ROUND_CLOSEST(x, d) (((x) + ((d) / 2)) / (d))
#define mul_u32_u32(a, b) ((u64)(u32)(a) * (u64)(u32)(b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define max3(a, b, c) max(max(a, b), c)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp_t(t, v, lo, hi) min_t(t, max_t(t, v, lo), hi)
#define hweight8(x) __builtin_popcount((u8)(x))
#define hweight16(x) __builtin_popcount((u16)(x))
#define hweight32(x) __builtin_popcount((u32)(x))
#define is_power_of_2(x) ((x) != 0 && (((x) & ((x) - 1)) == 0))
#define __ffs(x) (__builtin_ctz((unsigned int)(x)))
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define fallthrough __attribute__((fallthrough))
#define WARN_ON(c) ((int)(!!(c)))
#define drm_WARN_ON(d, c) ((void)(d), WARN_ON(c))
#define drm_WARN(d, c, ...) ((void)(d), WARN_ON(c))
#define MISSING_CASE(x) ((void)(x))
#define drm_dbg_kms(...) ((void)0)
#define lt_dbg(...) ((void)0)
#define str_yes_no(v) ((v) ? "yes" : "no")
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define REG_GENMASK(h, l) ((~0u >> (31 - (h))) & ~((1u << (l)) - 1))
#define REG_FIELD_GET(mask, v) (((v) & (mask)) >> __builtin_ctz(mask))
#define REG_FIELD_PREP(mask, v) ((((u32)(v)) << __builtin_ctz(mask)) & (mask))
#define msecs_to_jiffies(m) (m)

/* Fixed-point 16.16 helpers matching vendor/linux-6.14/drivers/gpu/drm/i915/i915_fixed.h. */
typedef struct { u32 val; } uint_fixed_16_16_t;
#define FP_16_16_MAX ((uint_fixed_16_16_t){ .val = U32_MAX })
static inline uint_fixed_16_16_t u32_to_fixed16(u32 v) { return (uint_fixed_16_16_t){ v << 16 }; }
static inline u32 fixed16_to_u32_round_up(uint_fixed_16_16_t fp) { return DIV_ROUND_UP(fp.val, 1u << 16); }
static inline uint_fixed_16_16_t add_fixed16_u32(uint_fixed_16_16_t a, u32 b) { return (uint_fixed_16_16_t){ a.val + (b << 16) }; }
static inline uint_fixed_16_16_t max_fixed16(uint_fixed_16_16_t a, uint_fixed_16_16_t b) { return a.val > b.val ? a : b; }
static inline uint_fixed_16_16_t min_fixed16(uint_fixed_16_16_t a, uint_fixed_16_16_t b) { return a.val < b.val ? a : b; }
static inline uint_fixed_16_16_t div_fixed16(u32 val, u32 d) { return (uint_fixed_16_16_t){ (u32)DIV64_U64_ROUND_UP((u64)val << 16, d) }; }
static inline uint_fixed_16_16_t mul_u32_fixed16(u32 val, uint_fixed_16_16_t mul) { return (uint_fixed_16_16_t){ (u32)((u64)val * mul.val) }; }
static inline u32 mul_round_up_u32_fixed16(u32 val, uint_fixed_16_16_t mul) { return (u32)DIV64_U64_ROUND_UP((u64)val * mul.val, 1u << 16); }
static inline u32 div_round_up_fixed16(uint_fixed_16_16_t val, uint_fixed_16_16_t d) { return DIV_ROUND_UP(val.val, d.val); }
static inline int fxp_q4_from_int(int v) { return v << 4; }
static inline int fxp_q4_to_int(int v) { return v >> 4; }
static inline int fxp_q4_to_int_roundup(int v) { return (v + 15) >> 4; }
typedef union { u32 full; } fixed20_12;
static inline u32 dfixed_const(u32 v) { return v << 12; }

enum pipe { INVALID_PIPE = -1, PIPE_A = 0, PIPE_B, PIPE_C, PIPE_D, I915_MAX_PIPES };
enum port { PORT_NONE = -1, PORT_A = 0, PORT_B, PORT_TC1 = 4, PORT_TC2, PORT_TC3, PORT_TC4, I915_MAX_PORTS };
enum phy { PHY_NONE = -1, PHY_A = 0, PHY_B, PHY_C, PHY_D, PHY_E, I915_MAX_PHYS };
enum plane_id { PLANE_PRIMARY = 0, PLANE_SPRITE0, PLANE_CURSOR, I915_MAX_PLANES };
enum dbuf_slice { DBUF_S1 = 0, DBUF_S2, DBUF_S3, DBUF_S4, I915_MAX_DBUF_SLICES };
enum intel_output_type { INTEL_OUTPUT_UNUSED = 0, INTEL_OUTPUT_DP = 7, INTEL_OUTPUT_EDP = 9, INTEL_OUTPUT_DP_MST = 10 };
enum drm_connector_status { connector_status_connected = 1, connector_status_disconnected = 2 };
enum drm_dp_phy { DP_PHY_DPRX = 0 };

#define DRM_MODE_CONNECTOR_DisplayPort 10
#define DRM_MODE_CONNECTOR_eDP 14
#define DRM_MODE_FLAG_INTERLACE BIT(4)
#define DRM_FORMAT_ARGB8888 0x34325241u
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define DRM_MODE_ROTATE_0 BIT(0)
#define DRM_MODE_ROTATE_90 BIT(1)
#define DRM_MODE_ROTATE_270 BIT(3)
#define I915_FORMAT_MOD_X_TILED 1ULL
#define I915_FORMAT_MOD_Y_TILED 2ULL
#define I915_FORMAT_MOD_Yf_TILED 3ULL
#define I915_FORMAT_MOD_4_TILED 4ULL

#define DP_RECEIVER_CAP_SIZE 0xf
#define DP_LINK_STATUS_SIZE 6
#define DP_LANE0_1_STATUS 0x202
#define DP_LANE_ALIGN_STATUS_UPDATED 0x204
#define DP_INTERLANE_ALIGN_DONE (1 << 0)
#define DP_SINK_STATUS 0x205
#define DP_RECEIVE_PORT_0_STATUS (1 << 0)
#define DP_LANE_CR_DONE (1 << 0)
#define DP_LANE_CHANNEL_EQ_DONE (1 << 1)
#define DP_LANE_SYMBOL_LOCKED (1 << 2)
#define DP_CHANNEL_EQ_BITS (DP_LANE_CR_DONE | DP_LANE_CHANNEL_EQ_DONE | DP_LANE_SYMBOL_LOCKED)
#define DP_128B132B_LANE_CHANNEL_EQ_DONE (1 << 1)
#define DP_128B132B_DPRX_EQ_INTERLANE_ALIGN_DONE (1 << 2)
#define DP_MAX_SUPPORTED_RATES 8

/* Xe2_LPD PMDemand register masks from vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_pmdemand.c / i915_reg.h. */
#define XELPDP_PMDEMAND_QCLK_GV_BW_MASK REG_GENMASK(15, 0)
#define XELPDP_PMDEMAND_VOLTAGE_INDEX_MASK REG_GENMASK(18, 16)
#define XELPDP_PMDEMAND_QCLK_GV_INDEX_MASK REG_GENMASK(22, 20)
#define XELPDP_PMDEMAND_PIPES_MASK REG_GENMASK(27, 26)
#define XELPDP_PMDEMAND_DBUFS_MASK REG_GENMASK(29, 28)
#define XELPDP_PMDEMAND_PHYS_MASK REG_GENMASK(31, 29)
#define XE3_PMDEMAND_PIPES_MASK REG_GENMASK(31, 28)
#define XELPDP_PMDEMAND_CDCLK_FREQ_MASK REG_GENMASK(10, 0)
#define XELPDP_PMDEMAND_DDICLK_FREQ_MASK REG_GENMASK(21, 12)
#define XELPDP_PMDEMAND_SCALERS_MASK REG_GENMASK(26, 24)
#define XELPDP_PMDEMAND_PLLS_MASK REG_GENMASK(31, 29)

/* Power domain identifiers for xelpdp_power_wells_main inspection. */
enum intel_display_power_domain {
	POWER_DOMAIN_PIPE_A = 0,
	POWER_DOMAIN_PIPE_B,
	POWER_DOMAIN_PIPE_C,
	POWER_DOMAIN_PIPE_D,
	POWER_DOMAIN_PORT_DDI_LANES_A,
	POWER_DOMAIN_PORT_DDI_LANES_B,
	POWER_DOMAIN_PORT_DDI_LANES_TC1,
	POWER_DOMAIN_PORT_DDI_LANES_TC2,
	POWER_DOMAIN_PORT_DDI_LANES_TC3,
	POWER_DOMAIN_PORT_DDI_LANES_TC4,
	POWER_DOMAIN_AUDIO_MMIO,
	POWER_DOMAIN_AUDIO_PLAYBACK,
	POWER_DOMAIN_VGA,
	POWER_DOMAIN_DC_OFF,
	POWER_DOMAIN_INIT,
	POWER_DOMAIN_NUM
};
#define XELPD_PW_B_POWER_DOMAINS POWER_DOMAIN_PIPE_B
#define XELPD_PW_C_POWER_DOMAINS POWER_DOMAIN_PIPE_C
#define XELPD_PW_D_POWER_DOMAINS POWER_DOMAIN_PIPE_D
struct i915_power_domain_list {
	const enum intel_display_power_domain *list;
	u8 count;
};
#define I915_DECL_PW_DOMAINS(name, ...) \
	static const enum intel_display_power_domain _##name##_list[] = { __VA_ARGS__ }; \
	static const struct i915_power_domain_list name = { _##name##_list, ARRAY_SIZE(_##name##_list) }

struct skl_ddb_entry { u16 start, end; };
static inline u16 skl_ddb_entry_size(const struct skl_ddb_entry *e) { return e->end - e->start; }
static inline bool skl_ddb_entry_equal(const struct skl_ddb_entry *a, const struct skl_ddb_entry *b)
{
	return a->start == b->start && a->end == b->end;
}

struct skl_wm_params {
	bool x_tiled, y_tiled, rc_surface, is_planar;
	u32 width;
	u8 cpp;
	u32 plane_pixel_rate;
	u32 y_min_scanlines;
	u32 plane_bytes_per_line;
	uint_fixed_16_16_t plane_blocks_per_line;
	uint_fixed_16_16_t y_tile_minimum;
	u32 linetime_us;
	u32 dbuf_block_size;
};

struct skl_wm_level {
	u16 min_ddb_alloc;
	u16 blocks;
	u8 lines;
	bool enable;
	bool ignore_lines;
	bool can_sagv;
	bool auto_min_alloc_wm_enable;
};

struct skl_plane_wm {
	struct skl_wm_level wm[8];
	struct skl_wm_level uv_wm[8];
	struct skl_wm_level trans_wm;
	struct {
		struct skl_wm_level wm0;
		struct skl_wm_level trans_wm;
	} sagv;
	bool is_planar;
};

struct skl_pipe_wm {
	struct skl_plane_wm planes[I915_MAX_PLANES];
	bool use_sagv_wm;
};

struct intel_cdclk_vals {
	u32 cdclk;
	u16 refclk;
	u8 divider;
	u8 ratio;
	u16 waveform;
};

struct intel_cdclk_config {
	unsigned int cdclk, vco, ref, bypass;
	u8 voltage_level;
	bool joined_mbus;
};

struct drm_modeset_lock { int locked; };
struct drm_modeset_acquire_ctx { int dummy; };
static inline int drm_modeset_lock(struct drm_modeset_lock *l, struct drm_modeset_acquire_ctx *ctx)
{
	(void)ctx;
	l->locked = 1;
	return 0;
}
static inline void drm_modeset_unlock(struct drm_modeset_lock *l) { l->locked = 0; }
static inline void drm_modeset_lock_assert_held(struct drm_modeset_lock *l) { assert(l->locked); }

struct completion { int done; };
static inline int wait_for_completion_timeout(struct completion *c, unsigned int t) { (void)c; (void)t; return 1; }
struct drm_crtc_commit { struct completion hw_done; };

struct drm_display_mode {
	int clock;
	int crtc_clock;
	int hdisplay, crtc_hdisplay;
	int htotal, crtc_htotal;
	int vdisplay, crtc_vdisplay;
	int crtc_vblank_start;
	int vtotal, crtc_vtotal;
	int flags;
};

struct drm_format_info {
	u8 cpp[2];
	u8 num_planes;
	bool is_yuv;
};

struct drm_framebuffer {
	const struct drm_format_info *format;
	u64 modifier;
};

struct drm_rect { int x1, y1, x2, y2; };
static inline int drm_rect_width(const struct drm_rect *r) { return r->x2 - r->x1; }

struct drm_device;
struct drm_i915_private;
struct intel_display;
struct intel_crtc;
struct intel_encoder;
struct intel_connector;
struct intel_dp;

struct drm_plane { struct drm_device *dev; };
struct intel_plane {
	struct drm_plane base;
	enum plane_id id;
	enum pipe pipe;
	bool async_flip;
};

struct intel_plane_state {
	struct { struct drm_plane *plane; struct drm_rect src; } uapi;
	struct { const struct drm_framebuffer *fb; unsigned int rotation; } hw;
	bool visible;
};

struct drm_crtc_state { bool enable; bool active; bool async_flip; struct drm_crtc *crtc; bool mode_changed, active_changed, connectors_changed; };
struct drm_crtc {
	struct drm_device *dev;
	struct { int id; } base;
	const char *name;
	struct drm_modeset_lock mutex;
	struct drm_crtc_state *state;
	struct drm_plane *cursor;
	int index;
};

struct intel_crtc_state {
	struct drm_crtc_state uapi;
	struct {
		bool enable;
		bool active;
		struct drm_display_mode adjusted_mode;
		struct drm_display_mode pipe_mode;
	} hw;
	u32 output_types;
	int output_format;
	int port_clock;
	int lane_count;
	int pipe_bpp;
	int pixel_rate;
	int min_cdclk[I915_MAX_PLANES];
	u8 min_voltage_level;
	bool double_wide;
	bool has_audio;
	bool fec_enable;
	u8 joiner_pipes;
	u8 nv12_planes;
	u32 active_planes;
	u64 rel_data_rate[I915_MAX_PLANES];
	u64 rel_data_rate_y[I915_MAX_PLANES];
	int framestart_delay;
	bool wm_level_disabled;
	struct {
		bool compression_enable;
		int compressed_bpp_x16;
		int slice_count;
		int num_streams;
	} dsc;
	struct {
		struct {
			struct skl_pipe_wm raw;
			struct skl_pipe_wm optimal;
			struct skl_ddb_entry ddb;
			struct skl_ddb_entry plane_ddb[I915_MAX_PLANES];
			struct skl_ddb_entry plane_ddb_y[I915_MAX_PLANES];
			u16 plane_min_ddb[I915_MAX_PLANES];
			u16 plane_interim_ddb[I915_MAX_PLANES];
		} skl;
	} wm;
};

struct intel_crtc {
	struct drm_crtc base;
	enum pipe pipe;
	struct intel_crtc_state state_storage;
};

struct drm_encoder {
	struct drm_device *dev;
	struct { int id; } base;
	const char *name;
};

struct intel_encoder {
	struct drm_encoder base;
	enum port port;
	enum intel_output_type type;
	int link_check_queued;
	int retrain_commits;
};

struct drm_connector;
struct drm_connector_state {
	struct drm_connector *connector;
	struct drm_encoder *best_encoder;
	struct drm_crtc *crtc;
	struct drm_crtc_commit *commit;
};

struct drm_connector {
	struct drm_device *dev;
	int connector_type;
	enum drm_connector_status status;
	struct drm_connector_state *state;
};

struct intel_connector {
	struct drm_connector base;
	struct intel_dp *mst_port;
	struct intel_encoder *encoder;
};

struct drm_dp_aux {
	u8 link_status[DP_LINK_STATUS_SIZE];
	int read_rc;
	int reads;
};

struct intel_dp_mst_encoder { struct intel_encoder base; };

struct intel_dp {
	struct drm_dp_aux aux;
	void *tunnel;
	struct intel_connector *attached_connector;
	struct intel_dp_mst_encoder *mst_encoders[I915_MAX_PIPES];
	bool is_mst;
	bool link_trained;
	bool psr_on;
	bool psr_link_ok;
	bool reset_link_params;
	bool use_max_params;
	u8 sink_count;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	int link_rate;
	int lane_count;
	int common_rates[DP_MAX_SUPPORTED_RATES];
	int num_common_rates;
	struct {
		int max_rate;
		int max_lane_count;
		int force_rate;
		int force_lane_count;
		bool force_retrain;
		bool retrain_disabled;
		int seq_train_failures;
	} link;
};

struct intel_digital_port {
	struct intel_encoder base;
	struct intel_dp dp;
};

struct intel_global_state {
	struct intel_atomic_state *state;
	bool changed;
};

struct intel_dbuf_state {
	struct intel_global_state base;
	struct skl_ddb_entry ddb[I915_MAX_PIPES];
	unsigned int weight[I915_MAX_PIPES];
	u8 slices[I915_MAX_PIPES];
	u8 enabled_slices;
	u8 active_pipes;
	bool joined_mbus;
};

struct intel_bw_state {
	struct intel_global_state base;
	u16 qgv_point_peakbw;
	u8 pipe_sagv_reject;
	u8 active_pipes;
};

struct intel_cdclk_state {
	struct intel_global_state base;
	struct intel_cdclk_config actual;
	int min_cdclk[I915_MAX_PIPES];
	u8 min_voltage_level[I915_MAX_PIPES];
	int force_min_cdclk;
	int bw_min_cdclk;
	u8 active_pipes;
};

struct xelpdp_pmdemand_params {
	u16 qclk_gv_bw;
	u8 voltage_index;
	u8 qclk_gv_index;
	u8 active_pipes;
	u8 active_dbufs;
	u8 active_phys;
	u16 cdclk_freq_mhz;
	u16 ddiclk_max;
	u8 scalers;
	u8 plls;
};

struct intel_pmdemand_state {
	struct intel_global_state base;
	u16 active_combo_phys_mask;
	int ddi_clocks[I915_MAX_PIPES];
	struct xelpdp_pmdemand_params params;
};

struct drm_atomic_state {
	struct drm_device *dev;
	bool allow_modeset;
	int num_connector;
	struct {
		struct drm_connector *ptr;
		struct drm_connector_state *old_state;
		struct drm_connector_state *new_state;
	} connectors[4];
};

struct intel_atomic_state {
	struct drm_atomic_state base;
	struct intel_crtc *crtcs[I915_MAX_PIPES];
	struct intel_crtc_state *old_crtc_states[I915_MAX_PIPES];
	struct intel_crtc_state *new_crtc_states[I915_MAX_PIPES];
	int num_crtcs;
	struct intel_dbuf_state old_dbuf, new_dbuf;
	struct intel_bw_state old_bw, new_bw;
	struct intel_cdclk_state old_cdclk, new_cdclk;
	struct intel_pmdemand_state old_pmdemand, new_pmdemand;
	bool pmdemand_needs;
	bool connector_modeset[4];
};

struct dbuf_info { int size; u8 slice_mask; };
struct display_info_double {
	struct dbuf_info dbuf;
	bool has_ipc;
	bool has_mbus_joining;
};

struct runtime_info_double {
	u8 pipe_mask;
	u8 joiner_pipes_mask;
	bool has_sagv;
	bool has_dsc;
};

struct intel_bw_info {
	unsigned int num_qgv_points;
	unsigned int num_planes;
	unsigned int deratedbw[8];
	unsigned int peakbw[8];
};

struct intel_display {
	struct drm_device *drm;
	int ver;
	struct display_info_double info;
	struct runtime_info_double runtime;
	struct { int enable_sagv; } params;
	struct {
		const struct intel_cdclk_vals *table;
		struct intel_cdclk_config hw;
		int max_cdclk_freq;
	} cdclk;
	struct {
		u16 skl_latency[8];
		int num_levels;
		bool ipc_enabled;
	} wm;
	struct {
		u32 block_time_us;
		int status;
	} sagv;
	struct {
		struct intel_bw_info max[6];
	} bw;
	struct intel_plane planes[I915_MAX_PIPES][I915_MAX_PLANES];
	u8 dbuf_slices_log[8];
	int dbuf_slices_log_n;
};

struct drm_mode_config {
	struct drm_modeset_lock connection_mutex;
};

struct drm_device {
	struct drm_mode_config mode_config;
	struct drm_i915_private *i915;
	struct intel_crtc *crtcs[I915_MAX_PIPES];
	int num_crtcs;
	struct intel_connector *connectors[4];
	int num_connectors;
};

struct drm_i915_private {
	struct drm_device drm;
	struct intel_display display;
	struct { bool suspended; } runtime_pm;
};

/* Helpers mapping DRM/i915 types on the host double. */
#define DISPLAY_VER(x) (20)
#define DISPLAY_VERx100(x) (2000)
#define IS_DISPLAY_VER(x, lo, hi) (DISPLAY_VER(x) >= (lo) && DISPLAY_VER(x) <= (hi))
#define DISPLAY_INFO(x) (&to_i915_any(x)->display.info)
#define DISPLAY_RUNTIME_INFO(x) (&to_i915_any(x)->display.runtime)
#define INTEL_NUM_PIPES(x) hweight8(to_i915_any(x)->display.runtime.pipe_mask)
#define HAS_SAGV(i915) (to_i915_any(i915)->display.runtime.has_sagv)
#define HAS_IPC(i915) (to_i915_any(i915)->display.info.has_ipc)
#define HAS_DSC(i915) (to_i915_any(i915)->display.runtime.has_dsc)
#define HAS_DSC_MST(i915) (true)
#define HAS_DOUBLE_BUFFERED_M_N(x) (true)
#define HAS_MBUS_JOINING(x) (true)
#define IS_DG2(x) (false)
#define IS_ALDERLAKE_S(x) (false)
#define IS_ALDERLAKE_P(x) (false)
#define IS_ROCKETLAKE(x) (false)
#define IS_TIGERLAKE(x) (false)
#define IS_KABYLAKE(x) (false)
#define IS_COFFEELAKE(x) (false)
#define IS_COMETLAKE(x) (false)
#define IS_BROADWELL(x) (false)
#define IS_HASWELL(x) (false)
#define IS_VALLEYVIEW(x) (false)
#define IS_CHERRYVIEW(x) (false)
#define IS_GEMINILAKE(x) (false)
#define IS_JASPERLAKE(x) (false)
#define IS_ELKHARTLAKE(x) (false)
#define I915_SAGV_NOT_CONTROLLED 3

static struct drm_i915_private g_i915;
static inline struct drm_i915_private *to_i915(const struct drm_device *d) { return d ? d->i915 : &g_i915; }
static inline struct drm_i915_private *to_i915_any(const void *p) { (void)p; return &g_i915; }
static inline struct intel_display *to_intel_display_any(const void *p) { (void)p; return &g_i915.display; }
#define to_intel_display(p) to_intel_display_any(p)
static inline struct intel_crtc *to_intel_crtc(struct drm_crtc *c) { return c ? container_of(c, struct intel_crtc, base) : NULL; }
static inline struct intel_crtc_state *to_intel_crtc_state(struct drm_crtc_state *s) { return container_of(s, struct intel_crtc_state, uapi); }
static inline struct intel_encoder *to_intel_encoder(struct drm_encoder *e) { return e ? container_of(e, struct intel_encoder, base) : NULL; }
static inline struct intel_connector *to_intel_connector(struct drm_connector *c) { return c ? container_of(c, struct intel_connector, base) : NULL; }
static inline struct intel_plane *to_intel_plane(struct drm_plane *p) { return container_of(p, struct intel_plane, base); }
static inline struct intel_digital_port *dp_to_dig_port(struct intel_dp *dp) { return container_of(dp, struct intel_digital_port, dp); }
static inline struct intel_digital_port *enc_to_dig_port(struct intel_encoder *e) { return container_of(e, struct intel_digital_port, base); }
static inline struct intel_dp *enc_to_intel_dp(struct intel_encoder *e) { return &enc_to_dig_port(e)->dp; }
static inline struct intel_dp *intel_attached_dp(struct intel_connector *c) { return c->mst_port ? c->mst_port : &enc_to_dig_port(c->encoder)->dp; }
static inline int drm_crtc_index(const struct drm_crtc *c) { return c->index; }

#define for_each_pipe(dev, p) \
	for ((p) = 0; (p) < I915_MAX_PIPES; (p)++) \
		if (g_i915.display.runtime.pipe_mask & BIT(p))

#define for_each_pipe_masked(dev, p, mask) \
	for ((p) = 0; (p) < I915_MAX_PIPES; (p)++) \
		if ((g_i915.display.runtime.pipe_mask & (mask)) & BIT(p))

#define for_each_intel_crtc_in_pipe_mask(drm_ptr, crtc_var, mask) \
	for (int _ci = 0; _ci < (drm_ptr)->num_crtcs && ((crtc_var) = (drm_ptr)->crtcs[_ci], 1); _ci++) \
		if (((mask) & g_i915.display.runtime.pipe_mask) & BIT((crtc_var)->pipe))

#define for_each_new_intel_crtc_in_state(st, crtc_var, cs_var, idx) \
	for ((idx) = 0; (idx) < (st)->num_crtcs && ((crtc_var) = (st)->crtcs[idx], (cs_var) = (st)->new_crtc_states[idx], 1); (idx)++)

#define for_each_oldnew_intel_crtc_in_state(st, crtc_var, old_cs, new_cs, idx) \
	for ((idx) = 0; (idx) < (st)->num_crtcs && ((crtc_var) = (st)->crtcs[idx], (old_cs) = (st)->old_crtc_states[idx], (new_cs) = (st)->new_crtc_states[idx], 1); (idx)++)

#define for_each_oldnew_connector_in_state(base_st, conn_var, old_cs, new_cs, idx) \
	for ((idx) = 0; (idx) < (base_st)->num_connector && ((conn_var) = (base_st)->connectors[idx].ptr, (old_cs) = (base_st)->connectors[idx].old_state, (new_cs) = (base_st)->connectors[idx].new_state, 1); (idx)++)

#define for_each_plane_id_on_crtc(crtc_ptr, pid) \
	for ((pid) = PLANE_PRIMARY; (pid) < I915_MAX_PLANES; (pid)++)

#define for_each_intel_plane_on_crtc(drm_ptr, crtc_ptr, plane_var) \
	for (int _pi = 0; _pi < I915_MAX_PLANES && ((plane_var) = &g_i915.display.planes[(crtc_ptr)->pipe][_pi], 1); _pi++)

struct drm_connector_list_iter { int idx; struct drm_device *dev; };
static inline void drm_connector_list_iter_begin(struct drm_device *d, struct drm_connector_list_iter *it) { it->dev = d; it->idx = 0; }
static inline void drm_connector_list_iter_end(struct drm_connector_list_iter *it) { it->dev = NULL; }
static inline struct intel_connector *next_intel_conn(struct drm_connector_list_iter *it)
{
	return it->idx < it->dev->num_connectors ? it->dev->connectors[it->idx++] : NULL;
}
#define for_each_intel_connector_iter(conn_var, it) \
	while (((conn_var) = next_intel_conn(it)) != NULL)

/* Minimal stubs for leaf helpers called by the pasted functions. */
static inline bool drm_dp_is_uhbr_rate(int link_rate) { return link_rate >= 1000000; }
static inline int drm_dp_bw_channel_coding_efficiency(bool is_uhbr) { return is_uhbr ? 967100 : 800000; }
static inline int intel_dp_bw_fec_overhead(bool fec_enable) { return fec_enable ? 975870 : 1000000; }
static inline bool has_seamless_m_n(const struct intel_connector *c) { (void)c; return false; }
static inline bool intel_crtc_has_type(const struct intel_crtc_state *cs, enum intel_output_type t) { return (cs->output_types & BIT(t)) != 0; }
static inline bool intel_crtc_has_dp_encoder(const struct intel_crtc_state *cs)
{
	return (cs->output_types & (BIT(INTEL_OUTPUT_DP) | BIT(INTEL_OUTPUT_EDP) | BIT(INTEL_OUTPUT_DP_MST))) != 0;
}
static inline bool intel_psr_enabled(struct intel_dp *dp) { return dp->psr_on; }
static inline bool intel_psr_link_ok(struct intel_dp *dp) { return dp->psr_link_ok; }
static inline bool intel_dp_link_params_valid(struct intel_dp *dp, int link_rate, u8 lane_count)
{
	(void)dp;
	return link_rate >= 162000 && (lane_count == 1 || lane_count == 2 || lane_count == 4);
}
static inline void intel_dp_dump_link_status(struct intel_dp *dp, enum drm_dp_phy phy, const u8 st[DP_LINK_STATUS_SIZE])
{
	(void)dp; (void)phy; (void)st;
}
static inline int drm_dp_dpcd_read_phy_link_status(struct drm_dp_aux *aux, enum drm_dp_phy phy, u8 link_status[DP_LINK_STATUS_SIZE])
{
	(void)phy;
	aux->reads++;
	if (aux->read_rc)
		return aux->read_rc;
	memcpy(link_status, aux->link_status, DP_LINK_STATUS_SIZE);
	return 0;
}
static inline struct drm_dp_aux *bsxe_kms_dp_aux(struct drm_connector *c)
{
	return (c && c->connector_type == DRM_MODE_CONNECTOR_DisplayPort) ? &intel_attached_dp(to_intel_connector(c))->aux : NULL;
}
static inline void intel_encoder_link_check_queue_work(struct intel_encoder *e, int delay_ms)
{
	(void)delay_ms;
	e->link_check_queued++;
}
static inline int intel_modeset_commit_pipes(struct drm_i915_private *i915, u8 pipe_mask, struct drm_modeset_acquire_ctx *ctx)
{
	(void)ctx;
	for (int i = 0; i < i915->drm.num_connectors; i++) {
		struct intel_connector *c = i915->drm.connectors[i];
		if (c->base.state && c->base.state->crtc) {
			struct intel_crtc *crtc = to_intel_crtc(c->base.state->crtc);
			if (pipe_mask & BIT(crtc->pipe))
				c->encoder->retrain_commits++;
		}
	}
	return 0;
}
static inline void intel_dp_test_reset(struct intel_dp *dp) { (void)dp; }
static inline bool intel_dp_get_dpcd(struct intel_dp *dp) { return dp->aux.read_rc == 0; }
static inline void intel_dp_check_device_service_irq(struct intel_dp *dp) { (void)dp; }
static inline bool intel_dp_check_link_service_irq(struct intel_dp *dp) { (void)dp; return false; }
static inline void drm_dp_cec_irq(struct drm_dp_aux *aux) { (void)aux; }
static inline void intel_psr_short_pulse(struct intel_dp *dp) { (void)dp; }
static inline bool intel_dp_test_short_pulse(struct intel_dp *dp) { (void)dp; return false; }
static inline bool intel_runtime_pm_suspended(const void *pm) { (void)pm; return g_i915.runtime_pm.suspended; }
static inline bool intel_pps_have_panel_power_or_vdd(struct intel_dp *dp) { (void)dp; return true; }
static inline int intel_dp_read_dprx_caps(struct intel_dp *dp, u8 dpcd[DP_RECEIVER_CAP_SIZE]) { memcpy(dpcd, dp->dpcd, DP_RECEIVER_CAP_SIZE); return 0; }
static inline void intel_dp_invalidate_source_oui(struct intel_dp *dp) { (void)dp; }
static inline bool intel_dp_check_mst_status(struct intel_dp *dp) { (void)dp; return true; }
static inline int intel_dp_max_bpp(struct intel_dp *dp, const struct intel_crtc_state *cs, bool r) { (void)dp; (void)cs; (void)r; return 24; }
static inline int intel_dp_output_bpp(int fmt, int bpp) { (void)fmt; return bpp; }
static inline int intel_dp_link_config_index(struct intel_dp *dp, int rate, int lanes) { (void)dp; (void)rate; (void)lanes; return 0; }
static inline void intel_dp_link_config_get(struct intel_dp *dp, int idx, int *rate, int *lanes) { (void)dp; (void)idx; *rate = 162000; *lanes = 1; }
static inline bool intel_dp_tunnel_bw_alloc_is_enabled(struct intel_dp *dp) { (void)dp; return false; }
static inline int drm_dp_tunnel_available_bw(const void *t) { (void)t; return -1; }
static inline const struct drm_display_mode *intel_panel_highest_mode(struct intel_connector *c, const struct drm_display_mode *m)
{
	(void)c;
	return m;
}
static inline bool intel_dp_supports_fec(struct intel_dp *dp, const struct intel_connector *c, const struct intel_crtc_state *cs)
{
	(void)dp; (void)c;
	return cs->fec_enable;
}
static inline int intel_dp_mode_to_fec_clock(u32 mode_clock) { return DIV_ROUND_UP_ULL((u64)mode_clock * 1000000ULL, 975870ULL); }
static inline const struct drm_display_mode *intel_panel_preferred_fixed_mode(struct intel_connector *c) { (void)c; return NULL; }
static inline bool intel_dp_can_bigjoiner(struct intel_dp *dp) { (void)dp; return true; }
static inline void drm_mode_get_hv_timing(const struct drm_display_mode *m, int *h, int *v)
{
	*h = m->crtc_hdisplay ? m->crtc_hdisplay : m->hdisplay;
	*v = m->crtc_vdisplay ? m->crtc_vdisplay : m->vdisplay;
}
static const struct drm_format_info g_argb8888 = { .cpp = { 4, 0 }, .num_planes = 1, .is_yuv = false };
static inline const struct drm_format_info *drm_format_info(u32 fmt) { (void)fmt; return &g_argb8888; }
static inline u32 intel_plane_pixel_rate(const struct intel_crtc_state *cs, const struct intel_plane_state *ps)
{
	(void)ps;
	return cs->pixel_rate;
}

struct link_config_limits {
	int min_rate, max_rate;
	int min_lane_count, max_lane_count;
	struct { int min_bpp_x16, max_bpp_x16; } link, pipe;
};

static inline bool skl_watermark_ipc_enabled(struct drm_i915_private *i915) { return i915->display.wm.ipc_enabled; }
static inline bool intel_wm_plane_visible(const struct intel_crtc_state *cs, const struct intel_plane_state *ps)
{
	return cs->hw.active && ps->visible;
}
static inline bool intel_format_info_is_yuv_semiplanar(const struct drm_format_info *f, u64 m) { (void)m; return f->is_yuv && f->num_planes > 1; }
static inline bool intel_fb_is_tiled_modifier(u64 m) { return m != 0; }
static inline bool intel_fb_is_ccs_modifier(u64 m) { (void)m; return false; }
static inline bool drm_rotation_90_or_270(unsigned int r) { return (r & (DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270)) != 0; }
static inline int intel_usecs_to_scanlines(const struct drm_display_mode *m, int usecs)
{
	if (!m->crtc_htotal || !m->crtc_clock)
		return 0;
	return DIV_ROUND_UP(usecs * m->crtc_clock, 1000 * m->crtc_htotal);
}
static inline void gen9_dbuf_slices_update(struct drm_i915_private *i915, u8 slices)
{
	assert(i915->display.dbuf_slices_log_n < (int)ARRAY_SIZE(i915->display.dbuf_slices_log));
	i915->display.dbuf_slices_log[i915->display.dbuf_slices_log_n++] = slices;
}

static inline struct intel_crtc_state *intel_atomic_get_new_crtc_state(struct intel_atomic_state *st, struct intel_crtc *c)
{
	for (int i = 0; i < st->num_crtcs; i++)
		if (st->crtcs[i] == c)
			return st->new_crtc_states[i];
	return &c->state_storage;
}
static inline struct intel_crtc_state *intel_atomic_get_old_crtc_state(struct intel_atomic_state *st, struct intel_crtc *c)
{
	for (int i = 0; i < st->num_crtcs; i++)
		if (st->crtcs[i] == c)
			return st->old_crtc_states[i];
	return &c->state_storage;
}
static inline struct intel_crtc_state *intel_atomic_get_crtc_state(struct drm_atomic_state *base, struct intel_crtc *c)
{
	struct intel_atomic_state *st = container_of(base, struct intel_atomic_state, base);
	return intel_atomic_get_new_crtc_state(st, c);
}
static inline struct intel_dbuf_state *intel_atomic_get_new_dbuf_state(struct intel_atomic_state *st) { return &st->new_dbuf; }
static inline const struct intel_dbuf_state *intel_atomic_get_old_dbuf_state(struct intel_atomic_state *st) { return &st->old_dbuf; }
static inline struct intel_dbuf_state *intel_atomic_get_dbuf_state(struct intel_atomic_state *st) { return &st->new_dbuf; }
static inline struct intel_bw_state *intel_atomic_get_bw_state(struct intel_atomic_state *st) { return &st->new_bw; }
static inline struct intel_bw_state *intel_atomic_get_new_bw_state(struct intel_atomic_state *st) { return &st->new_bw; }
static inline const struct intel_bw_state *intel_atomic_get_old_bw_state(struct intel_atomic_state *st) { return &st->old_bw; }
static inline struct intel_cdclk_state *intel_atomic_get_cdclk_state(struct intel_atomic_state *st) { return &st->new_cdclk; }
static inline struct intel_cdclk_state *intel_atomic_get_new_cdclk_state(struct intel_atomic_state *st) { return &st->new_cdclk; }
static inline const struct intel_cdclk_state *intel_atomic_get_old_cdclk_state(struct intel_atomic_state *st) { return &st->old_cdclk; }
static inline struct intel_pmdemand_state *intel_atomic_get_pmdemand_state(struct intel_atomic_state *st) { return &st->new_pmdemand; }
static inline const struct intel_pmdemand_state *intel_atomic_get_old_pmdemand_state(struct intel_atomic_state *st) { return &st->old_pmdemand; }
static inline struct intel_pmdemand_state *intel_atomic_get_new_pmdemand_state(struct intel_atomic_state *st) { return &st->new_pmdemand; }
static inline int intel_atomic_lock_global_state(struct intel_global_state *g) { g->changed = true; return 0; }
static inline int intel_atomic_serialize_global_state(struct intel_global_state *g) { g->changed = true; return 0; }

static inline int hsw_ips_min_cdclk(const struct intel_crtc_state *cs) { (void)cs; return 0; }
static inline int vlv_dsi_min_cdclk(const struct intel_crtc_state *cs) { (void)cs; return 0; }
static inline bool intel_encoder_is_tc(struct intel_encoder *e) { return e->port >= PORT_TC1; }
static inline enum phy intel_encoder_to_phy(struct intel_encoder *e) { return (enum phy)e->port; }
static inline bool intel_crtc_needs_modeset(const struct intel_crtc_state *cs)
{
	return cs->uapi.mode_changed || cs->uapi.active_changed || cs->uapi.connectors_changed;
}
static inline bool intel_crtc_needs_fastset(const struct intel_crtc_state *cs) { (void)cs; return false; }
static inline bool intel_connector_needs_modeset(struct intel_atomic_state *st, struct drm_connector *c)
{
	for (int i = 0; i < st->base.num_connector; i++)
		if (st->base.connectors[i].ptr == c)
			return st->connector_modeset[i];
	return false;
}
static inline bool intel_pmdemand_state_changed(const struct intel_pmdemand_state *a, const struct intel_pmdemand_state *b)
{
	return memcmp(&a->params, &b->params, sizeof(a->params)) != 0;
}
static inline u8 joiner_pipes(struct drm_i915_private *i915)
{
	return i915->display.runtime.joiner_pipes_mask & i915->display.runtime.pipe_mask;
}
static inline u8 bigjoiner_primary_pipes(struct drm_i915_private *i915) { return (joiner_pipes(i915) >> 1) & joiner_pipes(i915); }
static inline u8 ultrajoiner_primary_pipes(struct drm_i915_private *i915) { (void)i915; return 0; }
static inline bool is_bigjoiner(const struct intel_crtc_state *cs) { return hweight8(cs->joiner_pipes) == 2; }
static inline u8 intel_crtc_joiner_secondary_pipes(const struct intel_crtc_state *cs)
{
	return cs->joiner_pipes ? (cs->joiner_pipes & ~BIT(__ffs(cs->joiner_pipes))) : 0;
}
static inline int copy_joiner_crtc_state_modeset(struct intel_atomic_state *st, struct intel_crtc *sec)
{
	struct intel_crtc_state *cs = intel_atomic_get_new_crtc_state(st, sec);
	cs->hw.enable = true;
	cs->hw.active = true;
	return 0;
}

static int skl_compute_wm_params(const struct intel_crtc_state *crtc_state,
				 int width, const struct drm_format_info *format,
				 u64 modifier, unsigned int rotation,
				 u32 plane_pixel_rate, struct skl_wm_params *wp,
				 int color_plane, unsigned int pan_x);
static void skl_compute_plane_wm(const struct intel_crtc_state *crtc_state,
				 struct intel_plane *plane,
				 int level,
				 unsigned int latency,
				 const struct skl_wm_params *wp,
				 const struct skl_wm_level *result_prev,
				 struct skl_wm_level *result);
static int intel_crtc_num_joined_pipes(const struct intel_crtc_state *crtc_state);
static int intel_audio_min_cdclk(const struct intel_crtc_state *crtc_state);
static int intel_vdsc_min_cdclk(const struct intel_crtc_state *crtc_state);
static bool intel_pmdemand_encoder_has_tc_phy(struct intel_display *display, struct intel_encoder *encoder);

// ACTUAL_DP_CODE

// ACTUAL_WM_DBUF_CODE

// ACTUAL_CDCLK_BW_PMDEMAND_CODE

static void init_xe2lpd(void)
{
	memset(&g_i915, 0, sizeof(g_i915));
	g_i915.drm.i915 = &g_i915;
	g_i915.display.drm = &g_i915.drm;
	g_i915.display.ver = 20;
	g_i915.display.info.dbuf.size = 4096;
	g_i915.display.info.dbuf.slice_mask = 0xf;
	g_i915.display.info.has_ipc = true;
	g_i915.display.info.has_mbus_joining = true;
	g_i915.display.runtime.pipe_mask = BIT(PIPE_A) | BIT(PIPE_B) | BIT(PIPE_C);
	g_i915.display.runtime.joiner_pipes_mask = BIT(PIPE_A) | BIT(PIPE_B) | BIT(PIPE_C) | BIT(PIPE_D);
	g_i915.display.runtime.has_sagv = true;
	g_i915.display.runtime.has_dsc = true;
	g_i915.display.params.enable_sagv = 1;
	g_i915.display.cdclk.table = xe2lpd_cdclk_table;
	g_i915.display.cdclk.hw.ref = 38400;
	g_i915.display.cdclk.max_cdclk_freq = 652800;
	g_i915.display.wm.num_levels = 8;
	g_i915.display.wm.ipc_enabled = true;
	const u16 lat[8] = { 4, 8, 12, 16, 24, 32, 48, 64 };
	memcpy(g_i915.display.wm.skl_latency, lat, sizeof(lat));
	g_i915.display.sagv.block_time_us = 10;
	for (int i = 0; i < (int)ARRAY_SIZE(g_i915.display.bw.max); i++) {
		g_i915.display.bw.max[i].num_qgv_points = 3;
		g_i915.display.bw.max[i].num_planes = 6 - i;
		g_i915.display.bw.max[i].deratedbw[0] = 12000;
		g_i915.display.bw.max[i].peakbw[0] = 15000;
		g_i915.display.bw.max[i].deratedbw[1] = 28000;
		g_i915.display.bw.max[i].peakbw[1] = 34000;
		g_i915.display.bw.max[i].deratedbw[2] = 52000;
		g_i915.display.bw.max[i].peakbw[2] = 64000;
	}
	for (int p = 0; p < I915_MAX_PIPES; p++) {
		for (int pl = 0; pl < I915_MAX_PLANES; pl++) {
			g_i915.display.planes[p][pl].base.dev = &g_i915.drm;
			g_i915.display.planes[p][pl].id = (enum plane_id)pl;
			g_i915.display.planes[p][pl].pipe = (enum pipe)p;
		}
	}
}

/* #675: DP link-status check (77 77 01 00 vs lost channel EQ), retrain, short-pulse HPD, and fallback ladder. */
static void test_675_dp_link_retrain_and_fallback(void)
{
	init_xe2lpd();
	struct intel_crtc crtc = { .pipe = PIPE_B };
	crtc.base.dev = &g_i915.drm;
	crtc.base.index = 1;
	crtc.state_storage.uapi.crtc = &crtc.base;
	crtc.state_storage.hw.active = true;
	crtc.state_storage.output_types = BIT(INTEL_OUTPUT_DP);
	crtc.base.state = &crtc.state_storage.uapi;
	g_i915.drm.crtcs[0] = &crtc;
	g_i915.drm.num_crtcs = 1;

	struct intel_digital_port dig = { 0 };
	dig.base.base.dev = &g_i915.drm;
	dig.base.base.name = "DDI TC1";
	dig.base.port = PORT_TC1;
	dig.base.type = INTEL_OUTPUT_DP;

	struct drm_connector_state conn_st = { 0 };
	struct intel_connector conn = { 0 };
	conn.base.dev = &g_i915.drm;
	conn.base.connector_type = DRM_MODE_CONNECTOR_DisplayPort;
	conn.base.status = connector_status_connected;
	conn.base.state = &conn_st;
	conn.encoder = &dig.base;
	conn_st.connector = &conn.base;
	conn_st.best_encoder = &dig.base.base;
	conn_st.crtc = &crtc.base;
	dig.dp.attached_connector = &conn;
	dig.dp.link_trained = true;
	dig.dp.link_rate = 540000;
	dig.dp.lane_count = 4;
	dig.dp.sink_count = 1;
	const int rates[4] = { 162000, 270000, 540000, 810000 };
	memcpy(dig.dp.common_rates, rates, sizeof(rates));
	dig.dp.num_common_rates = 4;
	g_i915.drm.connectors[0] = &conn;
	g_i915.drm.num_connectors = 1;

	/* Surface #675 dark-boot capture: 0x202..0x205 = 77 77 01 00. Linux's channel EQ check sees link_ok = true,
	 * while bsxe_kms_dp_sync_status returns st[3] = 0x00 so bsxe_kms_sync_fn spots the unsynchronized sink. */
	const u8 unsynced_77[6] = { 0x77, 0x77, 0x01, 0x00, 0x00, 0x00 };
	memcpy(dig.dp.aux.link_status, unsynced_77, sizeof(unsynced_77));
	assert(drm_dp_channel_eq_ok(dig.dp.aux.link_status, 4));
	assert(!intel_dp_needs_link_retrain(&dig.dp));
	u8 st[4] = { 0 };
	bool link_ok = false;
	assert(bsxe_kms_dp_sync_status(&conn.base, st, &link_ok) == 0);
	assert(link_ok && st[0] == 0x77 && st[1] == 0x77 && st[2] == 0x01 && (st[3] & DP_RECEIVE_PORT_0_STATUS) == 0);

	/* Once retrained to 77 77 01 05, receive-port 0 reports in sync. */
	dig.dp.aux.link_status[3] = 0x05;
	assert(bsxe_kms_dp_sync_status(&conn.base, st, &link_ok) == 0);
	assert(link_ok && (st[3] & DP_RECEIVE_PORT_0_STATUS) != 0);

	/* Lost channel EQ (77 17 81 00): bsxe_kms_dp_check_link and intel_dp_hpd_pulse(short) both queue retrain,
	 * and intel_dp_retrain_link commits the active pipe. */
	const u8 lost_eq[6] = { 0x77, 0x17, 0x81, 0x00, 0x00, 0x00 };
	memcpy(dig.dp.aux.link_status, lost_eq, sizeof(lost_eq));
	assert(bsxe_kms_dp_sync_status(&conn.base, st, &link_ok) == 0 && !link_ok);
	bsxe_kms_dp_check_link(&conn.base);
	assert(dig.base.link_check_queued == 1);
	assert(intel_dp_hpd_pulse(&dig, false) == IRQ_HANDLED);
	assert(dig.base.link_check_queued == 2);
	struct drm_modeset_acquire_ctx ctx = { 0 };
	assert(intel_dp_retrain_link(&dig.base, &ctx) == 0);
	assert(dig.base.retrain_commits == 1);

	/* SST fallback ladder: steps rate down first (810000 -> 540000 -> 270000 -> 162000 at x4), then halves lanes
	 * back at max rate (810000 x2 -> ... -> 162000 x1 -> -1). */
	crtc.state_storage.port_clock = 810000;
	crtc.state_storage.lane_count = 4;
	assert(intel_dp_get_link_train_fallback_values(&dig.dp, &crtc.state_storage) == 0);
	assert(dig.dp.link.max_rate == 540000 && dig.dp.link.max_lane_count == 4);
	crtc.state_storage.port_clock = 162000;
	crtc.state_storage.lane_count = 4;
	assert(intel_dp_get_link_train_fallback_values(&dig.dp, &crtc.state_storage) == 0);
	assert(dig.dp.link.max_rate == 810000 && dig.dp.link.max_lane_count == 2);
	crtc.state_storage.port_clock = 162000;
	crtc.state_storage.lane_count = 1;
	assert(intel_dp_get_link_train_fallback_values(&dig.dp, &crtc.state_storage) == -1);
}

/* #626: lid open (panel 2880x1920@120 on pipe A + two 5K externals on pipes B & C) and lid closed (joined 5K120 on
 * pipes A+B + 5K60 on pipe C, plus B+C shared S3|S4), plus MST time-slot admission. */
static void test_626_multipipe_xe2lpd_modes(void)
{
	init_xe2lpd();
	struct intel_crtc crtcs[3] = { { .pipe = PIPE_A }, { .pipe = PIPE_B }, { .pipe = PIPE_C } };
	struct intel_encoder encs[3] = {
		{ .port = PORT_A, .type = INTEL_OUTPUT_EDP },
		{ .port = PORT_TC1, .type = INTEL_OUTPUT_DP },
		{ .port = PORT_TC2, .type = INTEL_OUTPUT_DP },
	};
	struct drm_connector_state old_cs[3] = { 0 }, new_cs[3] = { 0 };
	struct intel_connector conns[3] = { 0 };
	struct intel_crtc_state old_pipe[3] = { 0 }, new_pipe[3] = { 0 };
	struct intel_atomic_state st = { 0 };
	st.base.dev = &g_i915.drm;
	st.base.allow_modeset = true;
	st.old_dbuf.base.state = &st;
	st.new_dbuf.base.state = &st;
	st.new_bw.base.state = &st;
	st.new_cdclk.base.state = &st;
	st.new_pmdemand.base.state = &st;

	for (int i = 0; i < 3; i++) {
		crtcs[i].base.dev = &g_i915.drm;
		crtcs[i].base.index = i;
		g_i915.drm.crtcs[i] = &crtcs[i];
		encs[i].base.dev = &g_i915.drm;
		conns[i].base.dev = &g_i915.drm;
		conns[i].encoder = &encs[i];
		old_cs[i].connector = &conns[i].base;
		new_cs[i].connector = &conns[i].base;
		new_cs[i].best_encoder = &encs[i].base;
		new_cs[i].crtc = &crtcs[i].base;
		old_pipe[i].uapi.crtc = &crtcs[i].base;
		new_pipe[i].uapi.crtc = &crtcs[i].base;
		new_pipe[i].uapi.enable = true;
		new_pipe[i].uapi.active = true;
		new_pipe[i].uapi.mode_changed = true;
		new_pipe[i].hw.enable = true;
		new_pipe[i].hw.active = true;
		st.crtcs[i] = &crtcs[i];
		st.old_crtc_states[i] = &old_pipe[i];
		st.new_crtc_states[i] = &new_pipe[i];
		st.base.connectors[i].ptr = &conns[i].base;
		st.base.connectors[i].old_state = &old_cs[i];
		st.base.connectors[i].new_state = &new_cs[i];
		st.connector_modeset[i] = true;
	}
	g_i915.drm.num_crtcs = 3;
	st.num_crtcs = 3;
	st.base.num_connector = 3;

	/* Lid open: Pipe A = 2880x1920@120 (706320 kHz, HBR3 810000), Pipes B & C = 5120x2880@60 (925704 kHz, 810000). */
	const int clocks[3] = { 706320, 925704, 925704 };
	const int widths[3] = { 2880, 5120, 5120 };
	const int heights[3] = { 1920, 2880, 2880 };
	for (int i = 0; i < 3; i++) {
		new_pipe[i].hw.pipe_mode.crtc_clock = clocks[i];
		new_pipe[i].hw.pipe_mode.crtc_hdisplay = widths[i];
		new_pipe[i].hw.pipe_mode.crtc_vdisplay = heights[i];
		new_pipe[i].hw.adjusted_mode = new_pipe[i].hw.pipe_mode;
		new_pipe[i].pixel_rate = clocks[i];
		new_pipe[i].port_clock = 810000;
		new_pipe[i].lane_count = 4;
		new_pipe[i].output_types = i == 0 ? BIT(INTEL_OUTPUT_EDP) : BIT(INTEL_OUTPUT_DP);
		intel_ddi_compute_min_voltage_level(&new_pipe[i]);
		assert(new_pipe[i].min_voltage_level == 1);
	}

	st.old_dbuf.active_pipes = BIT(PIPE_A);
	st.old_dbuf.joined_mbus = adlp_check_mbus_joined(st.old_dbuf.active_pipes);
	assert(st.old_dbuf.joined_mbus);
	st.old_dbuf.slices[PIPE_A] = adlp_compute_dbuf_slices(PIPE_A, BIT(PIPE_A), st.old_dbuf.joined_mbus);
	st.old_dbuf.enabled_slices = intel_dbuf_enabled_slices(&st.old_dbuf);
	assert(st.old_dbuf.enabled_slices == 0xf);
	assert(adlp_compute_dbuf_slices(PIPE_A, BIT(PIPE_A), false) == 0x3);

	st.new_dbuf.active_pipes = 0x7;
	st.new_dbuf.joined_mbus = adlp_check_mbus_joined(0x7);
	assert(!st.new_dbuf.joined_mbus);
	for (int i = 0; i < 3; i++) {
		st.new_dbuf.slices[i] = adlp_compute_dbuf_slices((enum pipe)i, 0x7, false);
		st.new_dbuf.weight[i] = intel_crtc_ddb_weight(&new_pipe[i]);
	}
	assert(st.new_dbuf.slices[PIPE_A] == 0x3 && st.new_dbuf.slices[PIPE_B] == 0xc && st.new_dbuf.slices[PIPE_C] == 0xc);
	st.new_dbuf.enabled_slices = intel_dbuf_enabled_slices(&st.new_dbuf);
	assert(st.new_dbuf.enabled_slices == 0xf);
	st.new_dbuf.base.changed = true;
	for (int i = 0; i < 3; i++)
		assert(skl_crtc_allocate_ddb(&st, &crtcs[i]) == 0);
	assert(st.new_dbuf.ddb[PIPE_A].start == 0 && st.new_dbuf.ddb[PIPE_A].end == 2048);
	assert(mbus_ddb_offset(&g_i915, st.new_dbuf.slices[PIPE_A]) == 0);
	assert(st.new_dbuf.ddb[PIPE_B].start == 0 && st.new_dbuf.ddb[PIPE_B].end == 1024);
	assert(mbus_ddb_offset(&g_i915, st.new_dbuf.slices[PIPE_B]) == 2048);
	assert(st.new_dbuf.ddb[PIPE_C].start == 1024 && st.new_dbuf.ddb[PIPE_C].end == 2048);
	assert(mbus_ddb_offset(&g_i915, st.new_dbuf.slices[PIPE_C]) == 2048);

	/* Disjoint slice update sequence (e.g. Pipe A S1|S2 = 0x3 -> Pipes B+C lid-closed S3|S4 = 0xc):
	 * pre_plane_update enables the union 0xf before planes move, post_plane_update drops to 0xc (or 0xd with S1). */
	g_i915.display.dbuf_slices_log_n = 0;
	struct intel_atomic_state disjoint = st;
	disjoint.old_dbuf.enabled_slices = 0x3;
	disjoint.new_dbuf.enabled_slices = 0xd;
	disjoint.new_dbuf.base.changed = true;
	intel_dbuf_pre_plane_update(&disjoint);
	intel_dbuf_post_plane_update(&disjoint);
	assert(g_i915.display.dbuf_slices_log_n == 2);
	assert(g_i915.display.dbuf_slices_log[0] == 0xf && g_i915.display.dbuf_slices_log[1] == 0xd);

	/* CDCLK + voltage + PMDemand for 5K60 + 5K60 (480000 kHz) and XDR 5K69 + 5K60 (1065780 kHz -> 556800 kHz). */
	int min_cdclk = 0;
	for (int i = 0; i < 3; i++)
		min_cdclk = max(min_cdclk, intel_crtc_compute_min_cdclk(&new_pipe[i]));
	int cdclk_60 = bxt_calc_cdclk(&g_i915.display, min_cdclk);
	assert(cdclk_60 == 480000);
	u8 vlevel_60 = max(rplu_calc_voltage_level(cdclk_60), new_pipe[1].min_voltage_level);
	assert(vlevel_60 == 1);

	new_pipe[1].pixel_rate = 1065780;
	int cdclk_69 = bxt_calc_cdclk(&g_i915.display, intel_crtc_compute_min_cdclk(&new_pipe[1]));
	assert(cdclk_69 == 556800 && rplu_calc_voltage_level(cdclk_69) == 2);
	new_pipe[1].pixel_rate = 925704;

	st.new_cdclk.actual.cdclk = cdclk_60;
	st.new_cdclk.actual.voltage_level = vlevel_60;
	assert(mtl_find_qgv_points(&g_i915, 22000, 3, &st.new_bw) == 0);
	assert(st.new_bw.qgv_point_peakbw == 340);
	assert(intel_pmdemand_atomic_check(&st) == 0);
	assert(st.new_pmdemand.params.active_pipes == 3);
	assert(st.new_pmdemand.params.active_dbufs == 3);
	assert(st.new_pmdemand.params.active_phys == 1); /* Port A combo PHY only; TC1 and TC2 are Type-C PHYs */
	assert(st.new_pmdemand.params.plls == 2);
	assert(st.new_pmdemand.params.ddiclk_max == 810);
	assert(st.new_pmdemand.params.cdclk_freq_mhz == 480);
	assert(st.new_pmdemand.params.voltage_index == 1);
	assert(st.new_pmdemand.params.scalers == 7);
	u32 reg1 = 0, reg2 = 0;
	intel_pmdemand_update_params(&g_i915.display, &st.new_pmdemand, &st.old_pmdemand, &reg1, &reg2, true);
	assert(REG_FIELD_GET(XELPDP_PMDEMAND_PIPES_MASK, reg1) == 3);
	assert(REG_FIELD_GET(XELPDP_PMDEMAND_DBUFS_MASK, reg1) == 3);
	assert(REG_FIELD_GET(XELPDP_PMDEMAND_DDICLK_FREQ_MASK, reg2) == 810);

	/* Lid closed: joined 5K120 on pipes A+B (DSC 8 slices, half-pipe 929315 kHz) + 5K60 on pipe C. */
	memset(&old_pipe, 0, sizeof(old_pipe));
	memset(&new_pipe, 0, sizeof(new_pipe));
	for (int i = 0; i < 3; i++) {
		old_pipe[i].uapi.crtc = &crtcs[i].base;
		new_pipe[i].uapi.crtc = &crtcs[i].base;
	}
	new_pipe[0].uapi.enable = true;
	new_pipe[0].uapi.active = true;
	new_pipe[0].uapi.mode_changed = true;
	new_pipe[0].hw.enable = true;
	new_pipe[0].hw.active = true;
	new_pipe[0].joiner_pipes = BIT(PIPE_A) | BIT(PIPE_B);
	new_pipe[0].dsc.compression_enable = true;
	new_pipe[0].dsc.slice_count = 8;
	new_pipe[0].dsc.num_streams = 2;
	new_pipe[0].dsc.compressed_bpp_x16 = fxp_q4_from_int(15);
	new_pipe[0].hw.adjusted_mode.clock = 1858630;
	new_pipe[0].hw.adjusted_mode.crtc_clock = 1858630;
	new_pipe[0].pixel_rate = 1858630;
	new_pipe[0].port_clock = 810000;
	new_pipe[0].output_types = BIT(INTEL_OUTPUT_DP);
	assert(intel_atomic_check_joiner(&st, &crtcs[0]) == 0);
	assert(new_pipe[1].joiner_pipes == (BIT(PIPE_A) | BIT(PIPE_B)) && new_pipe[1].hw.active);
	int vdsc_cdclk = intel_vdsc_min_cdclk(&new_pipe[0]);
	assert(vdsc_cdclk > 464000 && bxt_calc_cdclk(&g_i915.display, vdsc_cdclk) == 480000);

	/* Lid closed on Pipes B+C only (active_pipes = 0x6): share S3|S4 (2048 blocks) weighted by hdisplay (2560:5120 = 1:2). */
	struct intel_atomic_state bc = st;
	bc.new_dbuf.active_pipes = BIT(PIPE_B) | BIT(PIPE_C);
	bc.new_dbuf.joined_mbus = adlp_check_mbus_joined(bc.new_dbuf.active_pipes);
	assert(!bc.new_dbuf.joined_mbus);
	bc.new_crtc_states[0]->hw.active = false;
	bc.new_crtc_states[1]->hw.active = true;
	bc.new_crtc_states[1]->hw.pipe_mode.crtc_hdisplay = 2560;
	bc.new_crtc_states[1]->hw.pipe_mode.crtc_vdisplay = 1440;
	bc.new_crtc_states[2]->hw.active = true;
	bc.new_crtc_states[2]->hw.pipe_mode.crtc_hdisplay = 5120;
	bc.new_crtc_states[2]->hw.pipe_mode.crtc_vdisplay = 2880;
	for (int i = 0; i < 3; i++) {
		bc.new_dbuf.slices[i] = adlp_compute_dbuf_slices((enum pipe)i, bc.new_dbuf.active_pipes, false);
		bc.new_dbuf.weight[i] = intel_crtc_ddb_weight(bc.new_crtc_states[i]);
	}
	assert(bc.new_dbuf.slices[PIPE_B] == 0xc && bc.new_dbuf.slices[PIPE_C] == 0xc);
	for (int i = 0; i < 3; i++)
		assert(skl_crtc_allocate_ddb(&bc, &crtcs[i]) == 0);
	assert(skl_ddb_entry_size(&bc.new_dbuf.ddb[PIPE_B]) == 682);
	assert(skl_ddb_entry_size(&bc.new_dbuf.ddb[PIPE_C]) == 1366);
	assert(bc.new_dbuf.ddb[PIPE_B].end == bc.new_dbuf.ddb[PIPE_C].start && bc.new_dbuf.ddb[PIPE_C].end == 2048);

	/* MST dock on HBR3 x4 (drm_dp_get_vc_payload_bw + intel_dp_mst_calc_pbn):
	 * - Two 4K60 streams need 2*32 = 64 > 63 slots at 24 bpp, step down to 18 bpp (2*24 = 48 <= 63), or use DSC.
	 * - Two 5K60 streams exceed 63 slots even at 18 bpp uncompressed (2*42 = 84 > 63), and fit with 10-bpp DSC. */
	fixed20_12 pbn_div = drm_dp_get_vc_payload_bw(810000, 4);
	int slots_4k60_24 = DIV_ROUND_UP(dfixed_const(intel_dp_mst_calc_pbn(533250, fxp_q4_from_int(24), 1006090)), pbn_div.full);
	int slots_4k60_18 = DIV_ROUND_UP(dfixed_const(intel_dp_mst_calc_pbn(533250, fxp_q4_from_int(18), 1006090)), pbn_div.full);
	int slots_5k60_18 = DIV_ROUND_UP(dfixed_const(intel_dp_mst_calc_pbn(925704, fxp_q4_from_int(18), 1006090)), pbn_div.full);
	int slots_5k60_dsc10 = DIV_ROUND_UP(dfixed_const(intel_dp_mst_calc_pbn(925704, fxp_q4_from_int(10), 1037000)), pbn_div.full);
	assert(2 * slots_4k60_24 > 63 && 2 * slots_4k60_18 <= 63);
	assert(2 * slots_5k60_18 > 63 && 2 * slots_5k60_dsc10 <= 63);
}

/* Verifier probes for Findings 6-10: link-rate admission, fused-off pipe D, DDI/audio floors, cursor vblank check,
 * transition/copy-WA watermarks and plane DDB, power-well PG2 exclusion, 0-pipe S1 retention, and no-SAGV QGV mask. */
static void test_verifier_probes_6_to_10(void)
{
	init_xe2lpd();

	/* Finding 6a: 5K60 (925704 kHz) at RBR x4 (162000 kHz, 4 lanes) is rejected by intel_dp_compute_link_config_wide. */
	struct intel_digital_port dig = { 0 };
	dig.base.base.dev = &g_i915.drm;
	dig.base.port = PORT_TC1;
	dig.base.type = INTEL_OUTPUT_DP;
	struct intel_connector conn = { .encoder = &dig.base };
	conn.base.dev = &g_i915.drm;
	conn.base.connector_type = DRM_MODE_CONNECTOR_DisplayPort;
	dig.dp.attached_connector = &conn;
	dig.dp.common_rates[0] = 162000;
	dig.dp.num_common_rates = 1;
	struct intel_crtc crtc_a = { .pipe = PIPE_A }, crtc_b = { .pipe = PIPE_B }, crtc_c = { .pipe = PIPE_C };
	struct intel_crtc *all_crtcs[3] = { &crtc_a, &crtc_b, &crtc_c };
	for (int i = 0; i < 3; i++) {
		all_crtcs[i]->base.dev = &g_i915.drm;
		all_crtcs[i]->base.index = i;
		all_crtcs[i]->base.cursor = &g_i915.display.planes[i][PLANE_CURSOR].base;
		all_crtcs[i]->state_storage.uapi.crtc = &all_crtcs[i]->base;
		g_i915.drm.crtcs[i] = all_crtcs[i];
	}
	g_i915.drm.num_crtcs = 3;

	struct intel_crtc_state dp_cs = { 0 };
	dp_cs.uapi.crtc = &crtc_a.base;
	dp_cs.hw.adjusted_mode.crtc_clock = 925704;
	dp_cs.output_types = BIT(INTEL_OUTPUT_DP);
	struct drm_connector_state lim_cs = { .connector = &conn.base };
	struct link_config_limits lim = {
		.min_rate = 162000, .max_rate = 162000,
		.min_lane_count = 1, .max_lane_count = 4,
		.link = { fxp_q4_from_int(18), fxp_q4_from_int(24) },
	};
	assert(intel_dp_compute_link_config_wide(&dig.dp, &dp_cs, &lim_cs, &lim) == -EINVAL);

	/* Finding 6b: inverted primary/secondary (crtc_b claiming A+B), busy secondary (crtc_b already uapi.enable),
	 * and fused-off pipe D (C+D with pipe_mask 0x7) are all rejected by intel_atomic_check_joiner. */
	struct intel_atomic_state jst = { 0 };
	jst.base.dev = &g_i915.drm;
	jst.num_crtcs = 3;
	for (int i = 0; i < 3; i++) {
		jst.crtcs[i] = all_crtcs[i];
		jst.new_crtc_states[i] = &all_crtcs[i]->state_storage;
	}
	crtc_b.state_storage.joiner_pipes = BIT(PIPE_A) | BIT(PIPE_B);
	assert(intel_atomic_check_joiner(&jst, &crtc_b) == -EINVAL);
	crtc_b.state_storage.joiner_pipes = 0;
	crtc_b.state_storage.uapi.enable = true;
	crtc_a.state_storage.joiner_pipes = BIT(PIPE_A) | BIT(PIPE_B);
	assert(intel_atomic_check_joiner(&jst, &crtc_a) == -EINVAL);
	crtc_a.state_storage.joiner_pipes = 0;
	crtc_b.state_storage.uapi.enable = false;
	crtc_c.state_storage.joiner_pipes = BIT(PIPE_C) | BIT(PIPE_D);
	assert(intel_atomic_check_joiner(&jst, &crtc_c) == -EINVAL);

	/* Finding 7: two 1080p60 pipes (148500 kHz) at 810000 kHz port clock with DP audio raise voltage >= 1 and
	 * min_cdclk >= 192000 kHz (instead of 172800 kHz). */
	struct intel_crtc_state p1080 = { 0 };
	p1080.uapi.crtc = &crtc_a.base;
	p1080.hw.enable = true;
	p1080.hw.active = true;
	p1080.pixel_rate = 148500;
	p1080.port_clock = 810000;
	p1080.lane_count = 4;
	p1080.has_audio = true;
	p1080.output_types = BIT(INTEL_OUTPUT_DP);
	intel_ddi_compute_min_voltage_level(&p1080);
	int min_cdclk_1080 = intel_crtc_compute_min_cdclk(&p1080);
	assert(p1080.min_voltage_level == 1);
	assert(min_cdclk_1080 >= 192000 && bxt_calc_cdclk(&g_i915.display, min_cdclk_1080) == 192000);

	/* Finding 8 & 9: cursor WM0 lines participate in skl_max_wm0_lines / skl_wm_check_vblank; transition WMs,
	 * hidden-cursor DDB reservation vs visible WM, and skl_need_wm_copy_wa run in skl_crtc_allocate_plane_ddb. */
	static const struct drm_format_info xrgb8888 = { .cpp = { 4, 0 }, .num_planes = 1, .is_yuv = false };
	struct intel_crtc_state wm_cs = { 0 };
	wm_cs.uapi.crtc = &crtc_a.base;
	wm_cs.hw.enable = true;
	wm_cs.hw.active = true;
	wm_cs.pixel_rate = 925704;
	wm_cs.framestart_delay = 1;
	wm_cs.hw.pipe_mode.crtc_clock = 925704;
	wm_cs.hw.pipe_mode.crtc_hdisplay = 5120;
	wm_cs.hw.pipe_mode.crtc_htotal = 5200;
	wm_cs.hw.adjusted_mode = wm_cs.hw.pipe_mode;
	wm_cs.hw.adjusted_mode.crtc_vdisplay = 2880;
	wm_cs.hw.adjusted_mode.crtc_vblank_start = 2880;
	wm_cs.hw.adjusted_mode.crtc_vtotal = 2892; /* 12 vblank lines: framestart(1) + cursor wm0(10) fits WM0, disables WM1+ */

	struct skl_wm_params wp_pri = { 0 }, wp_cur = { 0 };
	assert(skl_compute_wm_params(&wm_cs, 5120, &xrgb8888, I915_FORMAT_MOD_4_TILED,
				     DRM_MODE_ROTATE_0, 925704, &wp_pri, 0, 0) == 0);
	assert(skl_compute_wm_params(&wm_cs, 256, &xrgb8888, 0,
				     DRM_MODE_ROTATE_0, 925704, &wp_cur, 0, 0) == 0);
	struct skl_plane_wm *pri_wm = &wm_cs.wm.skl.optimal.planes[PLANE_PRIMARY];
	struct skl_plane_wm *cur_wm = &wm_cs.wm.skl.optimal.planes[PLANE_CURSOR];
	skl_compute_wm_levels(&wm_cs, &g_i915.display.planes[PIPE_A][PLANE_PRIMARY], &wp_pri, pri_wm->wm);
	skl_compute_transition_wm(&g_i915, &pri_wm->trans_wm, &pri_wm->wm[0], &wp_pri);
	tgl_compute_sagv_wm(&wm_cs, &g_i915.display.planes[PIPE_A][PLANE_PRIMARY], &wp_pri, pri_wm);
	skl_compute_transition_wm(&g_i915, &pri_wm->sagv.trans_wm, &pri_wm->sagv.wm0, &wp_pri);
	assert(pri_wm->trans_wm.enable && pri_wm->sagv.trans_wm.enable);

	skl_compute_wm_levels(&wm_cs, &g_i915.display.planes[PIPE_A][PLANE_CURSOR], &wp_cur, cur_wm->wm);
	assert(cur_wm->wm[0].lines > pri_wm->wm[0].lines);
	assert(skl_max_wm0_lines(&wm_cs) == cur_wm->wm[0].lines);
	assert(skl_wm_check_vblank(&wm_cs) == 0);
	assert(wm_cs.wm_level_disabled && !pri_wm->wm[1].enable);

	/* Shorten vtotal by 2 more lines so even WM0 exceeds vblank -> skl_wm_check_vblank rejects with -EINVAL. */
	wm_cs.hw.adjusted_mode.crtc_vtotal = 2888;
	assert(skl_wm_check_vblank(&wm_cs) == -EINVAL);

	/* Finding 9 plane DDB + WM copy WA: allocate on a compact 256-block pipe slice so higher WM levels exceed DDB
	 * and skl_need_wm_copy_wa copies the highest enabled level's blocks/lines into disabled higher levels; cursor
	 * still gets skl_cursor_allocation (32 blocks on 1 active pipe) even when hidden (cur_wm zeroed). */
	wm_cs.hw.adjusted_mode.crtc_vtotal = 2960;
	memset(cur_wm, 0, sizeof(*cur_wm)); /* cursor invisible: active WM disabled, DDB still reserved */
	skl_compute_wm_levels(&wm_cs, &g_i915.display.planes[PIPE_A][PLANE_PRIMARY], &wp_pri, pri_wm->wm);
	skl_compute_transition_wm(&g_i915, &pri_wm->trans_wm, &pri_wm->wm[0], &wp_pri);
	wm_cs.rel_data_rate[PLANE_PRIMARY] = (u64)5120 * 2880 * 4;
	struct intel_atomic_state ddb_st = { 0 };
	ddb_st.base.dev = &g_i915.drm;
	ddb_st.num_crtcs = 1;
	ddb_st.crtcs[0] = &crtc_a;
	ddb_st.new_crtc_states[0] = &wm_cs;
	ddb_st.new_dbuf.active_pipes = BIT(PIPE_A);
	u16 pri_min = pri_wm->wm[0].min_ddb_alloc;
	u16 cur_res = (u16)skl_cursor_allocation(&wm_cs, 1);
	assert(cur_res > 32 && pri_wm->wm[7].min_ddb_alloc > pri_min);
	ddb_st.new_dbuf.ddb[PIPE_A] = (struct skl_ddb_entry){ .start = 0, .end = (u16)(pri_min + cur_res) };
	assert(skl_crtc_allocate_plane_ddb(&ddb_st, &crtc_a) == 0);
	assert(skl_ddb_entry_size(&wm_cs.wm.skl.plane_ddb[PLANE_CURSOR]) == cur_res);
	assert(skl_ddb_entry_size(&wm_cs.wm.skl.plane_ddb[PLANE_PRIMARY]) == pri_min);
	int first_disabled = -1;
	for (int l = 1; l < 8; l++) {
		if (!pri_wm->wm[l].enable) {
			first_disabled = l;
			break;
		}
	}
	assert(first_disabled > 0);
	assert(pri_wm->wm[first_disabled].blocks == pri_wm->wm[first_disabled - 1].blocks);
	assert(pri_wm->wm[first_disabled].lines == pri_wm->wm[first_disabled - 1].lines);

	/* Finding 10: (a) xelpdp_pwdoms_pw_2 excludes PIPE_A and PORT_DDI_LANES_B; (b) intel_dbuf_enabled_slices keeps
	 * BIT(DBUF_S1) at 0 active pipes; (c) mtl_find_qgv_points writes U16_MAX (0xffff) when SAGV is rejected. */
	for (int i = 0; i < xelpdp_pwdoms_pw_2.count; i++) {
		enum intel_display_power_domain dom = xelpdp_pwdoms_pw_2.list[i];
		assert(dom != POWER_DOMAIN_PIPE_A && dom != POWER_DOMAIN_PORT_DDI_LANES_B);
	}
	struct intel_atomic_state zero_st = { 0 };
	zero_st.base.dev = &g_i915.drm;
	zero_st.new_dbuf.base.state = &zero_st;
	assert(intel_dbuf_enabled_slices(&zero_st.new_dbuf) == BIT(DBUF_S1));

	struct intel_bw_state no_sagv_bw = { .pipe_sagv_reject = BIT(PIPE_A) };
	assert(!intel_can_enable_sagv(&g_i915, &no_sagv_bw));
	assert(mtl_find_qgv_points(&g_i915, 10000, 1, &no_sagv_bw) == 0);
	assert(no_sagv_bw.qgv_point_peakbw == U16_MAX);
}

int main(void)
{
	test_675_dp_link_retrain_and_fallback();
	test_626_multipipe_xe2lpd_modes();
	test_verifier_probes_6_to_10();
	printf("xe2 multipipe + dp link PASS\n");
	return 0;
}
