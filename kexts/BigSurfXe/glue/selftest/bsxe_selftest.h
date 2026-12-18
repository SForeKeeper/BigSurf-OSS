/* SPDX-License-Identifier: MIT */
/*
 * BigSurfXe stage-1 shim self-test (PLAN.md X11, glue-plan.md §2.1 stage 1 and §8.9).
 *
 * The self-test runs on the glue worker thread during stage 1, before any device access. It exercises the
 * LinuxKPI/NullMoth shim behaviours that the predecessors had to fix (runtime-PM return values, multi-run
 * kernel mappings, first power-on as resume, RCU readers that migrate, write-combined pages under a
 * write-back kernel view, the linux_schedule.c lost wakeup, workqueue/completion/timer semantics, dma_fence)
 * and reports one record per subtest.
 *
 * Reporting (PLAN.md §4.3 formats):
 *   - every subtest emits one v1 log line through the port:
 *       BigSurfXe: v1 seq=<n> t_ms=<ms> stage=1 ev=step rc=<rc> test=<name> class=<class> req=<0|1> ms=<n> [k=v...]
 *     (the service adds seq/t_ms/stage/ev/rc; bsxe_st_format_pairs() builds the free pairs);
 *   - the stage dictionary BigSurfXeS1Shim gets, from struct bsxe_st_report:
 *       subtests, subtests-passed, subtests-failed, subtests-skipped (numbers) and one number per subtest
 *       under the key "st.<name>" holding its rc (bsxe_st_registry_key() builds the key).
 *   rc: 1 pass, 0 skipped (precondition absent, e.g. no CPU migration observed), negative = the step that
 *   failed (case-specific, see the case files). A failure of a subtest with req=0 is reported but does not
 *   fail the stage.
 *
 * Stage result: bsxe_selftest_run() returns 1 when every required subtest passed or was skipped, otherwise
 * -(BSXE_ST_STAGE_FAIL_BASE + index of the first failed required subtest).
 *
 * Only the stage-1 path calls bsxe_selftest_run() (T-SELFTEST-BUILD). Nothing here touches the GPU.
 */
#ifndef BSXE_SELFTEST_H
#define BSXE_SELFTEST_H

#ifdef __cplusplus
extern "C" {
#endif

#define BSXE_ST_PASS 1
#define BSXE_ST_SKIP 0

#define BSXE_ST_MAX 32                 /* capacity of a report; the case table is checked against it */
#define BSXE_ST_DETAIL_MAX 192         /* free "k=v k=v" detail of one subtest */
#define BSXE_ST_PAIRS_MAX 320          /* everything bsxe_st_format_pairs() writes, NUL included */
#define BSXE_ST_KEY_MAX 33             /* "st.<name>" registry key, NUL included (LogLine key limit 32) */
#define BSXE_ST_STAGE_FAIL_BASE 1100

/* Where a subtest can run (inventory; the host harness prints it). */
enum bsxe_st_where {
	BSXE_ST_HOST_AND_DEVICE = 0,   /* the case runs against shim code compiled on the host, and in the kext */
	BSXE_ST_DEVICE_ONLY = 1,       /* needs XNU (IOKit, pmap, thread_call) or shim code that only builds there */
};

/*
 * Facts the service passes in (the self-test cannot see the IOService). Zero-initialised means "no PM driver,
 * nothing forwarded", which is the D0/D1 design (glue-plan.md §6.3: no joinPMtree/registerPowerDriver).
 */
struct bsxe_st_env {
	int pm_driver_registered;      /* the service called registerPowerDriver/joinPMtree */
	unsigned power_on_forwards;    /* power-on transitions forwarded to the driver (nmx_port_power(dev, 1)) */
	unsigned suspends_forwarded;   /* suspends forwarded to the driver before those power-ons */
	int kernel_mapping_allowed;    /* bsxe_map_phys_check admits RAM pages: only after pciBind (stage 2) knows BAR2;
	                                  0 makes the vmap cases skip (why=bar2-unknown) instead of failing (b3 analysis) */
};

struct bsxe_st_record {
	const char *name;              /* [a-z0-9-], at most 29 characters (key "st.<name>" fits 32) */
	const char *cls;               /* defect class, e.g. "lost-wakeup" */
	int rc;
	int required;
	int where;                     /* enum bsxe_st_where */
	unsigned elapsed_ms;
	char detail[BSXE_ST_DETAIL_MAX];
};

struct bsxe_st_report {
	unsigned n, passed, failed, skipped;
	int stage_rc;
	struct bsxe_st_record rec[BSXE_ST_MAX];
};

/* Runs every subtest in table order. `env` may be NULL (treated as all zero). Returns report->stage_rc. */
int bsxe_selftest_run(const struct bsxe_st_env *env, struct bsxe_st_report *report);

/* Inventory without running anything: fills name/cls/required/where of every subtest, rc = 0. */
unsigned bsxe_selftest_inventory(struct bsxe_st_record *out, unsigned cap);

/* "test=<name> class=<cls> req=<0|1> ms=<n>[ <detail>]"; returns the length, or -1 if it did not fit. */
int bsxe_st_format_pairs(const struct bsxe_st_record *r, char *buf, unsigned len);

/* "st.<name>"; returns the length, or -1 if it did not fit. */
int bsxe_st_registry_key(const struct bsxe_st_record *r, char *buf, unsigned len);

#ifdef __cplusplus
}
#endif
#endif
