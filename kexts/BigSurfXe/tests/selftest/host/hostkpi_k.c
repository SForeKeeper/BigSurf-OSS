/* SPDX-License-Identifier: MIT */
/*
 * kenv side of the host fake: the kernel symbols the host-compiled shim subjects call, built on host_os.h.
 * What each mirrors is named; behaviour that matters to the subjects follows the port (bsdcompat
 * nmx_kernel.c, nmx_lock.c; nmx_task.c is itself a subject), behaviour that does not is the simplest correct stand-in.
 */
#define BSXE_KENV 1
#include "hostkpi.h"

int hz = 1000;                         /* bsdcompat sys/kernel.h:75 */
sbintime_t tick_sbt = SBT_1MS;         /* one tick per millisecond */
/*
 * Virtual CPUs: every thread gets its own, and a migration moves it to a fresh one. On XNU two threads never
 * share a CPU while one holds a spin lock (lck_spin disables preemption), and nmx_sleep.c relies on that for its
 * per-CPU pending-sleep slot (sq_pending[cpu_number()], filled under the chain lock). The host cannot disable
 * preemption, so it keeps the invariant by never giving two live threads the same CPU number.
 */
int mp_ncpus = 128;
int mp_maxid = 127;
static int hk_next_vcpu;
int linuxkpi_rcu_debug;
lck_grp_t *nmx_lck_grp;
void (*nmx_rcu_thread_exit_hook)(struct thread *td);

/* ---- per-thread records: struct thread + task_struct + virtual CPU ------------------------------------- */
struct hk_rec {
	struct thread td;
	struct task_struct task;
	struct proc *proc;
	int vcpu;
	int crit;
};

static struct proc hk_proc0;

static struct hk_rec *hk_rec_get(void)
{
	struct hk_rec *r = hos_tls_get();

	if (r == NULL) {
		/* a thread nobody entered (the main thread): give it a record, as linux_current does lazily */
		hostkpi_thread_enter("main");
		r = hos_tls_get();
	}
	return r;
}

void hostkpi_thread_enter(const char *name)
{
	struct hk_rec *r = hos_calloc(sizeof(*r));

	if (r == NULL)
		hos_panic("hostkpi_thread_enter: no memory");
	r->td.td_proc = &hk_proc0;
	r->td.td_tid = 100000 + hos_thread_id();
	r->td.td_lkpi_task = &r->task;
	r->task.task_thread = &r->td;
	r->task.pid = r->td.td_tid;
	r->task.comm = name;
	atomic_set(&r->task.state, TASK_RUNNING);
	r->vcpu = __atomic_fetch_add(&hk_next_vcpu, 1, __ATOMIC_RELAXED) % mp_ncpus;
	hos_tls_set(r);
}

void hostkpi_thread_leave(void)
{
	struct hk_rec *r = hos_tls_get();

	if (r == NULL)
		return;
	/* as nmx_thread_leave (NullMoth-Xe 0039): end an RCU section the thread still holds */
	if (nmx_rcu_thread_exit_hook != NULL)
		nmx_rcu_thread_exit_hook(&r->td);
	hos_tls_set(NULL);
	hos_free(r);
}

int hostkpi_vcpu_get(void)
{
	return hk_rec_get()->vcpu;
}

void hostkpi_vcpu_set(int cpu)
{
	hk_rec_get()->vcpu = cpu % mp_ncpus;
}

int hostkpi_vcpu_fresh(void)
{
	return __atomic_fetch_add(&hk_next_vcpu, 1, __ATOMIC_RELAXED) % mp_ncpus;
}

int hostkpi_ncpu(void)
{
	return mp_ncpus;
}

struct task_struct *__lkpi_current(void)
{
	return &hk_rec_get()->task;
}

struct thread *nmx_curthread(void)
{
	return &hk_rec_get()->td;
}

int nmx_curcpu(void)
{
	return hk_rec_get()->vcpu;
}

int cpu_number(void)
{
	return hk_rec_get()->vcpu;
}

/* XNU cannot disable preemption for a kext; the port's sections only count (bsdcompat nmx_kernel.c:361) */
void nmx_critical_enter(void)
{
	hk_rec_get()->crit++;
}

void nmx_critical_exit(void)
{
	hk_rec_get()->crit--;
}

/* bsdcompat nmx_kernel.c:450-464: sched_pin is a critical section; bind/unbind do nothing */
void sched_pin(void)
{
	nmx_critical_enter();
}

void sched_unpin(void)
{
	nmx_critical_exit();
}

void sched_prio(struct thread *td, u_char prio)
{
	if (td != NULL)
		td->td_priority = prio;
}

int sched_is_bound(struct thread *td)
{
	(void)td;
	return 0;
}

void sched_bind(struct thread *td, int cpu)
{
	(void)td;
	(void)cpu;
}

void sched_unbind(struct thread *td)
{
	(void)td;
}

/* bsdcompat nmx_kernel.c:477-483: a 1 us timed wait */
void mi_switch(int flags)
{
	uint64_t deadline;

	(void)flags;
	clock_interval_to_deadline(1, NSEC_PER_USEC, &deadline);
	assert_wait_deadline((event_t)&deadline, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- XNU event waits and time (absolute time unit = nanoseconds) --------------------------------------- */
uint64_t hk_mach_absolute_time(void)
{
	return hos_now_ns();
}

void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result)
{
	*result = nanoseconds;
}

void clock_interval_to_deadline(uint32_t interval, uint64_t scale_factor, uint64_t *result)
{
	*result = hos_now_ns() + (uint64_t)interval * scale_factor;
}

wait_result_t assert_wait(event_t event, wait_interrupt_t interruptible)
{
	(void)interruptible;
	hos_assert_wait(event, 0);
	return THREAD_WAITING;
}

wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t interruptible, uint64_t deadline)
{
	(void)interruptible;
	hos_assert_wait(event, deadline ? deadline : 1);
	return THREAD_WAITING;
}

wait_result_t thread_block(void *continuation)
{
	(void)continuation;
	return hos_block() ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}

int thread_wakeup_prim(event_t event, int one_thread, wait_result_t result)
{
	(void)result;
	return hos_wakeup(event, one_thread) ? 0 : 1;
}

int hk_ticks(void)
{
	return (int)(hos_now_ns() / 1000000ULL);
}

sbintime_t sbinuptime(void)
{
	uint64_t ns = hos_now_ns();

	return (sbintime_t)((ns / 1000000000ULL) << 32) + (sbintime_t)(((ns % 1000000000ULL) << 32) / 1000000000ULL);
}

/* ---- locks ---------------------------------------------------------------------------------------------- */
struct hk_spin {
	void *m;
};

lck_spin_t *lck_spin_alloc_init(lck_grp_t *grp, void *attr)
{
	lck_spin_t *l = hos_calloc(sizeof(*l));

	(void)grp;
	(void)attr;
	if (l != NULL)
		l->m = hos_lock_alloc();
	return l;
}

void lck_spin_free(lck_spin_t *lck, lck_grp_t *grp)
{
	(void)grp;
	if (lck == NULL)
		return;
	hos_lock_free(lck->m);
	hos_free(lck);
}

void lck_spin_lock(lck_spin_t *lck)
{
	hos_lock(lck->m);
}

void lck_spin_unlock(lck_spin_t *lck)
{
	hos_unlock(lck->m);
}

void mtx_init(struct mtx *m, const char *name, const char *type, int opts)
{
	(void)type;
	(void)opts;
	m->lock_object.lo_name = name;
	m->lock_object.lo_impl = hos_lock_alloc();
}

void mtx_destroy(struct mtx *m)
{
	hos_lock_free(m->lock_object.lo_impl);
	m->lock_object.lo_impl = NULL;
}

void mtx_lock(struct mtx *m)
{
	hos_lock(m->lock_object.lo_impl);
}

void mtx_unlock(struct mtx *m)
{
	hos_unlock(m->lock_object.lo_impl);
}

/* bsdcompat nmx_lock.c: release the lock a sleeper holds, reacquire after; only mutexes exist here */
uintptr_t nmx_lock_release(struct lock_object *lo)
{
	hos_unlock(lo->lo_impl);
	return 1;
}

void nmx_lock_reacquire(struct lock_object *lo, uintptr_t how)
{
	(void)how;
	hos_lock(lo->lo_impl);
}

/* ---- the sleepqueue chains need their spin locks: nmx_port_start calls this first (nmx_port.c:36-41) ---- */
int nmx_sleepq_init(void);
static void *hk_console_lock;    /* hk_printf's format table (misc, below) */
static void __attribute__((constructor)) hk_port_start(void)
{
	hk_console_lock = hos_lock_alloc();
	if (nmx_sleepq_init() != 0)
		hos_panic("nmx_sleepq_init");
}

/* ---- XNU kernel threads for NullMoth's taskqueue (nmx_task.c, compiled by kenv_nmx_task.c) ------------- */
/*
 * kernel_thread_start runs the continuation on a detached pthread. The thread gets a record lazily, as a NullMoth
 * thread does (nmx_curthread), and td_xnu names its thread_t. thread_terminate(current_thread()) cannot end a
 * pthread from inside the continuation; the continuation returns right after it, and the trampoline ends.
 */
struct hk_xthread {
	thread_continue_t fn;
	void *arg;
};

static void hk_kthread_main(void *p)
{
	struct hk_xthread *x = p;

	hk_rec_get()->td.td_xnu = x;
	x->fn(x->arg, THREAD_AWAKENED);
	hostkpi_thread_leave();           /* a record the thread used after nmx_thread_exit_cleanup */
}

kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread)
{
	struct hk_xthread *x = hos_calloc(sizeof(*x));

	if (x == NULL)
		return KERN_FAILURE;
	x->fn = continuation;
	x->arg = parameter;
	*new_thread = x;                  /* kept for the process lifetime, as thread_deallocate keeps nothing */
	return hos_spawn(hk_kthread_main, x) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

void thread_set_thread_name(thread_t th, const char *name)
{
	(void)th;
	(void)name;
}

void thread_deallocate(thread_t th)
{
	(void)th;
}

thread_t current_thread(void)
{
	struct hk_rec *r = hos_tls_get();  /* no lazy record: nmx_task.c asks after nmx_thread_exit_cleanup */

	return r != NULL ? r->td.td_xnu : NULL;
}

void thread_terminate(thread_t th)
{
	(void)th;
}

/* bsdcompat nmx_kernel.c: a kernel thread that ends drops its NullMoth thread record */
void nmx_thread_exit_cleanup(void)
{
	hostkpi_thread_leave();
}

/* bsdcompat nmx_lock.c: a callout's lock around its function (mutexes only here) */
void nmx_lock_acquire(struct lock_object *lo, int shared)
{
	(void)shared;
	hos_lock(lo->lo_impl);
}

void nmx_lock_drop(struct lock_object *lo)
{
	hos_unlock(lo->lo_impl);
}

/* LinuxKPI linux_work.c:795-798: the irq_work queue linux_rcu.c's call_rcu cleaner runs on, one thread */
struct taskqueue *linux_irq_work_tq;

void hostkpi_start(void)
{
	linux_irq_work_tq = taskqueue_create_fast("linuxkpi_irq_wq", M_WAITOK, taskqueue_thread_enqueue,
	                                          &linux_irq_work_tq);
	if (linux_irq_work_tq == NULL ||
	    taskqueue_start_threads(&linux_irq_work_tq, 1, PWAIT, "linuxkpi_irq_wq") != 0)
		hos_panic("linuxkpi_irq_wq");
}

/* ---- misc -------------------------------------------------------------------------------------------- */
void kfree(const void *p)
{
	hos_free((void *)(uintptr_t)p);
}

void *kzalloc_hk(size_t n)
{
	return hos_calloc(n);
}

/*
 * Console output with interrupts off. On NullMoth, critical_enter and sched_pin (an RCU/SRCU read section) are
 * nmx_critical_enter, i.e. interrupts off, and XNU's console path refuses console I/O there (RELEASE drops the
 * line, DEVELOPMENT panics). The fake counts every printf format, and how often it ran inside such a section, so
 * the harness can check where the shim prints (E-NMX-RCUPR). Formats are string literals: compared by address.
 */
#define HK_CONSOLE_FORMATS 32
static struct {
	const char *fmt;
	unsigned total, irqoff;
} hk_console[HK_CONSOLE_FORMATS];
static void hk_console_count(const char *fmt)
{
	struct hk_rec *r = hos_tls_get();
	int off = r != NULL && r->crit > 0;

	if (hk_console_lock == NULL)
		return;
	hos_lock(hk_console_lock);
	for (unsigned i = 0; i < HK_CONSOLE_FORMATS; i++) {
		if (hk_console[i].fmt == NULL)
			hk_console[i].fmt = fmt;
		if (hk_console[i].fmt == fmt) {
			hk_console[i].total++;
			hk_console[i].irqoff += off;
			break;
		}
	}
	hos_unlock(hk_console_lock);
}

int hostkpi_console_stat(unsigned i, const char **fmt, unsigned *total, unsigned *irqoff)
{
	int ok;

	hos_lock(hk_console_lock);
	ok = i < HK_CONSOLE_FORMATS && hk_console[i].fmt != NULL;
	if (ok) {
		*fmt = hk_console[i].fmt;
		*total = hk_console[i].total;
		*irqoff = hk_console[i].irqoff;
	}
	hos_unlock(hk_console_lock);
	return ok ? 0 : -1;
}

int hk_printf(const char *fmt, ...)
{
	va_list ap;
	int r;

	hk_console_count(fmt);
	va_start(ap, fmt);
	r = hos_vlog(fmt, ap);
	va_end(ap);
	return r;
}

void tdsignal(struct thread *td, int sig)
{
	(void)td;
	(void)sig;
}

/* LinuxKPI linux_current.c: records the interrupted sleep's errno on the task */
void linux_schedule_save_interrupt_value(struct task_struct *task, int value)
{
	task->bsd_interrupt_value = value;
}
