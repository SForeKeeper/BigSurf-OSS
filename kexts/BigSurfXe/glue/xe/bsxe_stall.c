// SPDX-License-Identifier: MIT
/*
 * #741: a passive readout of what holds up the nonblocking commit worker, read as text in the display report
 * (BigSurfXeDisplay "stalls", glue/xnu/display/bsxe_display_xnu.cpp). Run F/B1: 1.6 % of the XDR's flips armed in
 * time latch one vblank late; the worker blocks on an xnu lck_mtx for about 3.1 ms, held by threads that ran on-CPU
 * that long. This names the phase it waits in and the longest holders the driver can see.
 *
 * Rows (enum bsxe_stall_row), each the longest event since boot or the last reset, the count of events of at least
 * BSXE_STALL_SLOW_NS and its thread (tid: thread_tid, ktrace's thread-id column):
 *   tail-<phase>     intel_atomic_commit_tail of a non-modeset commit, plain commits (flips) and legacy cursor
 *                    commits apart (fork edit E-KMS-TAIL); the phases end at the marks listed in tail_names
 *   cleanup-<phase>  intel_atomic_cleanup_work of the same commits
 *   mtx-hold, -wait  shim mutexes (Linux spinlock_t, an xnu lck_mtx; E-NMX-LOCKTIME): the longest hold with its
 *                    acquire site and the lock's name, the longest contended acquire with the waiter's site and
 *                    the holder's acquire site at the time
 *   sx-hold, -wait   shim sx exclusive (Linux struct mutex, an xnu lck_rw), likewise
 *   vm-<op>          nmx_vm.cpp's xnu memory calls (E-NMX-VMTIME), size in bytes, site the caller
 *   userptr-*       descriptor prepare and registry (size: pages), and physical walk (size: segment queries).
 *                   Registry events split slab reservation from publication, including freeing unused slabs.
 *                   A failed reservation records no published PFNs.
 * The lock rows see only holds and waits of at least BSXE_STALL_FLOOR_NS (the lock path compares before calling),
 * and only once armed (bsxe_stall_arm, the display report's write 2): unarmed, a lock reads no clock. Each row also
 * keeps its newest BSXE_STALL_RING slow events, so one long event cannot hide the others; their ticks
 * (mach_absolute_time) match pipe.log's. A wait row's "other" is the holder's site when the wait began.
 * Sites are code addresses printed as offsets from bsxe_stall_note: nm of the built kext plus the offset names
 * the function. mach_absolute_time is nanoseconds on x86_64; the times are converted all the same.
 */
#include <linux/kernel.h>
#include <linux/types.h>

#include "bsxe_stall.h"

uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
/* xnu's thread calls under their own names: bsdcompat's struct thread is FreeBSD's */
void *bsxe_stall_xnu_thread(void) __asm("_current_thread");
uint64_t bsxe_stall_xnu_tid(void *thread) __asm("_thread_tid");
int proc_selfpid(void);
int nmx_curcpu(void);

struct bsxe_stall_event {
	uint64_t ns, tid, tick, size;
	uintptr_t site, other;
};

struct bsxe_stall_slot {
	uint64_t n, slow;
	struct bsxe_stall_event ring[BSXE_STALL_RING];	/* the newest slow events, slow % BSXE_STALL_RING next */
	uint64_t max_ns, tid, tick, size;
	uintptr_t site, other;
	char name[40];	/* copied: a lock's name may not outlive the lock */
	/*
	 * A new longest or slow event is being written to this row. One flag per row, not one for the table: a
	 * contended mutex's hold (mtx-hold, noted by the holder right after lck_mtx_unlock) and the wait it ended
	 * (mtx-wait, noted by the waiter as soon as lck_mtx_lock returns) are noted at the same moment on two CPUs,
	 * and a shared flag would count the second of the pair in slow and drop its time, thread and sites.
	 */
	int busy;
};

static struct bsxe_stall_slot stall_rows[BSXE_STALL_ROWS];
#define USERPTR_CAPTURE_ROWS (BSXE_CAPTURE_ROWS - BSXE_STALL_USERPTR_PREPARE)
#define USERPTR_CAPTURE_RING 16
#define USERPTR_SLOW_BINDS 4
#define USERPTR_CAPTURE_NS 150000000000ULL
/* Each saved bind keeps the original per-stream serials for deduplication across sysctl reads. */
struct userptr_saved_row {
	uint64_t serial;
	struct bsxe_stall_event event;
};
struct userptr_saved_bind {
	struct userptr_saved_row stages[USERPTR_CAPTURE_ROWS];
	struct bsxe_bind_probe detail;	/* Owned by the saved bind serial after its ordinary slot wraps. */
};
static struct {
	uint64_t start, until;
	int pid;
	uint64_t count[USERPTR_CAPTURE_ROWS];
	struct bsxe_stall_event rows[USERPTR_CAPTURE_ROWS][USERPTR_CAPTURE_RING];
	struct bsxe_bind_probe binds[USERPTR_CAPTURE_RING];
	struct userptr_saved_bind slow[USERPTR_SLOW_BINDS];
} userptr_capture;
static int userptr_capture_busy;
static int userptr_capture_pid;
static uint64_t userptr_capture_deadline;
static uint64_t userptr_capture_dropped;

int bsxe_stall_locks;	/* E-NMX-LOCKTIME times locks only while set */

static const char *const tail_names[BSXE_STALL_TAIL_PHASES] = {
	"fence", "dsb", "deps", "dc-off", "arm", "flip-done", "end",
};
static const char *const cleanup_names[BSXE_STALL_CLEANUP_PHASES] = { "dsb-free", "planes", "put" };
static const char *const other_names[] = {
	"mtx-hold", "mtx-wait", "sx-hold", "sx-wait",
	"vm-alloc-contig", "vm-alloc", "vm-free", "vm-map", "vm-unmap",
	"userptr-prepare", "userptr-walk", "userptr-registry", "userptr-sg", "userptr-bind",
};

uint64_t bsxe_stall_now(void)
{
	return mach_absolute_time();
}

static uint64_t stall_ns(uint64_t abs)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns;
}

int bsxe_stall_capture_userptr(int pid)
{
	if (__atomic_exchange_n(&userptr_capture_busy, 1, __ATOMIC_ACQUIRE))
		return 0;
	__atomic_store_n(&userptr_capture_pid, 0, __ATOMIC_RELEASE);
	if (pid > 0) {
		memset(&userptr_capture, 0, sizeof(userptr_capture));
		__atomic_store_n(&userptr_capture_dropped, 0, __ATOMIC_RELAXED);
		userptr_capture.start = stall_ns(mach_absolute_time());
		userptr_capture.until = userptr_capture.start + USERPTR_CAPTURE_NS;
		userptr_capture.pid = pid;
		__atomic_store_n(&userptr_capture_deadline, userptr_capture.until, __ATOMIC_RELAXED);
		__atomic_store_n(&userptr_capture_pid, pid, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&userptr_capture_busy, 0, __ATOMIC_RELEASE);
	return 1;
}

/* The successful single-range ioctl closes on its caller thread. While the capture is locked,
 * preserve the four longest complete binds so subsequent small binds cannot evict their phases. */
static void retain_userptr_bind(uint64_t serial, const struct bsxe_stall_event *bind, uint64_t end)
{
	const unsigned int bind_stage = BSXE_CAPTURE_USERPTR_BIND - BSXE_STALL_USERPTR_PREPARE;
	const uint64_t start = end - bind->ns;
	struct userptr_saved_bind *slot = &userptr_capture.slow[0];
	struct userptr_saved_bind saved;
	uint64_t preceding_end = start;

	for (unsigned int i = 1; i < USERPTR_SLOW_BINDS; i++)
		if (userptr_capture.slow[i].stages[bind_stage].event.ns < slot->stages[bind_stage].event.ns)
			slot = &userptr_capture.slow[i];
	if (bind->ns <= slot->stages[bind_stage].event.ns)
		return;

	for (unsigned int stage = 0; stage < bind_stage; stage++) {
		const uint64_t count = userptr_capture.count[stage];
		const uint64_t first = count > USERPTR_CAPTURE_RING ? count - USERPTR_CAPTURE_RING : 0;
		const struct bsxe_stall_event *match = NULL;
		uint64_t match_serial = 0;
		for (uint64_t k = first; k < count; k++) {
			const struct bsxe_stall_event *e = &userptr_capture.rows[stage][k % USERPTR_CAPTURE_RING];
			if (e->tid != bind->tid)
				continue;
			const uint64_t phase_end = stall_ns(e->tick);
			if (phase_end <= start || phase_end > end || phase_end - e->ns < start)
				continue;
			if (match || phase_end - e->ns < preceding_end)
				return;
			match = e;
			match_serial = k;
		}
		if (!match)
			return;
		const unsigned int row = BSXE_STALL_USERPTR_PREPARE + stage;
		if (row == BSXE_STALL_USERPTR_WALK ? (!match->size || match->size > bind->size) :
		    match->size != bind->size)
			return;
		if (row == BSXE_STALL_USERPTR_REGISTRY && match->other > bind->size)
			return;
		preceding_end = stall_ns(match->tick);
		saved.stages[stage] = (struct userptr_saved_row){ match_serial, *match };
	}
	saved.stages[bind_stage] = (struct userptr_saved_row){ serial, *bind };
	saved.detail = userptr_capture.binds[serial % USERPTR_CAPTURE_RING];
	*slot = saved;
}

static void stall_userptr_capture(unsigned int row, uint64_t t1,
                                 uint64_t ns, uint64_t size, uintptr_t site, uintptr_t other,
                                 const struct bsxe_bind_probe *probe)
{
	const int pid = __atomic_load_n(&userptr_capture_pid, __ATOMIC_ACQUIRE);
	if (!pid)
		return;
	const uint64_t end = stall_ns(t1);
	if (end >= __atomic_load_n(&userptr_capture_deadline, __ATOMIC_RELAXED) || proc_selfpid() != pid)
		return;
	if (__atomic_exchange_n(&userptr_capture_busy, 1, __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&userptr_capture_dropped, 1, __ATOMIC_RELAXED);
		return;
	}
	if (pid == __atomic_load_n(&userptr_capture_pid, __ATOMIC_RELAXED) &&
	    end < userptr_capture.until && end >= ns && end - ns >= userptr_capture.start) {
		const unsigned int i = row - BSXE_STALL_USERPTR_PREPARE;
		const uint64_t tid = bsxe_stall_xnu_tid(bsxe_stall_xnu_thread());
		uint64_t k = userptr_capture.count[i]++;
		struct bsxe_stall_event *event = &userptr_capture.rows[i][k % USERPTR_CAPTURE_RING];
		*event = (struct bsxe_stall_event){ ns, tid, t1, size, site, other };
		if (row == BSXE_CAPTURE_USERPTR_BIND) {
			struct bsxe_bind_probe *detail = &userptr_capture.binds[k % USERPTR_CAPTURE_RING];
			if (probe)
				*detail = *probe;
			else
				detail->parsed = 0;
			if (ns >= BSXE_STALL_SLOW_NS)
				retain_userptr_bind(k, event, end);
		}
	}
	__atomic_store_n(&userptr_capture_busy, 0, __ATOMIC_RELEASE);
}

/* The zero start keeps the two inner DMA stamps off the ordinary import path. */
uint64_t bsxe_stall_userptr_tick(void)
{
	const int pid = __atomic_load_n(&userptr_capture_pid, __ATOMIC_ACQUIRE);
	if (!pid || proc_selfpid() != pid)
		return 0;
	const uint64_t now = mach_absolute_time();
	return stall_ns(now) < __atomic_load_n(&userptr_capture_deadline, __ATOMIC_RELAXED) ? now : 0;
}

void bsxe_stall_userptr_sg(uint64_t start, uint64_t dma_start, uint64_t dma_end, uint64_t pages)
{
	const uint64_t end = mach_absolute_time();
	stall_userptr_capture(BSXE_CAPTURE_USERPTR_SG, end, stall_ns(end - start), pages, dma_start, dma_end, NULL);
}

struct bsxe_bind_probe *bsxe_bind_probe_begin(struct bsxe_bind_probe *storage)
{
	const uint64_t now = bsxe_stall_userptr_tick();
	if (!now)
		return NULL;
	*storage = (struct bsxe_bind_probe){ .parsed = now, .cpu_start = (unsigned int)nmx_curcpu() };
	return storage;
}

void bsxe_stall_userptr_bind(uint64_t start, uint64_t pages, struct bsxe_bind_probe *probe)
{
	const uint64_t end = bsxe_stall_userptr_tick();
	if (end) {
		if (probe)
			probe->cpu_end = (unsigned int)nmx_curcpu();
		stall_userptr_capture(BSXE_CAPTURE_USERPTR_BIND, end, stall_ns(end - start), pages, 0, 0, probe);
	}
}

void bsxe_stall_note(unsigned int row, uint64_t t0, uint64_t t1, uint64_t size, uintptr_t site, uintptr_t other,
		     const char *name)
{
	struct bsxe_stall_slot *s;
	uint64_t ns, tid;
	size_t i;
	bool slow;

	if (row >= BSXE_STALL_ROWS || t1 < t0)
		return;
	s = &stall_rows[row];
	ns = stall_ns(t1 - t0);
	if (row >= BSXE_STALL_USERPTR_PREPARE)
		stall_userptr_capture(row, t1, ns, size, site, other, NULL);
	__atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
	slow = ns >= BSXE_STALL_SLOW_NS;
	if (!slow && ns <= __atomic_load_n(&s->max_ns, __ATOMIC_RELAXED))
		return;
	/* rare (slow or a new longest event): a flag, not a shim lock, since the lock rows are noted from the lock path */
	tid = bsxe_stall_xnu_tid(bsxe_stall_xnu_thread());
	if (__atomic_exchange_n(&s->busy, 1, __ATOMIC_ACQUIRE)) {
		if (slow)
			__atomic_fetch_add(&s->slow, 1, __ATOMIC_RELAXED);
		return;		/* another writer on this row: this event is counted, not kept */
	}
	if (slow) {
		struct bsxe_stall_event *e = &s->ring[__atomic_fetch_add(&s->slow, 1, __ATOMIC_RELAXED) % BSXE_STALL_RING];

		*e = (struct bsxe_stall_event){ ns, tid, t1, size, site, other };
	}
	if (ns > s->max_ns) {
		s->max_ns = ns;
		s->tid = tid;
		s->tick = t1;
		s->size = size;
		s->site = site;
		s->other = other;
		for (i = 0; name && name[i] && i < sizeof(s->name) - 1; i++)
			s->name[i] = name[i];
		s->name[i] = '\0';
	}
	__atomic_store_n(&s->busy, 0, __ATOMIC_RELEASE);
}

/* the commit tail's marks (E-KMS-TAIL): t[0] at entry, t[i + 1] at the end of phase i */
void bsxe_stall_tail(const uint64_t *t, int cursor)
{
	unsigned int base = cursor ? BSXE_STALL_TAIL_CURSOR : BSXE_STALL_TAIL_PLAIN;
	unsigned int i;

	for (i = 0; i < BSXE_STALL_TAIL_PHASES; i++)
		bsxe_stall_note(base + i, t[i], t[i + 1], 0, 0, 0, NULL);
}

void bsxe_stall_cleanup(const uint64_t *t)
{
	unsigned int i;

	for (i = 0; i < BSXE_STALL_CLEANUP_PHASES; i++)
		bsxe_stall_note(BSXE_STALL_CLEANUP + i, t[i], t[i + 1], 0, 0, 0, NULL);
}

static void stall_row_name(unsigned int row, char *out, size_t size)
{
	if (row < BSXE_STALL_TAIL_CURSOR)
		snprintf(out, size, "tail-%s", tail_names[row - BSXE_STALL_TAIL_PLAIN]);
	else if (row < BSXE_STALL_CLEANUP)
		snprintf(out, size, "cursor-tail-%s", tail_names[row - BSXE_STALL_TAIL_CURSOR]);
	else if (row < BSXE_STALL_MTX_HOLD)
		snprintf(out, size, "cleanup-%s", cleanup_names[row - BSXE_STALL_CLEANUP]);
	else
		snprintf(out, size, "%s", other_names[row - BSXE_STALL_MTX_HOLD]);
}

static long long stall_offset(uintptr_t site)
{
	return site ? (long long)(site - (uintptr_t)&bsxe_stall_note) : 0;
}

static void stall_event_detail(unsigned int row, char *out, size_t len, uint64_t ns, uint64_t pages,
                               uintptr_t site, uintptr_t other)
{
	uint64_t reserve_ns;

	if (row != BSXE_STALL_USERPTR_REGISTRY) {
		snprintf(out, len, "site=%+lld other=%+lld", stall_offset(site), stall_offset(other));
		return;
	}
	reserve_ns = stall_ns(site);
	/* A report can sample the row while it is being updated. */
	if (reserve_ns > ns || (other != BSXE_STALL_REGISTRY_FAILED && other > pages)) {
		snprintf(out, len, "site=+0 other=+0");
		return;
	}
	if (other == BSXE_STALL_REGISTRY_FAILED) {
		snprintf(out, len, "site=+0 other=+0 reserve-us=%llu reserve-failed=1",
		         (unsigned long long)(reserve_ns / 1000));
		return;
	}
	snprintf(out, len, "site=+0 other=+0 reserve-us=%llu publish-us=%llu hits=%llu new=%llu",
	         (unsigned long long)(reserve_ns / 1000),
	         (unsigned long long)((ns - reserve_ns) / 1000), (unsigned long long)(pages - other),
	         (unsigned long long)other);
}

/* Copy under the capture gate, then format without delaying writers. */
/* The sysctl owns the snapshot so a full ring does not consume kernel stack while formatting. */
unsigned long bsxe_stall_userptr_snapshot_size(void)
{
	return sizeof(userptr_capture);
}

int bsxe_stall_format_userptr(char *buf, unsigned long size, void *snapshot)
{
	typeof(userptr_capture) *sample = snapshot;
	unsigned long at = 0;
	char name[32];
	int n;

	if (__atomic_exchange_n(&userptr_capture_busy, 1, __ATOMIC_ACQUIRE))
		return -1;
	*sample = userptr_capture;
	uint64_t dropped = __atomic_load_n(&userptr_capture_dropped, __ATOMIC_RELAXED);
	__atomic_store_n(&userptr_capture_busy, 0, __ATOMIC_RELEASE);
	if (!sample->pid)
		return 0;
	n = snprintf(buf, size, "pid=%d start-ns=%llu until-ns=%llu contended=%llu\n", sample->pid,
	    (unsigned long long)sample->start, (unsigned long long)sample->until, (unsigned long long)dropped);
	if (n < 0 || (unsigned long)n >= size)
		return -1;
	at += (unsigned long)n;
	for (unsigned int i = 0; i < USERPTR_CAPTURE_ROWS; i++) {
		const uint64_t count = sample->count[i];
		const uint64_t first = count > USERPTR_CAPTURE_RING ? count - USERPTR_CAPTURE_RING : 0;
		const unsigned int row = BSXE_STALL_USERPTR_PREPARE + i;

		stall_row_name(row, name, sizeof(name));
		/* Emit evicted protected serials in the same ascending order as the ordinary ring. */
		const struct userptr_saved_bind *older[USERPTR_SLOW_BINDS];
		unsigned int nolder = 0;
		for (unsigned int s = 0; s < USERPTR_SLOW_BINDS; s++) {
			const struct userptr_saved_row *r = &sample->slow[s].stages[i];
			if (!r->event.tid || r->serial >= first)
				continue;
			unsigned int j = nolder;
			while (j && older[j - 1]->stages[i].serial > r->serial) {
				older[j] = older[j - 1];
				j--;
			}
			older[j] = &sample->slow[s];
			nolder++;
		}
		for (unsigned int j = 0; j < nolder + count - first; j++) {
			const struct userptr_saved_bind *saved = j < nolder ? older[j] : NULL;
			const uint64_t k = saved ? saved->stages[i].serial : first + (j - nolder);
			const struct bsxe_stall_event *e = saved ? &saved->stages[i].event :
			    &sample->rows[i][k % USERPTR_CAPTURE_RING];
			/* SG boundaries use raw Mach ticks for joining the caller. Registry aux0 is elapsed ticks. */
			n = snprintf(buf + at, size - at,
			    "%s serial=%llu ns=%llu tid=%llu end=%llu size=%llu aux0=%llu aux1=%llu\n",
			    name, (unsigned long long)k, (unsigned long long)e->ns,
			    (unsigned long long)e->tid, (unsigned long long)e->tick, (unsigned long long)e->size,
			    (unsigned long long)e->site, (unsigned long long)e->other);
			if (n < 0 || (unsigned long)n >= size - at)
				return -1;
			at += (unsigned long)n;
			if (row == BSXE_CAPTURE_USERPTR_BIND) {
				const struct bsxe_bind_probe *p = saved ? &saved->detail :
				    &sample->binds[k % USERPTR_CAPTURE_RING];
				if (!p->parsed)
					continue;
				/* Extend this bind's existing line so readers still see five serial streams. */
				at--;
				n = snprintf(buf + at, size - at,
				    " parsed=%llu execute=%llu prepare=%llu prepared=%llu update=%llu checked=%llu"
				    " gpu=%llu updated=%llu wait=%llu waited=%llu cpu_start=%u cpu_end=%u\n",
				    p->parsed, p->execute, p->prepare, p->prepared, p->update, p->checked,
				    p->gpu, p->updated, p->wait, p->waited, p->cpu_start, p->cpu_end);
				if (n < 0 || (unsigned long)n >= size - at)
					return -1;
				at += (unsigned long)n;
			}
		}
	}
	return (int)at;
}

/* one line per row that saw an event: "<row> n slow max-us tid tick size site other name"; -1 when it does not fit */
int bsxe_stall_format(char *buf, unsigned long size)
{
	unsigned long at = 0;
	unsigned int row;
	uint64_t k;
	char name[32], detail[146];
	int n;

	if (!size)
		return -1;
	buf[0] = '\0';
	for (row = 0; row < BSXE_STALL_ROWS; row++) {
		const struct bsxe_stall_slot *s = &stall_rows[row];

		if (!__atomic_load_n(&s->n, __ATOMIC_RELAXED))
			continue;
		stall_row_name(row, name, sizeof(name));
		stall_event_detail(row, detail, sizeof(detail), s->max_ns, s->size, s->site, s->other);
		n = snprintf(buf + at, size - at, "%s n=%llu slow=%llu max-us=%llu tid=%llu tick=%llu size=%llu %s "
			     "name=%s\n", name, (unsigned long long)s->n, (unsigned long long)s->slow,
			     (unsigned long long)(s->max_ns / 1000), (unsigned long long)s->tid,
			     (unsigned long long)s->tick, (unsigned long long)s->size, detail, s->name[0] ? s->name : "-");
		if (n < 0 || (unsigned long)n >= size - at)
			return -1;
		at += (unsigned long)n;
		for (k = s->slow > BSXE_STALL_RING ? s->slow - BSXE_STALL_RING : 0; k < s->slow; k++) {
			const struct bsxe_stall_event *e = &s->ring[k % BSXE_STALL_RING];

			stall_event_detail(row, detail, sizeof(detail), e->ns, e->size, e->site, e->other);
			n = snprintf(buf + at, size - at, "  slow us=%llu tid=%llu tick=%llu size=%llu %s\n",
				     (unsigned long long)(e->ns / 1000), (unsigned long long)e->tid,
				     (unsigned long long)e->tick, (unsigned long long)e->size, detail);
			if (n < 0 || (unsigned long)n >= size - at)
				return -1;
			at += (unsigned long)n;
		}
	}
	return (int)at;
}

void bsxe_stall_reset(void)
{
	memset(stall_rows, 0, sizeof(stall_rows));
}

/* the lock rows from now on (until the next boot) */
void bsxe_stall_arm(void)
{
	__atomic_store_n(&bsxe_stall_locks, 1, __ATOMIC_RELEASE);
}
