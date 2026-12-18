// SPDX-License-Identifier: MIT
/*
 * #416: per-phase timing of xe_exec_ioctl (fork edit E-EXEC-PHASE) and of xe_drm_ioctl's runtime-PM get for
 * DRM_IOCTL_XE_EXEC, read as text through debug.bigsurfxe_exec_phases (glue/xnu/service/ServiceSysctl.cpp).
 *
 * A call keeps its marks in a struct bsxe_ep on its own stack. Each mark is one mach_absolute_time and one
 * cpu_number; the time since the previous mark goes to the phase the mark closes, so a call's phases add up to its
 * total exactly. bsxe_ep_end adds the call to the table with relaxed atomics: no allocation, no lock. A phase that
 * started on one CPU and ended on another left the CPU (it blocked or was preempted): counted as moved, a lower
 * bound of the calls that went off-core in that phase. Histogram buckets are log2 of nanoseconds: bucket 0 is
 * under 1024 ns, bucket k (1..14) is [2^(k+9), 2^(k+10)) ns, bucket 15 is 16.8 ms and longer.
 *
 * The same text ends with the lock-fail line (fork edits E-EXEC-NOMEM and E-EXEC-NOMEM-VM, #1044), which does not depend on
 * bigsurf-gpu-stats: every failed drm_gpuvm_exec_lock of xe_exec_ioctl with the validation step that refused.
 *
 * bsxe_ep_end also counts the call for its process (ep_cl_count), which the standby snapshot reads through
 * bsxe_ep_clients_copy (glue/xe/bsxe_xe_hooks.c bsxe_standby_snapshot).
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/types.h>

uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
int nmx_curcpu(void);
int proc_selfpid(void);
void proc_selfname(char *buf, int size);

#define BSXE_EP_BUCKETS 16

struct bsxe_ep_row {
	unsigned long long count, total_ns, max_ns, moved, over_1ms;
	unsigned long long hist[BSXE_EP_BUCKETS];
};

static struct bsxe_ep_row ep_rows[BSXE_EP_ROWS];
static unsigned long long ep_calls, ep_errors, ep_retries, ep_calls_moved;

static const char *const ep_names[BSXE_EP_ROWS] = {
	"args", "mode", "vm-lock", "exec-lock", "job-create", "deps", "arm-push", "unlock", "pm-get", "total",
};

/* A failed drm_gpuvm_exec_lock (#1044). xf_pending is the step marked since the last failed lock, -1 when the
 * failure came from locking the objects itself (drm_exec), before any validation step ran. The last-* values are
 * those of the newest failure and stay until the next one or a reboot; bsxe_ep_reset leaves them alone, so a reset
 * for a timing run does not erase the record of a stall. */
static unsigned long long xf_steps[BSXE_XF_NSTEP], xf_retried, xf_returned_nomem, xf_returned_other;
static int xf_pending = -1, xf_pending_err, xf_last_step = -1, xf_last_step_err, xf_last_err, xf_last_mem_type = -1;
static unsigned long long xf_last_bytes, xf_last_tt_used, xf_last_tt_size;

static const char *const xf_names[BSXE_XF_NSTEP + 1] = { "lock", "validate", "rebind", "reserve" };

int bsxe_xf_step(int step, int err)
{
	__atomic_fetch_add(&xf_steps[step], 1, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_pending_err, err, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_pending, step, __ATOMIC_RELAXED);
	return err;
}

int bsxe_xf_bo(int err, unsigned long long bytes, int mem_type, unsigned long long tt_used, unsigned long long tt_size)
{
	__atomic_store_n(&xf_last_bytes, bytes, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_last_mem_type, mem_type, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_last_tt_used, tt_used, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_last_tt_size, tt_size, __ATOMIC_RELAXED);
	return bsxe_xf_step(BSXE_XF_VALIDATE, err);
}

int bsxe_xf_lock(int err, int retried)
{
	int step = __atomic_exchange_n(&xf_pending, -1, __ATOMIC_RELAXED);

	__atomic_store_n(&xf_last_step, step, __ATOMIC_RELAXED);
	__atomic_store_n(&xf_last_step_err, step < 0 ? err : __atomic_load_n(&xf_pending_err, __ATOMIC_RELAXED),
			 __ATOMIC_RELAXED);
	__atomic_store_n(&xf_last_err, err, __ATOMIC_RELAXED);
	__atomic_fetch_add(retried ? &xf_retried : err == -ENOMEM ? &xf_returned_nomem : &xf_returned_other, 1,
			   __ATOMIC_RELAXED);
	return retried;
}

unsigned long long bsxe_ep_now(void)
{
	return mach_absolute_time();
}

static unsigned long long ep_ns(unsigned long long abs)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns;
}

static unsigned int ep_bucket(unsigned long long ns)
{
	int k;

	if (ns < 1024)
		return 0;
	k = 63 - __builtin_clzll(ns) - 9;
	return k >= BSXE_EP_BUCKETS ? BSXE_EP_BUCKETS - 1 : (unsigned int)k;
}

static void ep_add(int row, unsigned long long ns, int moved)
{
	struct bsxe_ep_row *r = &ep_rows[row];
	unsigned long long old = __atomic_load_n(&r->max_ns, __ATOMIC_RELAXED);

	__atomic_fetch_add(&r->count, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&r->total_ns, ns, __ATOMIC_RELAXED);
	__atomic_fetch_add(&r->hist[ep_bucket(ns)], 1, __ATOMIC_RELAXED);
	if (moved)
		__atomic_fetch_add(&r->moved, 1, __ATOMIC_RELAXED);
	if (ns >= 1000000)
		__atomic_fetch_add(&r->over_1ms, 1, __ATOMIC_RELAXED);
	while (ns > old && !__atomic_compare_exchange_n(&r->max_ns, &old, ns, true, __ATOMIC_RELAXED,
						       __ATOMIC_RELAXED))
		;
}

/*
 * The per-process call counts of bsxe_hooks.h bsxe_ep_clients_copy. A slot is one 64-bit word that only
 * compare-and-swap writes: counting period (24 bits), pid (20 bits; XNU's PID_MAX is 99999), calls (20 bits). A
 * slot whose period is older than the current one is free, so starting a period is one increment of ep_cl_begins
 * and never writes a slot. The word after the client slots counts the processes that found no slot, as pid 0.
 * Periods are compared modulo 2^24, the older of two being the one less than 2^23 behind: a slot left untouched
 * for 2^23 begins of one boot (a begin is one standby entry) would read as newer and stay closed.
 * A slot's name is written by the call that claimed it, after the claim: a reader that samples during that first
 * call can copy a name that is still the previous owner's or half written.
 */
#define EP_CL_CALLS 0xfffffull
#define EP_CL_PERIODS 0xffffffu
#define EP_CL_PERIOD(w) ((unsigned int)((w) >> 40))
#define EP_CL_PID(w) ((unsigned int)((w) >> 20) & 0xfffffu)
static unsigned long long ep_cl_word[BSXE_EP_CLIENTS + 1];
static char ep_cl_comm[BSXE_EP_CLIENTS][BSXE_EP_COMM];
static unsigned int ep_cl_begins = 1;   /* never 0 before the first wrap, so the zeroed words start out free */
static int ep_cl_on;                    /* between bsxe_ep_clients_begin and bsxe_ep_clients_end */
static unsigned long long ep_cl_last;   /* mach_absolute_time at the end of the newest counted call */

static unsigned long long ep_cl_key(unsigned int period, unsigned int pid)
{
	return ((unsigned long long)(period & EP_CL_PERIODS) << 40) | ((unsigned long long)(pid & 0xfffffu) << 20);
}

/* One call for `key` (period and pid, calls 0) into *word. 0: counted there. 1: counted, and the word was free and
 * is this key's from now on. -1: the word is another process's in this period. A caller whose period has ended
 * (bsxe_ep_clients_begin ran since it read ep_cl_begins) finds a newer word and is not counted: 0. */
static int ep_cl_add(unsigned long long *word, unsigned long long key)
{
	unsigned long long old = __atomic_load_n(word, __ATOMIC_RELAXED), new;
	int claimed;

	do {
		const unsigned int age = (EP_CL_PERIOD(key) - EP_CL_PERIOD(old)) & EP_CL_PERIODS;

		if (age > EP_CL_PERIODS / 2)
			return 0;
		claimed = age != 0;
		if (claimed)
			new = key | 1;
		else if ((old & ~EP_CL_CALLS) != key)
			return -1;
		else
			new = (old & EP_CL_CALLS) == EP_CL_CALLS ? old : old + 1;
	} while (!__atomic_compare_exchange_n(word, &old, new, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
	return claimed;
}

/* The calling process's xe_exec_ioctl, which ended at mach_absolute_time `t`. The thread is the process's own
 * (ioctl context), so proc_selfpid and proc_selfname name the submitter. Outside a counting period, which is the
 * everyday case, it is one load. Inside one: no lock and no clock read, one proc_selfpid, one store and at most
 * BSXE_EP_CLIENTS + 1 compare-and-swaps. A call that ends as bsxe_ep_clients_end runs may still be counted. */
static void ep_cl_count(unsigned long long t)
{
	unsigned long long key;
	unsigned int period, i;

	if (!__atomic_load_n(&ep_cl_on, __ATOMIC_RELAXED))
		return;
	period = __atomic_load_n(&ep_cl_begins, __ATOMIC_RELAXED);
	key = ep_cl_key(period, (unsigned int)proc_selfpid());
	__atomic_store_n(&ep_cl_last, t, __ATOMIC_RELAXED);
	for (i = 0; i < BSXE_EP_CLIENTS; i++) {
		const int r = ep_cl_add(&ep_cl_word[i], key);

		if (r < 0)
			continue;
		if (r)
			proc_selfname(ep_cl_comm[i], BSXE_EP_COMM);
		return;
	}
	ep_cl_add(&ep_cl_word[BSXE_EP_CLIENTS], ep_cl_key(period, 0));
}

void bsxe_ep_clients_begin(void)
{
	__atomic_fetch_add(&ep_cl_begins, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&ep_cl_on, 1, __ATOMIC_RELAXED);
}

void bsxe_ep_clients_end(void)
{
	__atomic_store_n(&ep_cl_on, 0, __ATOMIC_RELAXED);
}

void bsxe_ep_clients_copy(struct bsxe_ep_client *out, unsigned int *other, unsigned long long *last_ns)
{
	const unsigned int period = __atomic_load_n(&ep_cl_begins, __ATOMIC_RELAXED) & EP_CL_PERIODS;
	const unsigned long long last = __atomic_load_n(&ep_cl_last, __ATOMIC_RELAXED);
	unsigned long long w;
	uint64_t ns = 0;
	unsigned int i, k, n = 0;

	for (i = 0; i < BSXE_EP_CLIENTS; i++) {
		out[i].pid = out[i].calls = 0;
		for (k = 0; k < BSXE_EP_COMM; k++)
			out[i].comm[k] = 0;
	}
	for (i = 0; i < BSXE_EP_CLIENTS; i++) {
		w = __atomic_load_n(&ep_cl_word[i], __ATOMIC_RELAXED);
		if (EP_CL_PERIOD(w) != period)
			continue;
		out[n].pid = EP_CL_PID(w);
		out[n].calls = (unsigned int)(w & EP_CL_CALLS);
		for (k = 0; k + 1 < BSXE_EP_COMM && ep_cl_comm[i][k]; k++)
			out[n].comm[k] = ep_cl_comm[i][k];
		n++;
	}
	w = __atomic_load_n(&ep_cl_word[BSXE_EP_CLIENTS], __ATOMIC_RELAXED);
	*other = EP_CL_PERIOD(w) == period ? (unsigned int)(w & EP_CL_CALLS) : 0;
	if (last)
		absolutetime_to_nanoseconds(last, &ns);
	*last_ns = ns;
}

void bsxe_ep_begin(struct bsxe_ep *ep)
{
	unsigned int i;

	for (i = 0; i < BSXE_EP_NPHASE; i++)
		ep->d[i] = 0;
	ep->moved = 0;
	ep->touched = 0;
	ep->retries = 0;
	ep->cpu = (unsigned int)nmx_curcpu();
	ep->t = ep->t0 = mach_absolute_time();
}

void bsxe_ep_mark(struct bsxe_ep *ep, int phase)
{
	unsigned long long now = mach_absolute_time();
	unsigned int cpu = (unsigned int)nmx_curcpu();

	ep->d[phase] += now - ep->t;
	ep->t = now;
	ep->touched |= 1u << phase;
	if (cpu != ep->cpu)
		ep->moved |= 1u << phase;
	ep->cpu = cpu;
}

void bsxe_ep_retry(struct bsxe_ep *ep)
{
	bsxe_ep_mark(ep, BSXE_EP_UNLOCK);
	ep->retries++;
}

void bsxe_ep_end(struct bsxe_ep *ep, int err)
{
	int i;

	bsxe_ep_mark(ep, BSXE_EP_UNLOCK);
	for (i = 0; i < BSXE_EP_NPHASE; i++)
		if (ep->touched & (1u << i))
			ep_add(i, ep_ns(ep->d[i]), !!(ep->moved & (1u << i)));
	ep_add(BSXE_EP_TOTAL, ep_ns(ep->t - ep->t0), ep->moved != 0);
	__atomic_fetch_add(&ep_calls, 1, __ATOMIC_RELAXED);
	if (err)
		__atomic_fetch_add(&ep_errors, 1, __ATOMIC_RELAXED);
	if (ep->retries)
		__atomic_fetch_add(&ep_retries, ep->retries, __ATOMIC_RELAXED);
	if (ep->moved)
		__atomic_fetch_add(&ep_calls_moved, 1, __ATOMIC_RELAXED);
	ep_cl_count(ep->t);
}

void bsxe_ep_pm(unsigned long long t0, unsigned int cpu0)
{
	ep_add(BSXE_EP_PM, ep_ns(mach_absolute_time() - t0), (unsigned int)nmx_curcpu() != cpu0);
}

unsigned int bsxe_ep_cpu(void)
{
	return (unsigned int)nmx_curcpu();
}

unsigned long long bsxe_ep_calls(void)
{
	return __atomic_load_n(&ep_calls, __ATOMIC_RELAXED);
}

void bsxe_ep_reset(void)
{
	unsigned int i, k;

	for (i = 0; i < BSXE_EP_ROWS; i++) {
		struct bsxe_ep_row *r = &ep_rows[i];

		__atomic_store_n(&r->count, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->total_ns, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->max_ns, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->moved, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->over_1ms, 0, __ATOMIC_RELAXED);
		for (k = 0; k < BSXE_EP_BUCKETS; k++)
			__atomic_store_n(&r->hist[k], 0, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&ep_calls, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&ep_errors, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&ep_retries, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&ep_calls_moved, 0, __ATOMIC_RELAXED);
}

/* One header line, then one line per row: name count total-ns max-ns moved over-1ms h=<16 bucket counts>, then the
 * lock-fail line: failed drm_gpuvm_exec_lock calls by outcome (retried in the kernel, returned -ENOMEM, returned
 * another errno), refusals by step, and the newest failure. last-step-err is the errno the step returned, last-err
 * the one drm_gpuvm_exec_lock returned; bo-mem-type is a TTM placement (0 system, 1 XE_PL_TT, 6 stolen, -1 none). */
int bsxe_ep_format(char *buf, unsigned long size, const unsigned long long *cache, int ncache)
{
	unsigned long n = 0;
	unsigned int i, k;
	int w;

	w = snprintf(buf, size, "calls=%llu errors=%llu retries=%llu calls-moved=%llu",
		     __atomic_load_n(&ep_calls, __ATOMIC_RELAXED), __atomic_load_n(&ep_errors, __ATOMIC_RELAXED),
		     __atomic_load_n(&ep_retries, __ATOMIC_RELAXED),
		     __atomic_load_n(&ep_calls_moved, __ATOMIC_RELAXED));
	if (w < 0 || (unsigned long)w >= size)
		return -1;
	n = (unsigned long)w;
	if (ncache >= 3) {
		w = snprintf(buf + n, size - n, " page-cache-hits=%llu page-cache-misses=%llu page-cache-full=%llu",
			     cache[0], cache[1], cache[2]);
		if (w < 0 || (unsigned long)w >= size - n)
			return -1;
		n += (unsigned long)w;
	}
	for (i = 0; i < BSXE_EP_ROWS; i++) {
		const struct bsxe_ep_row *r = &ep_rows[i];

		w = snprintf(buf + n, size - n, "\n%s count=%llu total-ns=%llu max-ns=%llu moved=%llu over-1ms=%llu h=",
			     ep_names[i], __atomic_load_n(&r->count, __ATOMIC_RELAXED),
			     __atomic_load_n(&r->total_ns, __ATOMIC_RELAXED),
			     __atomic_load_n(&r->max_ns, __ATOMIC_RELAXED), __atomic_load_n(&r->moved, __ATOMIC_RELAXED),
			     __atomic_load_n(&r->over_1ms, __ATOMIC_RELAXED));
		if (w < 0 || (unsigned long)w >= size - n)
			return -1;
		n += (unsigned long)w;
		for (k = 0; k < BSXE_EP_BUCKETS; k++) {
			w = snprintf(buf + n, size - n, k ? ",%llu" : "%llu",
				     __atomic_load_n(&r->hist[k], __ATOMIC_RELAXED));
			if (w < 0 || (unsigned long)w >= size - n)
				return -1;
			n += (unsigned long)w;
		}
	}
	i = (unsigned int)(__atomic_load_n(&xf_last_step, __ATOMIC_RELAXED) + 1);
	w = snprintf(buf + n, size - n,
		     "\nlock-fail retried=%llu returned-enomem=%llu returned-other=%llu validate=%llu rebind=%llu reserve=%llu"
		     " last-step=%s last-step-err=%d last-err=%d bo-bytes=%llu bo-mem-type=%d tt-used=%llu tt-size=%llu",
		     __atomic_load_n(&xf_retried, __ATOMIC_RELAXED), __atomic_load_n(&xf_returned_nomem, __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_returned_other, __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_steps[BSXE_XF_VALIDATE], __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_steps[BSXE_XF_REBIND], __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_steps[BSXE_XF_RESERVE], __ATOMIC_RELAXED), xf_names[i <= BSXE_XF_NSTEP ? i : 0],
		     __atomic_load_n(&xf_last_step_err, __ATOMIC_RELAXED), __atomic_load_n(&xf_last_err, __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_last_bytes, __ATOMIC_RELAXED), __atomic_load_n(&xf_last_mem_type, __ATOMIC_RELAXED),
		     __atomic_load_n(&xf_last_tt_used, __ATOMIC_RELAXED), __atomic_load_n(&xf_last_tt_size, __ATOMIC_RELAXED));
	if (w < 0 || (unsigned long)w >= size - n)
		return -1;
	n += (unsigned long)w;
	return (int)n;
}
