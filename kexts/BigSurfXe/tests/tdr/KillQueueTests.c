// SPDX-License-Identifier: MIT
/*
 * #624 stage 5: debug.bigsurfxe_kill_queue's kill pass, glue/xnu/uapi/bsxe_kill_queue.c compiled as it is (its
 * #include lines dropped) against doubles of the xe file and queue bookkeeping; tools/tests/test_xe_kill_queue.py
 * replaces the ACTUAL_KILL_QUEUE line.
 *
 * The device has three open files: pid 200 twice (file A: two render queues, a compute and a VM bind queue; file B:
 * one copy queue), pid 201 (one render queue) and pid 300 (a copy queue only). Each case prints
 * "case=<name> rc=<rc> kills=<per-queue kill counts>" after its ring lines. The doubles abort on a kill made under a
 * lock (xe_file_close's vm->lock dependency), on an unbalanced lock and on a reference left behind.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;

#define BSXE_ENODEV 19
#define BSXE_ECANCELED 89

/* locks: a count of held mutexes; every lock must be released, and no kill runs under one */
static int locks_held;
struct mutex { int held; };
static void mutex_lock(struct mutex *m)
{
	if (m->held)
		abort();
	m->held = 1;
	locks_held++;
}
static void mutex_unlock(struct mutex *m)
{
	if (!m->held)
		abort();
	m->held = 0;
	locks_held--;
}

struct list_head { struct list_head *next, *prev; };
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_for_each_entry(pos, head, member)                                                   \
	for ((pos) = container_of((head)->next, __typeof__(*(pos)), member); &(pos)->member != (head); \
	     (pos) = container_of((pos)->member.next, __typeof__(*(pos)), member))
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}

/* an xarray double: ids 1.. (XA_FLAGS_ALLOC1) */
struct xarray { void *slot[16]; };
#define xa_for_each(xa, idx, e) \
	for ((idx) = 1; (idx) < 16; (idx)++) if (((e) = (xa)->slot[idx]) != NULL)

enum xe_engine_class { XE_ENGINE_CLASS_RENDER = 0, XE_ENGINE_CLASS_VIDEO_DECODE = 1,
		       XE_ENGINE_CLASS_VIDEO_ENHANCE = 2, XE_ENGINE_CLASS_COPY = 3, XE_ENGINE_CLASS_COMPUTE = 5 };

struct drm_device { struct mutex filelist_mutex; struct list_head filelist; };
struct drm_file { struct list_head lhead; void *driver_priv; };
struct xe_device { struct drm_device drm; int wedged; int pm_refs; };
struct xe_file {
	struct { struct mutex lock; struct xarray xa; } exec_queue;
	int pid;
	int refs;
};
struct xe_hw_engine { const char *name; };
struct xe_guc_exec_queue { u32 id; };
struct xe_exec_queue {
	enum xe_engine_class class;
	struct xe_hw_engine *hwe;
	struct xe_guc_exec_queue *guc;
	int refs;
	int kills;
};

static struct xe_device *the_xe;
static struct xe_device *bsxe_xe_device(void) { return the_xe; }
static int xe_device_wedged(struct xe_device *xe) { return xe->wedged; }
static struct xe_file *to_xe_file(const struct drm_file *f) { return f->driver_priv; }
static struct xe_file *xe_file_get(struct xe_file *xef) { xef->refs++; return xef; }
static void xe_file_put(struct xe_file *xef) { if (--xef->refs < 1) abort(); }
static struct xe_exec_queue *xe_exec_queue_get(struct xe_exec_queue *q) { q->refs++; return q; }
static void xe_exec_queue_put(struct xe_exec_queue *q) { if (--q->refs < 1) abort(); }
static void xe_pm_runtime_get(struct xe_device *xe) { xe->pm_refs++; }
static void xe_pm_runtime_put(struct xe_device *xe) { if (--xe->pm_refs < 0) abort(); }
static void xe_exec_queue_kill(struct xe_exec_queue *q)
{
	if (locks_held || q->refs < 2 || q->hwe->name == NULL)	/* unlocked, with the pass's own reference */
		abort();
	q->kills++;
}

/* the ring: what LogLine would carry ("ev=step rc=0 <pairs>"); a value with a blank fails */
static void bsxe_log_v1(const char *ev, int rc, const char *pairs)
{
	const char *p = pairs;
	while (*p) {
		const char *tok = p;
		while (*p && *p != ' ')
			p++;
		const char *eq = memchr(tok, '=', (size_t)(p - tok));
		if (!eq || eq == tok || memchr(eq + 1, '=', (size_t)(p - eq - 1)))
			abort();
		while (*p == ' ')
			p++;
	}
	printf("ev=%s rc=%d %s\n", ev, rc, pairs);
}

// ACTUAL_KILL_QUEUE

static struct xe_hw_engine rcs = { "rcs0" }, ccs = { "ccs0" }, bcs = { "bcs0" };
static struct xe_guc_exec_queue gucs[8];
static struct xe_exec_queue queues[8];
static struct xe_file xefs[4];
static struct drm_file files[4];
static struct xe_device xe;

static void add_queue(int qi, int fi, unsigned long id, enum xe_engine_class class, struct xe_hw_engine *hwe)
{
	gucs[qi].id = 40 + (u32)qi;
	queues[qi] = (struct xe_exec_queue){ class, hwe, &gucs[qi], 1, 0 };
	xefs[fi].exec_queue.xa.slot[id] = &queues[qi];
}

static void report(const char *name, int rc)
{
	if (locks_held || xe.pm_refs)
		abort();
	for (int i = 0; i < 4; i++)
		if (xefs[i].refs != 1)
			abort();
	printf("case=%s rc=%d kills=", name, rc);
	for (int i = 0; i < 8; i++) {
		if (queues[i].hwe && queues[i].refs != 1)
			abort();
		printf("%s%d", i ? "," : "", queues[i].kills);
	}
	printf("\n");
}

int main(void)
{
	xe.drm.filelist.next = xe.drm.filelist.prev = &xe.drm.filelist;
	const int pids[4] = { 200, 200, 201, 300 };
	for (int i = 0; i < 4; i++) {
		xefs[i].pid = pids[i];
		xefs[i].refs = 1;
		files[i].driver_priv = &xefs[i];
		list_add_tail(&files[i].lhead, &xe.drm.filelist);
	}
	add_queue(0, 0, 1, XE_ENGINE_CLASS_RENDER, &rcs);	/* pid 200, file A: render, eq-id 1 */
	add_queue(1, 0, 2, XE_ENGINE_CLASS_COPY, &bcs);		/* VM bind queue (copy class) */
	add_queue(2, 0, 3, XE_ENGINE_CLASS_COMPUTE, &ccs);
	add_queue(3, 0, 5, XE_ENGINE_CLASS_RENDER, &rcs);	/* render, eq-id 5 */
	add_queue(4, 1, 1, XE_ENGINE_CLASS_COPY, &bcs);		/* pid 200, file B */
	add_queue(5, 2, 1, XE_ENGINE_CLASS_RENDER, &rcs);	/* pid 201 */
	add_queue(6, 3, 1, XE_ENGINE_CLASS_COPY, &bcs);		/* pid 300 */

	report("no-device", bsxe_kill_queue(200, 1));
	the_xe = &xe;
	report("pid-0", bsxe_kill_queue(0, 1));
	report("pid-negative", bsxe_kill_queue(-200, 1));
	report("not-root", bsxe_kill_queue(200, 0));
	report("unknown-pid", bsxe_kill_queue(999, 1));
	report("no-render-queue", bsxe_kill_queue(300, 1));
	xe.wedged = 1;
	report("wedged", bsxe_kill_queue(200, 1));
	xe.wedged = 0;
	report("pid-200", bsxe_kill_queue(200, 1));
	report("pid-200-again", bsxe_kill_queue(200, 1));
	report("pid-201", bsxe_kill_queue(201, 1));
	return 0;
}
