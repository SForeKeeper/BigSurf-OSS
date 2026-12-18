// #127 X4: the order of the DPRX training-pattern clear (DPCD 0x102 = 0) against the source's idle pattern at the
// end of link training, with Linux's own intel_dp_link_train_all_phys, intel_dp_128b132b_link_train and
// intel_dp_stop_link_train (predict_lt.py pastes them with the fork edits). Mainline (refs/linux
// intel_dp_link_training.c:2023-2024, :2263) clears 0x102 before set_idle_link_train and stop no longer writes it.
// The doubles log every AUX write, per-phy training and DP_TP_CTL pattern change in one sequence.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;

// ACTUAL_DP

struct drm_dp_aux { int unused; };
struct intel_crtc_state { int port_clock, lane_count; bool uhbr; };
struct intel_dp {
	bool link_trained;
	struct drm_dp_aux aux;
	void (*set_idle_link_train)(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state);
};
struct intel_encoder { int hpd_pin; };
struct intel_digital_port { struct intel_encoder base; struct intel_dp dp; };
#define dp_to_dig_port(p) ((struct intel_digital_port *)((char *)(p) - offsetof(struct intel_digital_port, dp)))
static void intel_hpd_unblock(struct intel_encoder *encoder) { }	// E-DISP-HPDBLOCK-LT's unblock (HpdBlock.c tests it)

#define lt_dbg(_intel_dp, _dp_phy, ...) do { (void)(_intel_dp); } while (0)
#define lt_err(_intel_dp, _dp_phy, ...) do { (void)(_intel_dp); } while (0)
#define wait_for(COND, MS) ({ int __r = -110; for (int __i = 0; __i < 3; __i++) if (COND) { __r = 0; break; } __r; })

// ---- doubles: one ordered log
enum ev_kind { EV_TRAIN, EV_DPCD, EV_SRC_TP, EV_SRC_IDLE };
static struct { enum ev_kind kind; int a, b; } g_log[64];
static int g_n;
static int g_fail_phy = -1;	// the phy whose training fails, -1 none
static bool g_lane_ok = true;	// 128b/132b lane EQ and CDS

static void log_ev(enum ev_kind k, int a, int b)
{
	if (g_n < (int)(sizeof(g_log) / sizeof(g_log[0])))
		g_log[g_n++] = (typeof(g_log[0])){ k, a, b };
}

static ssize_t drm_dp_dpcd_write(struct drm_dp_aux *aux, unsigned int offset, void *buffer, size_t size)
{
	log_ev(EV_DPCD, (int)offset, ((u8 *)buffer)[0]);
	return (ssize_t)size;
}

static bool intel_dp_link_train_phy(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state,
				    enum drm_dp_phy dp_phy)
{
	log_ev(EV_TRAIN, dp_phy, 0);
	return (int)dp_phy != g_fail_phy;
}

static void intel_dp_program_link_training_pattern(struct intel_dp *intel_dp,
						   const struct intel_crtc_state *crtc_state,
						   enum drm_dp_phy dp_phy, u8 dp_train_pat)
{
	log_ev(EV_SRC_TP, dp_phy, dp_train_pat);
}

static void set_idle(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state)
{
	log_ev(EV_SRC_IDLE, 0, 0);
}

static bool intel_dp_is_uhbr(const struct intel_crtc_state *crtc_state) { return crtc_state->uhbr; }
static int intel_dp_128b132b_intra_hop(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state)
{
	return 0;
}
static bool intel_dp_128b132b_lane_eq(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state)
{
	return g_lane_ok;
}
static bool intel_dp_128b132b_lane_cds(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state,
				       int lttpr_count)
{
	return g_lane_ok;
}

// ACTUAL_CODE

// ---- checks
static int g_failures;

static void check(bool ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		g_failures++;
	}
}

static int find(enum ev_kind k, int a, int from)
{
	for (int i = from; i < g_n; i++)
		if (g_log[i].kind == k && (a < 0 || g_log[i].a == a))
			return i;
	return -1;
}

static int count_dprx_clears(void)
{
	int n = 0;

	for (int i = 0; i < g_n; i++)
		n += g_log[i].kind == EV_DPCD && g_log[i].a == DP_TRAINING_PATTERN_SET;
	return n;
}

static void reset(int fail_phy, bool lane_ok)
{
	g_n = 0;
	g_fail_phy = fail_phy;
	g_lane_ok = lane_ok;
}

// 8b/10b with lttpr_count LTTPRs: the DPRX's 0x102 = 0 is written once, after the DPRX phy's training and before the
// source's idle pattern; stop_link_train writes no DPCD.
static void case_8b10b(const char *name, int lttprs, int fail_phy)
{
	struct intel_crtc_state cs = { .port_clock = 810000, .lane_count = 4 };
	struct intel_digital_port port = { .dp = { .set_idle_link_train = set_idle } };
	struct intel_dp *dpp = &port.dp;
	char what[160];
	int clear, idle, stop_from;

	reset(fail_phy, true);
	(void)intel_dp_link_train_all_phys(dpp, &cs, lttprs);
	stop_from = g_n;
	intel_dp_stop_link_train(dpp, &cs);

	clear = find(EV_DPCD, DP_TRAINING_PATTERN_SET, 0);
	idle = find(EV_SRC_IDLE, -1, 0);
	snprintf(what, sizeof(what), "%s: one DPRX 0x102 clear (%d)", name, count_dprx_clears());
	check(count_dprx_clears() == 1, what);
	snprintf(what, sizeof(what), "%s: 0x102 cleared (event %d) before the idle pattern (event %d)", name, clear, idle);
	check(clear >= 0 && idle >= 0 && clear < idle, what);
	snprintf(what, sizeof(what), "%s: 0x102 written with DP_TRAINING_PATTERN_DISABLE", name);
	check(clear >= 0 && g_log[clear].b == DP_TRAINING_PATTERN_DISABLE, what);
	snprintf(what, sizeof(what), "%s: no DPCD write from stop_link_train", name);
	check(find(EV_DPCD, -1, stop_from) < 0, what);
	snprintf(what, sizeof(what), "%s: stop sets the source pattern to disable after idle", name);
	check(find(EV_SRC_TP, DP_PHY_DPRX, stop_from) > idle && dpp->link_trained, what);
	if (lttprs) {
		int lttpr_clear = find(EV_DPCD, DP_TRAINING_PATTERN_SET_PHY_REPEATER(DP_PHY_LTTPR(lttprs - 1)), 0);

		snprintf(what, sizeof(what), "%s: the LTTPR's pattern cleared before the DPRX's", name);
		check(lttpr_clear >= 0 && lttpr_clear < clear, what);
	}
}

// 128b/132b: training ends with 0x102 = 0; stop_link_train writes no DPCD.
static void case_128b(const char *name, bool lane_ok)
{
	struct intel_crtc_state cs = { .port_clock = 1000000, .lane_count = 4, .uhbr = true };
	struct intel_digital_port port = { .dp = { .set_idle_link_train = set_idle } };
	struct intel_dp *dpp = &port.dp;
	char what[160];
	int stop_from;

	reset(-1, lane_ok);
	(void)intel_dp_128b132b_link_train(dpp, &cs, 1);
	stop_from = g_n;
	intel_dp_stop_link_train(dpp, &cs);
	snprintf(what, sizeof(what), "%s: 0x102 cleared once, during training", name);
	check(count_dprx_clears() == 1 && find(EV_DPCD, DP_TRAINING_PATTERN_SET, 0) < stop_from, what);
	snprintf(what, sizeof(what), "%s: no DPCD write from stop_link_train", name);
	check(find(EV_DPCD, -1, stop_from) < 0, what);
}

int main(void)
{
	case_8b10b("hbr3 one lttpr", 1, -1);	// the XDR: one LTTPR (0xf0002 0x80) in non-transparent mode
	case_8b10b("no lttpr", 0, -1);
	case_8b10b("dprx training fails", 1, DP_PHY_DPRX);
	case_8b10b("lttpr training fails", 1, DP_PHY_LTTPR1);
	case_128b("128b/132b", true);
	case_128b("128b/132b fails", false);
	if (g_failures) {
		printf("lt order FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("lt order PASS (6 cases)\n");
	return 0;
}
