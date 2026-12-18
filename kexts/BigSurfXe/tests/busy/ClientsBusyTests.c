// SPDX-License-Identifier: MIT
/*
 * #1050: the busy-time readers of glue/xnu/uapi/bsxe_clients.c (bsxe_clients_busy, bsxe_client_busy,
 * bsxe_clients_file_gone and their helpers) as they are, against doubles of xe's file and queue bookkeeping.
 * tools/tests/test_xe_clients_busy.py replaces the ACTUAL_CLIENTS_BUSY line with those functions' text; the #428
 * text reader of the same file (bsxe_clients_copy) is left out with its forcewake and engine doubles.
 *
 * The doubles abort on a lock taken twice or released unheld, on a queue update made under the file's queue lock
 * (Linux's show_run_ticks drops it first), and main checks that no lock, reference or runtime-PM reference is left.
 * A queue's context timestamp is 32 bits and its update adds the delta modulo 2^32 times the queue's width, as
 * xe_exec_queue_update_run_ticks does in xe 6.14.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>

#include "bsxe_busy.h"

typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

#define BSXE_ENODEV 19
#define BSXE_ECANCELED 89
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static int locks_held;
struct mutex { int held; };
#define DEFINE_MUTEX(name) struct mutex name
static void mutex_lock(struct mutex *m) { CHECK(!m->held); m->held = 1; locks_held++; }
static void mutex_unlock(struct mutex *m) { CHECK(m->held); m->held = 0; locks_held--; }

typedef struct { s64 v; } atomic64_t;
static void atomic64_add(s64 n, atomic64_t *a) { a->v += n; }
static s64 atomic64_read(const atomic64_t *a) { return a->v; }

struct list_head { struct list_head *next, *prev; };
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_for_each_entry(pos, head, member)                                                   \
	for ((pos) = container_of((head)->next, __typeof__(*(pos)), member); &(pos)->member != (head); \
	     (pos) = container_of((pos)->member.next, __typeof__(*(pos)), member))
/* drm_file_alloc's list_add: a new file goes to the head */
static void list_add(struct list_head *n, struct list_head *h) { n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
static void list_del(struct list_head *n) { n->prev->next = n->next; n->next->prev = n->prev; }

#define GFP_KERNEL 0
static void *kcalloc(size_t n, size_t size, int flags) { (void)flags; return calloc(n, size); }
static void kfree(void *p) { free(p); }

enum { XE_ENGINE_CLASS_RENDER, XE_ENGINE_CLASS_VIDEO_DECODE, XE_ENGINE_CLASS_VIDEO_ENHANCE, XE_ENGINE_CLASS_COPY,
       XE_ENGINE_CLASS_OTHER, XE_ENGINE_CLASS_COMPUTE, XE_ENGINE_CLASS_MAX };

struct xarray { void *slot[8]; };
#define xa_for_each(xa, idx, e) for ((idx) = 1; (idx) < 8; (idx)++) if (((e) = (xa)->slot[idx]) != NULL)

struct xe_gt { struct { u32 reference_clock; } info; struct { u32 instances_per_class[XE_ENGINE_CLASS_MAX]; } user_engines; };
struct drm_file { struct list_head lhead; void *driver_priv; };
struct xe_device {
	struct { struct mutex filelist_mutex; struct list_head filelist; } drm;
	struct xe_gt gt[2];
	int wedged, pm_active, pm_refs;
};
#define for_each_gt(gt__, xe__, id__) for ((id__) = 0; (id__) < 2 && ((gt__) = &(xe__)->gt[id__]); (id__)++)

struct xe_file {
	struct xe_device *xe;
	struct drm_file drm;
	u64 run_ticks[XE_ENGINE_CLASS_MAX];
	struct { struct mutex lock; struct xarray xa; } exec_queue;
	int refs;
};
struct xe_exec_queue { struct xe_file *xef; int class, width, refs; u32 hw_ts, seen_ts; };

static struct xe_file *to_xe_file(const struct drm_file *file) { return file->driver_priv; }
static struct xe_file *xe_file_get(struct xe_file *xef) { xef->refs++; return xef; }
void bsxe_clients_file_gone(struct xe_file *xef);
/* xe_file_put with xe_file_destroy's hook (fork edit E-1050-GONE) */
static void xe_file_put(struct xe_file *xef)
{
	CHECK(xef->refs > 0);
	if (--xef->refs)
		return;
	bsxe_clients_file_gone(xef);
	free(xef);
}
static void xe_exec_queue_get(struct xe_exec_queue *q) { q->refs++; }
static void xe_exec_queue_put(struct xe_exec_queue *q) { CHECK(q->refs > 1); q->refs--; }
static void xe_exec_queue_update_run_ticks(struct xe_exec_queue *q)
{
	CHECK(!q->xef->exec_queue.lock.held);
	q->xef->run_ticks[q->class] += (u32)(q->hw_ts - q->seen_ts) * (u64)q->width;
	q->seen_ts = q->hw_ts;
}
static bool xe_device_wedged(struct xe_device *xe) { return xe->wedged; }
static bool xe_pm_runtime_get_if_active(struct xe_device *xe) { if (xe->pm_active) xe->pm_refs++; return xe->pm_active; }
static void xe_pm_runtime_put(struct xe_device *xe) { CHECK(xe->pm_refs > 0); xe->pm_refs--; }

static struct xe_device *the_device;
static struct xe_device *bsxe_xe_device(void) { return the_device; }

/* the open table: minor -> its file, as nmx_cdev_ioctl finds an open and nmx_drm_node_ioctl answers the command */
static struct drm_file *opens[128];
int bsxe_client_busy(struct drm_file *file, struct bsxe_client_busy *arg);
int nmx_cdev_ioctl(int open_id, unsigned long cmd, void *data, int fflag)
{
	(void)fflag;
	if (open_id < 0 || open_id >= 128 || !opens[open_id])
		return 9;
	CHECK(cmd == BSXE_DRM_IOCTL_CLIENT_BUSY);
	return bsxe_client_busy(opens[open_id], data);
}

// ACTUAL_CLIENTS_BUSY

#define HZ_PRIMARY 19200000u
#define HZ_MEDIA 24000000u

static struct xe_file *open_file(struct xe_device *xe, int minor)
{
	struct xe_file *xef = calloc(1, sizeof(*xef));

	xef->xe = xe;
	xef->refs = 1;
	xef->drm.driver_priv = xef;
	list_add(&xef->drm.lhead, &xe->drm.filelist);
	opens[minor] = &xef->drm;
	return xef;
}

static struct xe_exec_queue *add_queue(struct xe_file *xef, int slot, int class, int width)
{
	struct xe_exec_queue *q = calloc(1, sizeof(*q));

	q->xef = xe_file_get(xef);	/* a queue holds its file */
	q->class = class;
	q->width = width;
	q->refs = 1;
	xef->exec_queue.xa.slot[slot] = q;
	return q;
}

/* xe_exec_queue_destroy then xe_exec_queue_fini: off the file's xarray, last ticks added, the file reference dropped */
static void destroy_queue(struct xe_file *xef, int slot)
{
	struct xe_exec_queue *q = xef->exec_queue.xa.slot[slot];

	xef->exec_queue.xa.slot[slot] = NULL;
	xe_exec_queue_update_run_ticks(q);
	xe_file_put(q->xef);
	free(q);
}

/* xe_file_close for a file whose queues are gone: off the device's list, the open's reference dropped */
static void close_file(struct xe_file *xef, int minor)
{
	list_del(&xef->drm.lhead);
	opens[minor] = NULL;
	xe_file_put(xef);
}

/* one reading's run time, every class added */
static u64 busy(int minor)
{
	struct bsxe_busy_reading r;

	memset(&r, 0, sizeof(r));
	CHECK(bsxe_clients_busy(minor, &r) == 0);
	return bsxe_busy_reading_total(&r);
}

int main(void)
{
	static struct xe_device xe;
	struct bsxe_busy_reading r, untouched;
	struct xe_exec_queue *a_rcs, *a_vcs, *b_rcs;
	struct xe_file *a, *b, *many[100];
	u64 device;
	int i;

	xe.drm.filelist.next = xe.drm.filelist.prev = &xe.drm.filelist;
	xe.pm_active = 1;
	xe.gt[0].info.reference_clock = HZ_PRIMARY;
	xe.gt[0].user_engines.instances_per_class[XE_ENGINE_CLASS_RENDER] = 1;
	xe.gt[0].user_engines.instances_per_class[XE_ENGINE_CLASS_COPY] = 1;
	xe.gt[1].info.reference_clock = HZ_MEDIA;
	xe.gt[1].user_engines.instances_per_class[XE_ENGINE_CLASS_VIDEO_DECODE] = 2;

	/* no device, and no such open: an errno, the caller's reading untouched */
	memset(&r, 0x5a, sizeof(r));
	untouched = r;
	CHECK(bsxe_clients_busy(BSXE_CLIENT_BUSY_DEVICE, &r) == BSXE_ENODEV && !memcmp(&r, &untouched, sizeof(r)));
	the_device = &xe;
	CHECK(bsxe_clients_busy(5, &r) == 9 && !memcmp(&r, &untouched, sizeof(r)));
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == 0);

	/* each class converts with the clock of the GT that exposes it; the device is the sum of its files */
	a = open_file(&xe, 5);
	b = open_file(&xe, 6);
	a_rcs = add_queue(a, 1, XE_ENGINE_CLASS_RENDER, 1);
	a_vcs = add_queue(a, 2, XE_ENGINE_CLASS_VIDEO_DECODE, 1);
	b_rcs = add_queue(b, 1, XE_ENGINE_CLASS_RENDER, 2);
	a_rcs->hw_ts = HZ_PRIMARY / 2;		/* 0.5 s */
	a_vcs->hw_ts = HZ_MEDIA / 4;		/* 0.25 s of the media clock */
	b_rcs->hw_ts = HZ_PRIMARY;		/* 1 s on each of two engines */
	CHECK(busy(5) == 750000000ull);
	CHECK(busy(6) == 2000000000ull);
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == 2750000000ull);
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == 2750000000ull);	/* a second reading adds nothing twice */
	/* the classes stay apart, each with the engines the device exposes for it; one open's reading has the
	 * same engine counts */
	CHECK(bsxe_clients_busy(BSXE_CLIENT_BUSY_DEVICE, &r) == 0);
	CHECK(r.ns[XE_ENGINE_CLASS_RENDER] == 2500000000ull && r.ns[XE_ENGINE_CLASS_VIDEO_DECODE] == 250000000ull);
	CHECK(r.ns[XE_ENGINE_CLASS_COPY] == 0 && r.ns[XE_ENGINE_CLASS_COMPUTE] == 0);
	CHECK(r.engines[XE_ENGINE_CLASS_RENDER] == 1 && r.engines[XE_ENGINE_CLASS_VIDEO_DECODE] == 2);
	CHECK(r.engines[XE_ENGINE_CLASS_COPY] == 1 && r.engines[XE_ENGINE_CLASS_VIDEO_ENHANCE] == 0);
	CHECK(bsxe_clients_busy(5, &r) == 0);
	CHECK(r.ns[XE_ENGINE_CLASS_RENDER] == 500000000ull && r.ns[XE_ENGINE_CLASS_VIDEO_DECODE] == 250000000ull);
	CHECK(r.engines[XE_ENGINE_CLASS_RENDER] == 1 && r.engines[XE_ENGINE_CLASS_VIDEO_DECODE] == 2);

	/* a context timestamp that wraps between two readings still adds what ran */
	a_rcs->seen_ts = a_rcs->hw_ts = 0xffffff00u;
	a_rcs->hw_ts += HZ_PRIMARY;		/* 1 s more, across 2^32 */
	CHECK(busy(5) == 1750000000ull);
	/* past 2^32 ticks in total (224 s of the primary clock) the nanoseconds keep counting */
	for (i = 0; i < 300; i++) {
		a_rcs->hw_ts += HZ_PRIMARY;
		CHECK(busy(5) == 1750000000ull + (u64)(i + 1) * 1000000000ull);
	}
	device = busy(BSXE_CLIENT_BUSY_DEVICE);
	CHECK(device == 301750000000ull + 2000000000ull);

	/* a suspended device is left asleep: no queue is read, the counted time is reported */
	xe.pm_active = 0;
	b_rcs->hw_ts += HZ_PRIMARY;
	CHECK(busy(6) == 2000000000ull && busy(BSXE_CLIENT_BUSY_DEVICE) == device);
	xe.pm_active = 1;
	CHECK(busy(6) == 4000000000ull);
	device += 2000000000ull;

	/* wedged: ECANCELED on both readings */
	xe.wedged = 1;
	r = untouched;
	CHECK(bsxe_clients_busy(6, &r) == BSXE_ECANCELED && bsxe_clients_busy(BSXE_CLIENT_BUSY_DEVICE, &r) == BSXE_ECANCELED);
	CHECK(!memcmp(&r, &untouched, sizeof(r)));
	xe.wedged = 0;

	/* a client exits with time not yet read: its queues add their last ticks, the file joins the gone sum, and the
	 * device's sum has that time once: it neither falls nor counts the file twice */
	b_rcs->hw_ts += HZ_PRIMARY / 2;		/* 1 s more (width 2), never read while the file was open */
	destroy_queue(b, 1);
	close_file(b, 6);
	device += 1000000000ull;
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device);
	CHECK(bsxe_clients_busy(6, &r) == 9);
	/* a queue destroyed while its file stays open keeps its time in the file */
	destroy_queue(a, 2);
	CHECK(busy(5) == 301750000000ull && busy(BSXE_CLIENT_BUSY_DEVICE) == device);

	/* more open files than the text read's bound (BSXE_CL_FILES): the device's sum has every one, the oldest
	 * file (a, the first opened) included */
	for (i = 0; i < 100; i++) {
		many[i] = open_file(&xe, 10 + i);
		add_queue(many[i], 1, XE_ENGINE_CLASS_COPY, 1)->hw_ts = HZ_PRIMARY;	/* 1 s each */
	}
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device + 100 * 1000000000ull);
	/* a file closed with a queue still being destroyed is in neither sum until the queue's fini: the dip that
	 * bsxe_busy_window_close holds its window over */
	list_del(&many[0]->drm.lhead);
	opens[10] = NULL;
	xe_file_put(many[0]);
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device + 99 * 1000000000ull);
	destroy_queue(many[0], 1);
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device + 100 * 1000000000ull);
	for (i = 1; i < 100; i++) {
		destroy_queue(many[i], 1);
		close_file(many[i], 10 + i);
	}
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device + 100 * 1000000000ull);

	destroy_queue(a, 1);
	close_file(a, 5);
	CHECK(busy(BSXE_CLIENT_BUSY_DEVICE) == device + 100 * 1000000000ull);
	CHECK(locks_held == 0 && xe.pm_refs == 0 && xe.drm.filelist.next == &xe.drm.filelist);
	printf("clients-busy all PASS\n");
	return 0;
}
