// SPDX-License-Identifier: MIT
/*
 * #416 E-EXEC-PHASE: xe_exec_ioctl (vendor/linux-6.14/drivers/gpu/drm/xe/xe_exec.c, from xe_exec_fn to the end, with
 * or without the fork edits) and glue/xe/bsxe_exec_phase.c, compiled against doubles of everything the ioctl calls.
 * tools/tests/test_xe_exec_phase.py pastes them in at ACTUAL_EP_DECLS, ACTUAL_EP_SOURCE and ACTUAL_XE_EXEC.
 *
 * Every double appends its name to the call trace and advances the fake clock (mach_absolute_time) by its cost;
 * a double marked "moves" also changes the CPU, as a thread that blocked and woke elsewhere. argv[1] picks the
 * script: ok, retry (drm_gpuvm_exec_lock fails once with -ENOMEM and is retried), no-batch (num_batch_buffer 0),
 * job-err (xe_sched_job_create fails), nomem (validation keeps refusing: drm_gpuvm_exec_lock returns -ENOMEM on
 * every call, as when TTM finds no room for an evicted BO, and xe_vm_validate_should_retry allows three retries
 * before its 1 s deadline passes), nomem-off (the same with bsxe_gpu_stats off, the everyday setting).
 * Output: "rc=<n>", "trace=<names>", then the phase table text.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t ktime_t;
#define __user
#define true 1
#define false 0
#define unlikely(x) (x)
#define GFP_KERNEL 0
#define XE_HW_ENGINE_MAX_INSTANCE 16
#define EXEC_QUEUE_FLAG_VM (1u << 4)
#define SYNC_PARSE_FLAG_EXEC 1
#define SYNC_PARSE_FLAG_LR_MODE 2
#define DRM_EXEC_INTERRUPTIBLE_WAIT 1
#define DMA_RESV_USAGE_KERNEL 0
#define DMA_RESV_USAGE_BOOKKEEP 3
#define XE_IOCTL_DBG(xe, cond) (cond)
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define u64_to_user_ptr(x) ((void *)(uintptr_t)(x))
#define drm_warn(d, ...) trace("drm_warn", 0)

/* ---- the call trace and the clock */
static char trace_buf[8192];
static unsigned long long now_abs = 1000000;
static unsigned int cur_cpu;
static const char *script;
static int exec_lock_fails;
static int retry_budget = -1;   /* retries xe_vm_validate_should_retry still grants; -1 no deadline */

#ifdef TEST_EXEC_DEADLINE
/* A TT placement walk takes 480 ms in this scenario. With Linux's 20 ms
 * backoff the third refusal lands exactly on the first refusal's deadline. */
static ktime_t validation_ms;
static unsigned sleeps;
#endif

static unsigned long long cost_of(const char *n, int *moves)
{
	*moves = 0;
	if (!strcmp(n, "down_read_interruptible")) { *moves = 1; return 3000000; }   /* blocked 3 ms */
	if (!strcmp(n, "drm_gpuvm_exec_lock")) return 800000;
	if (!strcmp(n, "drm_exec_fini")) return 400000;
	if (!strcmp(n, "xe_sched_job_create")) return 50000;
	if (!strcmp(n, "xe_sched_job_push")) return 30000;
	if (!strcmp(n, "xe_hw_engine_group_get_mode")) return 7000;
	return 1000;
}

static void trace(const char *n, int add)
{
	int moves;
	strcat(trace_buf, n);
	strcat(trace_buf, ",");
	if (add) {
		now_abs += cost_of(n, &moves);
		if (moves)
			cur_cpu = (cur_cpu + 1) % 8;
	}
}
#define T() trace(__func__, 1)

int bsxe_gpu_stats = 1;
static unsigned clock_reads, cpu_reads;
uint64_t mach_absolute_time(void) { clock_reads++; return now_abs; }
void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }
int nmx_curcpu(void) { cpu_reads++; return (int)cur_cpu; }
/* The submitting process, as XNU's proc_selfpid and proc_selfname name the ioctl's thread. */
static int self_pid = 201;
int proc_selfpid(void) { return self_pid; }
void proc_selfname(char *buf, int size) { snprintf(buf, (size_t)size, "proc%d-with-a-long-name", self_pid); }

/* ---- types */
struct drm_device { int x; };
struct drm_file { void *driver_priv; };
struct xe_file { int x; };
struct spinlock { int held; };
struct xe_device { struct drm_device drm; struct { struct spinlock lru_lock; } ttm; };
struct rw_semaphore { int readers; int writer; };
struct dma_fence { int x; };
struct dma_resv { int x; };
struct drm_gpuvm { struct dma_resv *r_obj; };
struct drm_exec { int locked; };
struct drm_gpuvm_exec {
	struct drm_exec exec;
	unsigned int flags;
	struct drm_gpuvm *vm;
	unsigned int num_fences;
	struct { int (*fn)(struct drm_gpuvm_exec *); void *priv; } extra;
};
struct ttm_lru_bulk_move { int x; };
struct xe_vm {
	struct drm_gpuvm gpuvm;
	struct rw_semaphore lock;
	struct { struct rw_semaphore notifier_lock; } userptr;
	struct ttm_lru_bulk_move lru_bulk_move;
};
struct xe_hw_engine_group { int x; };
struct xe_hw_engine { struct xe_hw_engine_group *hw_engine_group; };
struct xe_exec_queue;
struct xe_exec_queue_ops { int (*reset_status)(struct xe_exec_queue *); };
struct xe_sched_job;
struct xe_ring_ops { void (*emit_job)(struct xe_sched_job *); };
struct xe_exec_queue {
	unsigned int flags, width;
	const struct xe_exec_queue_ops *ops;
	const struct xe_ring_ops *ring_ops;
	struct xe_vm *vm;
	struct xe_hw_engine *hwe;
};
struct drm_sched_fence { struct dma_fence finished; };
struct xe_sched_job { struct { struct drm_sched_fence *s_fence; } drm; };
struct drm_xe_sync { u32 type; };
struct xe_sync_entry { int x; };
struct drm_xe_exec {
	u64 extensions;
	u32 exec_queue_id, num_syncs;
	u64 syncs, address;
	u16 num_batch_buffer;
	u16 pad[3];
	u64 reserved[2];
};
enum xe_hw_engine_group_execution_mode { EXEC_MODE_LR, EXEC_MODE_DMA_FENCE };

static struct xe_device the_xe;
static struct xe_file the_xef;
static struct xe_vm the_vm;
static struct xe_hw_engine_group the_group;
static struct xe_hw_engine the_hwe = { &the_group };
static int reset_status(struct xe_exec_queue *q) { (void)q; T(); return 0; }
static const struct xe_exec_queue_ops the_ops = { reset_status };
static const struct xe_ring_ops the_ring_ops = { NULL };
static struct xe_exec_queue the_q = { 0, 1, &the_ops, &the_ring_ops, &the_vm, &the_hwe };
static struct drm_sched_fence the_sf;
static struct xe_sched_job the_job = { { &the_sf } };

static struct xe_device *to_xe_device(struct drm_device *d) { (void)d; return &the_xe; }
static struct xe_file *to_xe_file(struct drm_file *f) { (void)f; return &the_xef; }

/* ---- doubles of the ioctl's callees, in the order 6.14 calls them */
static struct xe_exec_queue *xe_exec_queue_lookup(struct xe_file *f, u32 id) { (void)f; (void)id; T(); return &the_q; }
static void *kcalloc(size_t n, size_t s, int g) { (void)g; T(); return calloc(n, s); }
static void kfree(void *p) { T(); free(p); }
static bool xe_vm_in_lr_mode(struct xe_vm *vm) { (void)vm; return false; }
static int xe_sync_entry_parse(struct xe_device *x, struct xe_file *f, struct xe_sync_entry *e,
			       struct drm_xe_sync __user *u, unsigned int fl)
{ (void)x; (void)f; (void)e; (void)u; (void)fl; T(); return 0; }
static bool xe_sync_is_ufence(struct xe_sync_entry *e) { (void)e; return false; }
static bool xe_exec_queue_is_parallel(struct xe_exec_queue *q) { (void)q; return false; }
static unsigned long __copy_from_user(void *d, const void *s, unsigned long n) { (void)d; (void)s; (void)n; T(); return 0; }
static enum xe_hw_engine_group_execution_mode xe_hw_engine_group_find_exec_mode(struct xe_exec_queue *q)
{ (void)q; T(); return EXEC_MODE_DMA_FENCE; }
static int xe_hw_engine_group_get_mode(struct xe_hw_engine_group *g, enum xe_hw_engine_group_execution_mode m,
				       enum xe_hw_engine_group_execution_mode *p)
{ (void)g; *p = m; T(); return 0; }
static void xe_hw_engine_group_put(struct xe_hw_engine_group *g) { (void)g; T(); }
static bool xe_vm_userptr_check_repin(struct xe_vm *vm) { (void)vm; T(); return false; }
static int down_write_killable(struct rw_semaphore *s) { s->writer = 1; T(); return 0; }
static int down_read_interruptible(struct rw_semaphore *s)
{
	s->readers++;
	if (s == &the_vm.lock) { T(); return 0; }
	trace("down_read_interruptible(notifier)", 0); now_abs += 2000;
	return 0;
}
static void up_read(struct rw_semaphore *s) { assert(s->readers > 0); s->readers--; T(); }
static int xe_vm_userptr_pin(struct xe_vm *vm) { (void)vm; T(); return 0; }
static void downgrade_write(struct rw_semaphore *s) { s->writer = 0; s->readers++; T(); }
static int xe_vm_lock(struct xe_vm *vm, bool i) { (void)vm; (void)i; T(); return 0; }
static void xe_vm_unlock(struct xe_vm *vm) { (void)vm; T(); }
static struct dma_fence the_in_fence;
static struct dma_fence *xe_sync_in_fence_get(struct xe_sync_entry *s, int n, struct xe_exec_queue *q,
					      struct xe_vm *vm)
{ (void)s; (void)n; (void)q; (void)vm; T(); return &the_in_fence; }
static void xe_sync_entry_signal(struct xe_sync_entry *s, struct dma_fence *f) { (void)s; (void)f; T(); }
static void xe_exec_queue_last_fence_set(struct xe_exec_queue *q, struct xe_vm *vm, struct dma_fence *f)
{ (void)q; (void)vm; (void)f; T(); }
static void dma_fence_put(struct dma_fence *f) { (void)f; T(); }
static void drm_exec_init(struct drm_exec *e, unsigned int f, unsigned int n) { (void)e; (void)f; (void)n; T(); }
static int drm_gpuvm_exec_lock(struct drm_gpuvm_exec *e)
{
	(void)e; T();
	if (exec_lock_fails > 0) {
		exec_lock_fails--;
#ifdef TEST_EXEC_DEADLINE
		validation_ms += 480;
#endif
		return -ENOMEM;
	}
	return 0;
}
#ifdef TEST_EXEC_DEADLINE
static ktime_t ktime_get(void) { return validation_ms; }
static ktime_t ktime_add_ms(ktime_t t, unsigned ms) { return t + ms; }
static bool ktime_before(ktime_t a, ktime_t b) { return a < b; }
static void msleep(unsigned ms) { assert(ms == 20); sleeps++; validation_ms += ms; }
#include "xe_vm_retry.inc"
#else
static bool xe_vm_validate_should_retry(struct drm_exec *e, int err, ktime_t *end)
{
	(void)e; (void)end; T();
	if (err != -ENOMEM)
		return false;
	return retry_budget < 0 || retry_budget-- > 0;
}
#endif
static int xe_vm_validate_rebind(struct xe_vm *vm, struct drm_exec *e, unsigned int n)
{ (void)vm; (void)e; (void)n; T(); return 0; }
static bool xe_vm_is_closed_or_banned(struct xe_vm *vm) { (void)vm; T(); return false; }
static bool xe_exec_queue_is_lr(struct xe_exec_queue *q) { (void)q; return false; }
static bool xe_exec_queue_ring_full(struct xe_exec_queue *q) { (void)q; T(); return false; }
static struct xe_sched_job *xe_sched_job_create(struct xe_exec_queue *q, u64 *a)
{
	(void)q; (void)a; T();
	return !strcmp(script, "job-err") ? ERR_PTR(-ENOMEM) : &the_job;
}
static struct dma_resv the_resv;
static struct dma_resv *xe_vm_resv(struct xe_vm *vm) { (void)vm; return &the_resv; }
static int xe_sched_job_add_deps(struct xe_sched_job *j, struct dma_resv *r, int u) { (void)j; (void)r; (void)u; T(); return 0; }
static int xe_sync_entry_add_deps(struct xe_sync_entry *s, struct xe_sched_job *j) { (void)s; (void)j; T(); return 0; }
static int xe_sched_job_last_fence_add_dep(struct xe_sched_job *j, struct xe_vm *vm) { (void)j; (void)vm; T(); return 0; }
static int __xe_vm_userptr_needs_repin(struct xe_vm *vm) { (void)vm; T(); return 0; }
static void xe_sched_job_arm(struct xe_sched_job *j) { (void)j; T(); }
static void drm_gpuvm_resv_add_fence(struct drm_gpuvm *g, struct drm_exec *e, struct dma_fence *f, int a, int b)
{ (void)g; (void)e; (void)f; (void)a; (void)b; T(); }
static void xe_sched_job_init_user_fence(struct xe_sched_job *j, struct xe_sync_entry *s) { (void)j; (void)s; T(); }
static void xe_sched_job_push(struct xe_sched_job *j) { (void)j; T(); }
static void xe_vm_reactivate_rebind(struct xe_vm *vm) { (void)vm; T(); }
static void spin_lock(struct spinlock *l) { l->held = 1; T(); }
static void spin_unlock(struct spinlock *l) { l->held = 0; T(); }
static void ttm_lru_bulk_move_tail(struct ttm_lru_bulk_move *b) { (void)b; T(); }
static void xe_hw_engine_group_resume_faulting_lr_jobs(struct xe_hw_engine_group *g) { (void)g; T(); }
static void xe_sched_job_put(struct xe_sched_job *j) { (void)j; T(); }
static void drm_exec_fini(struct drm_exec *e) { (void)e; T(); }
static void xe_sync_entry_cleanup(struct xe_sync_entry *s) { (void)s; T(); }
static void xe_exec_queue_put(struct xe_exec_queue *q) { (void)q; T(); }

// ACTUAL_EP_DECLS

// ACTUAL_EP_SOURCE

// ACTUAL_XE_EXEC

#ifdef EDITED
/* bsxe_ep_end's per-process count (ep_cl_count) and its reader, after main's one xe_exec_ioctl from pid 201: the
 * rows a standby snapshot would carry. The processes are the ones a display-sleep interval sees: one that keeps
 * submitting, more processes than there are rows, and a new interval starting while old rows are still there. */
static void client_counts(void)
{
	struct bsxe_ep_client c[BSXE_EP_CLIENTS];
	unsigned long long last;
	unsigned int other, i;

	/* main's call came with no standby interval running, as every call of an everyday session does: it is not
	 * counted, with or without bigsurf-gpu-stats. */
	bsxe_ep_clients_copy(c, &other, &last);
	assert(!c[0].pid && !c[0].calls && !other && !last);
	if (!bsxe_gpu_stats)
		return;

	/* A standby interval begins and pid 201 submits through the whole ioctl. */
	bsxe_ep_clients_begin();
	{
		struct drm_file file = { 0 };
		struct drm_xe_exec args = { 0 };
		static struct drm_xe_sync user_syncs[2];

		args.num_syncs = 2;
		args.syncs = (uintptr_t)user_syncs;
		args.num_batch_buffer = 1;
		assert(xe_exec_ioctl(&the_xe.drm, &args, &file) == 0);
	}
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 201 && c[0].calls == 1 && !strcmp(c[0].comm, "proc201-with-a-") && !c[1].pid && !other);
	assert(last == now_abs);  /* the call's last mark; the double's clock is in nanoseconds */

	/* The same process again, then seven more: six rows, in the order of the first call, and two in `other`. */
	ep_cl_count(now_abs + 5);
	for (self_pid = 300; self_pid < 307; self_pid++)
		ep_cl_count(now_abs + 10);
	ep_cl_count(now_abs + 20);  /* pid 307 */
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 201 && c[0].calls == 2);
	for (i = 1; i < BSXE_EP_CLIENTS; i++)
		assert(c[i].pid == 299 + i && c[i].calls == 1 && c[i].comm[BSXE_EP_COMM - 1] == 0);
	assert(other == 3 && last == now_abs + 20);

	/* A new interval: every row is free again without having been written, and the first caller takes row 0. */
	bsxe_ep_clients_begin();
	bsxe_ep_clients_copy(c, &other, &last);
	for (i = 0; i < BSXE_EP_CLIENTS; i++)
		assert(!c[i].pid && !c[i].calls && !c[i].comm[0]);
	assert(!other && last == now_abs + 20);
	self_pid = 99999;  /* XNU's PID_MAX */
	ep_cl_count(now_abs + 30);
	ep_cl_count(now_abs + 31);
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 99999 && c[0].calls == 2 && !strcmp(c[0].comm, "proc99999-with-") && !c[1].pid && !other);

	/* A call that read the period before the new interval began finds newer rows and is not counted. */
	assert(ep_cl_add(&ep_cl_word[0], ep_cl_key(ep_cl_begins - 1, 201)) == 0);
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 99999 && c[0].calls == 2);

	/* The count stops at its 20 bits and does not run into the pid. */
	ep_cl_word[0] = ep_cl_key(ep_cl_begins, 99999) | (EP_CL_CALLS - 1);
	ep_cl_count(now_abs + 40);
	ep_cl_count(now_abs + 41);
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 99999 && c[0].calls == 1048575);

	/* The 24-bit period wraps: rows of the period before the wrap are free in the one after it. */
	for (i = 0; i <= BSXE_EP_CLIENTS; i++)
		ep_cl_word[i] = ep_cl_key(0xfffffe, 0);
	ep_cl_begins = 0xffffff;
	self_pid = 400;
	ep_cl_count(now_abs + 50);
	bsxe_ep_clients_begin();
	self_pid = 401;
	ep_cl_count(now_abs + 51);
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 401 && c[0].calls == 1 && !c[1].pid);

	/* The interval gives the GT back: its rows stay readable and the session's calls are not added. */
	bsxe_ep_clients_end();
	ep_cl_count(now_abs + 60);
	bsxe_ep_clients_copy(c, &other, &last);
	assert(c[0].pid == 401 && c[0].calls == 1 && last == now_abs + 51);
}
#endif

int main(int argc, char **argv)
{
	static char table[4096];
	struct drm_file file = { 0 };
	struct drm_xe_exec args = { 0 };

	assert(argc == 2);
	bsxe_gpu_stats = strcmp(argv[1], "off") && strcmp(argv[1], "nomem-off");
	script = !strcmp(argv[1], "nomem-off") ? "nomem" : bsxe_gpu_stats ? argv[1] : "ok";
	static struct drm_xe_sync user_syncs[2];
	args.num_syncs = 2;
	args.syncs = (uintptr_t)user_syncs;
	args.num_batch_buffer = strcmp(script, "no-batch") ? 1 : 0;
#ifdef TEST_EXEC_DEADLINE
	/* A fourth refusal is available so resetting the deadline or retrying at
	 * equality makes the real ioctl consume one attempt too many. */
	exec_lock_fails = 4;
	assert(xe_exec_ioctl(&the_xe.drm, &args, &file) == -ENOMEM);
	assert(exec_lock_fails == 1 && sleeps == 2);
	assert(!strstr(trace_buf, "xe_sched_job_create,"));
	assert(!strstr(trace_buf, "xe_sync_entry_signal,"));
	assert(!strstr(trace_buf, "drm_gpuvm_resv_add_fence,"));
	assert(the_vm.lock.readers == 0 && the_vm.userptr.notifier_lock.readers == 0);

	/* Reclaim frees TT space. Resubmitting the same buffers and syncs on
	 * the original queue reaches the scheduler. */
	exec_lock_fails = 0;
	assert(xe_exec_ioctl(&the_xe.drm, &args, &file) == 0);
	assert(strstr(trace_buf, "xe_sched_job_push,"));
	assert(strstr(trace_buf, "xe_sync_entry_signal,"));
	return 0;
#endif
	if (!strcmp(script, "retry"))
		exec_lock_fails = 1;
	if (!strcmp(script, "nomem")) {
		exec_lock_fails = 1 << 20;
		retry_budget = 3;
	}
	int rc = xe_exec_ioctl(&the_xe.drm, &args, &file);
	printf("rc=%d\ntrace=%s\nelapsed=%llu\n", rc, trace_buf, now_abs - 1000000);
	assert(the_vm.lock.readers == 0 && the_vm.userptr.notifier_lock.readers == 0);
#ifdef EDITED
	assert(bsxe_gpu_stats ? clock_reads && cpu_reads : !clock_reads && !cpu_reads);
	assert(bsxe_ep_format(table, sizeof(table), NULL, 0) > 0);
	printf("%s\n", table);
	if (!strcmp(script, "ok"))  /* with and without bigsurf-gpu-stats; the other scripts make the ioctl fail */
		client_counts();
#else
	(void)table;
#endif
	return 0;
}
