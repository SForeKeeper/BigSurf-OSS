/*
 * #107 S1: drm_vblank_work as xe display runs it on this shim. The runner pastes, unchanged:
 *   ACTUAL_LKPI_KTHREAD  LinuxKPI kthread.h's worker (struct kthread_worker/kthread_work, kthread_create_worker,
 *                        kthread_queue_work, kthread_cancel_work_sync, kthread_flush_work/worker) and
 *                        linux_kthread.c's lkpi_kthread_work_fn/lkpi_kthread_worker_init_fn
 *   ACTUAL_LKPI_WAIT     LinuxKPI wait.h's __wait_event_common and wait_event_lock_irq
 *   ACTUAL_VBLANK_WORK   drm_vblank_work.c (every function) and drm_internal.h's drm_vblank_passed
 * and links them with the selftest host harness's real NullMoth nmx_task.c (taskqueues on threads), nmx_sleep.c and
 * LinuxKPI linux_schedule.c (wait queues), fork edits applied. A thread plays the vblank interrupt (xe's handler on
 * its work-loop thread): it bumps the count and calls drm_handle_vblank_works under event_lock, as
 * drm_handle_vblank does. Faults are what the pipe produces: vblanks that keep coming, and vblanks that stop
 * (pipe disabled: drm_vblank_cancel_pending_works on vblank off).
 */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#include "hostkpi.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
int usleep(unsigned int);

int vsnprintf(char *str, size_t size, const char *format, va_list ap);
typedef uint64_t u64;
#define MALLOC_DEFINE(type, shortdesc, longdesc) extern int hk_malloc_define_unused
#ifndef M_KMALLOC
#define M_KMALLOC 0
#endif
#define malloc(size, type, flags) hos_calloc(size)
#define free(addr, type) hos_free(addr)
#define EXPORT_SYMBOL(x)
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
#define PTR_ERR(p) ((long)(p))
#define assert_spin_locked(l) ((void)(l))
#define spin_lock_irqsave(l, f) do { (void)(f); mtx_lock(l); } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(f); mtx_unlock(l); } while (0)
#define drm_WARN_ONCE(dev, cond, ...) ((void)(cond))
#define drm_dbg_core(dev, ...) ((void)(dev))
#define trace_drm_vblank_work_schedule(...)
typedef int64_t atomic64_t_value;
static inline u64 atomic64_read(_Atomic u64 *v) { return atomic_load(v); }

struct kthread_work;
typedef void (*kthread_work_func_t)(struct kthread_work *);
// ACTUAL_LKPI_KTHREAD

// ACTUAL_LKPI_WAIT

struct drm_minor { int index; };
struct drm_vblank_crtc;
struct drm_device {
	spinlock_t event_lock, vbl_lock;
	struct drm_vblank_crtc *vblank;
	struct drm_minor *primary;
};
struct drm_crtc { struct drm_device *dev; unsigned index; };
struct drm_vblank_crtc {
	struct drm_device *dev;
	_Atomic u64 count;
	unsigned int pipe;
	int inmodeset;
	struct kthread_worker *worker;
	struct list_head pending_work;
	wait_queue_head_t work_wait_queue;
};
struct drm_vblank_work {
	struct kthread_work base;
	struct drm_vblank_crtc *vblank;
	u64 count;
	int cancelling;
	struct list_head node;
};
static _Atomic int vblank_refs, vblank_get_fail;
static int drm_vblank_get(struct drm_device *dev, unsigned int pipe)
{
	(void)dev; (void)pipe;
	if (atomic_load(&vblank_get_fail))
		return -EINVAL;		/* vblank interrupts off: the pipe is disabled */
	atomic_fetch_add(&vblank_refs, 1);
	return 0;
}
static void drm_vblank_put(struct drm_device *dev, unsigned int pipe) { (void)dev; (void)pipe; atomic_fetch_sub(&vblank_refs, 1); }
static u64 drm_vblank_count(struct drm_device *dev, unsigned int pipe) { return atomic_load(&dev->vblank[pipe].count); }
static struct drm_vblank_crtc *drm_crtc_vblank_crtc(struct drm_crtc *crtc) { return &crtc->dev->vblank[crtc->index]; }
static unsigned drm_crtc_index(struct drm_crtc *crtc) { return crtc->index; }
static void sched_set_fifo(struct task_struct *t) { (void)t; }

// ACTUAL_VBLANK_WORK

/* ---- the vblank interrupt ---- */
static struct drm_device dev;
static struct drm_vblank_crtc vbl;
static struct drm_crtc crtc;
static _Atomic int irq_run;
static void vblank_irq(void)
{
	mtx_lock(&dev.event_lock);
	atomic_fetch_add(&vbl.count, 1);
	drm_handle_vblank_works(&vbl);
	mtx_unlock(&dev.event_lock);
}
static void *irq_thread(void *arg)
{
	(void)arg;
	while (atomic_load(&irq_run)) {
		vblank_irq();
		usleep(2000);		/* ~500 Hz: fast enough to keep the test short */
	}
	return NULL;
}

struct probe { struct drm_vblank_work w; _Atomic int runs; _Atomic u64 ran_at; _Atomic int on_worker; unsigned sleep; };
static void probe_fn(struct kthread_work *base)
{
	struct drm_vblank_work *w = container_of(base, struct drm_vblank_work, base);
	struct probe *p = container_of(w, struct probe, w);
	atomic_store(&p->ran_at, atomic_load(&vbl.count));
	atomic_store(&p->on_worker, current == vbl.worker->task);
	if (p->sleep)
		usleep(p->sleep);
	atomic_fetch_add(&p->runs, 1);
}

static void step(int n) { fprintf(stderr, "vblank work step %d\n", n); }
int bsxe_vblank_work_main(void);
int bsxe_vblank_work_main(void)
{
	static struct drm_minor minor = {0};
	spin_lock_init(&dev.event_lock);
	spin_lock_init(&dev.vbl_lock);
	dev.vblank = &vbl;
	dev.primary = &minor;
	vbl.dev = &dev;
	crtc.dev = &dev;
	assert(drm_vblank_worker_init(&vbl) == 0);
	assert(vbl.worker && vbl.worker->task);

	step(1);
	/* 1. scheduled for count + 3 with the interrupt stopped: nothing runs until the vblanks come */
	struct probe a = {0};
	drm_vblank_work_init(&a.w, &crtc, probe_fn);
	u64 target = atomic_load(&vbl.count) + 3;
	assert(drm_vblank_work_schedule(&a.w, target, false) == 1);
	assert(atomic_load(&vblank_refs) == 1);
	vblank_irq(); vblank_irq();
	usleep(20000);				/* still pending (flush would wait for the vblank) */
	assert(atomic_load(&a.runs) == 0 && !list_empty(&a.w.node));
	vblank_irq();
	drm_vblank_work_flush(&a.w);
	assert(atomic_load(&a.runs) == 1 && atomic_load(&a.ran_at) >= target && atomic_load(&a.on_worker));
	assert(atomic_load(&vblank_refs) == 0);

	step(2);
	/* 2. target already passed, nextonmiss false: queued at once; true: waits for the next vblank */
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) - 1, false) == 1);
	drm_vblank_work_flush(&a.w);
	assert(atomic_load(&a.runs) == 2);
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count), true) == 1);
	usleep(20000);
	assert(atomic_load(&a.runs) == 2 && !list_empty(&a.w.node));
	vblank_irq();
	drm_vblank_work_flush(&a.w);
	assert(atomic_load(&a.runs) == 3 && atomic_load(&vblank_refs) == 0);

	step(3);
	/* 3. rescheduling a pending work moves its target and keeps one reference; it runs once */
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 5, false) == 1);
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 1, false) == 1);
	assert(atomic_load(&vblank_refs) == 1);
	vblank_irq();
	drm_vblank_work_flush(&a.w);
	assert(atomic_load(&a.runs) == 4 && atomic_load(&vblank_refs) == 0);

	step(4);
	/* 4. cancel a pending work: true, never runs, reference dropped */
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 10, false) == 1);
	assert(drm_vblank_work_cancel_sync(&a.w) == true);
	for (int i = 0; i < 12; i++)
		vblank_irq();
	drm_vblank_work_flush(&a.w);
	assert(atomic_load(&a.runs) == 4 && atomic_load(&vblank_refs) == 0);

	step(5);
	/* 5. with vblanks arriving from their own thread: cancel_sync of a running work waits for it */
	atomic_store(&irq_run, 1);
	pthread_t irq;
	assert(pthread_create(&irq, NULL, irq_thread, NULL) == 0);
	struct probe b = {.sleep = 50000};
	drm_vblank_work_init(&b.w, &crtc, probe_fn);
	assert(drm_vblank_work_schedule(&b.w, atomic_load(&vbl.count) + 1, false) == 1);
	while (atomic_load(&b.ran_at) == 0)
		usleep(500);
	drm_vblank_work_cancel_sync(&b.w);	/* returns after probe_fn finished */
	assert(atomic_load(&b.runs) == 1);
	for (int i = 0; i < 20; i++) {		/* self-rearming flip-style work, 20 frames */
		assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 1, true) == 1);
		drm_vblank_work_flush(&a.w);
		while (atomic_load(&a.runs) != 5 + i)
			drm_vblank_work_flush(&a.w);
	}
	drm_vblank_work_flush_all(&crtc);
	atomic_store(&irq_run, 0);
	pthread_join(irq, NULL);
	assert(atomic_load(&vblank_refs) == 0);

	step(6);
	/* 6. the pipe stops (vblank off): pending works are cancelled, waiters woken, references dropped */
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 1, false) == 1);
	assert(drm_vblank_work_schedule(&b.w, atomic_load(&vbl.count) + 2, false) == 1);
	assert(atomic_load(&vblank_refs) == 2);
	mtx_lock(&dev.event_lock);
	drm_vblank_cancel_pending_works(&vbl);
	mtx_unlock(&dev.event_lock);
	assert(atomic_load(&vblank_refs) == 0);
	drm_vblank_work_flush_all(&crtc);	/* returns: nothing pending any more */
	atomic_store(&vblank_get_fail, 1);	/* and new schedules fail while the pipe is off */
	assert(drm_vblank_work_schedule(&a.w, atomic_load(&vbl.count) + 1, false) < 0);
	assert(atomic_load(&a.runs) == 24 && atomic_load(&b.runs) == 1);

	kthread_destroy_worker(vbl.worker);
	printf("vblank work PASS\n");
	return 0;
}

void hostkpi_start(void);
int main(void)
{
	hostkpi_start();
	return bsxe_vblank_work_main();
}
