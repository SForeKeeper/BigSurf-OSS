// SPDX-License-Identifier: MIT
/*
 * #105 N4: a job timeout names the process that owns the queue. Compiled as they are: the fork-edited xe_file_open
 * (xe_device.c, E-NM-3: the owner from the opening BSD process), and glue/xe/bsxe_tdr.c's bsxe_file_owner,
 * bsxe_tdr_owner, bsxe_tdr_report (the what=job-timeout line) and bsxe_tdr_verdict, against doubles of the xe
 * structures, the register reads and the shim's current process. tools/tests/test_xe_tdr_owner.py replaces the
 * ACTUAL_* lines.
 *
 * Usage: tdr-owner-tests <pid> <comm> <queues before> <jobs armed> <timed-out job nr>; opens a file as that process,
 * creates the queues (the last one times out), and prints the ring lines of one TDR that bans the queue.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
#include <sys/types.h>
#define GFP_KERNEL 0
#define ENOMEM 12
#define MAXCOMLEN 16
#define XE_FENCE_INITIAL_SEQNO (-127)
#define XA_FLAGS_ALLOC1 0

/* the shim's process record (bsdcompat sys/proc.h) and curproc (nmx_curproc) */
struct proc { pid_t p_pid; char p_comm[MAXCOMLEN + 1]; };
static struct proc fake_proc;
#define curproc (&fake_proc)

static char *kstrdup(const char *s, int gfp) { (void)gfp; return strdup(s); }
static void *kzalloc(size_t n, int gfp) { (void)gfp; return calloc(1, n); }
static void kfree(void *p) { free(p); }
static size_t strscpy(char *d, const char *s, size_t n)
{
	size_t l = strlen(s);
	if (l >= n)
		l = n - 1;
	memcpy(d, s, l);
	d[l] = 0;
	return l;
}

/* an xarray double: slots 1.. (XA_FLAGS_ALLOC1) */
struct xarray { void *slot[64]; };
#define xa_init_flags(xa, f) memset((xa), 0, sizeof(*(xa)))
#define xa_for_each(xa, idx, e) \
	for ((idx) = 1; (idx) < 64; (idx)++) if (((e) = (xa)->slot[idx]) != NULL)
struct mutex { int x; };
#define mutex_init(m) ((void)(m))
struct kref { int r; };
#define kref_init(k) ((k)->r = 1)

struct task_struct { pid_t pid; char comm[MAXCOMLEN + 1]; };
#define PIDTYPE_PID 0
/* drm-kmod's drm_file.pid on this port: the opening thread's id; xe_file_open must not resolve it */
static struct task_struct *get_pid_task(pid_t pid, int type) { (void)pid; (void)type; abort(); }
static void put_task_struct(struct task_struct *t) { (void)t; }
#define rcu_access_pointer(p) (p)

struct drm_device { int x; };
struct drm_file { pid_t pid; void *driver_priv; };
struct xe_drm_client { int x; };
static struct xe_drm_client the_client;
static struct xe_drm_client *xe_drm_client_alloc(void) { return &the_client; }
#define BSXE_D2_ONLY(...) __VA_ARGS__
static void bsxe_cnt_xe_file(int d) { (void)d; }
struct xe_file;
void bsxe_file_owner(struct xe_file *xef);	/* bsxe_hooks.h */

struct xe_lrc { struct { u32 next_seqno; } fence_ctx; struct { u32 tail; } ring; u32 seqno, start_seqno, head; };
struct xe_hw_engine { const char *name; int domain; };
struct xe_guc_ct_buffer { struct { u32 tail, head; } info; int desc; };
struct xe_guc_ct { int state; u32 g2h_outstanding; struct { struct xe_guc_ct_buffer h2g, g2h; } ctbs; };
struct xe_device;
struct xe_gt { struct { unsigned id; } info; struct { struct { struct xe_guc_ct ct; } guc; } uc; struct xe_device *xe; };
struct xe_device { struct { int probe_display; } info; struct { int mode; } wedged; struct xe_gt gt; };
struct xe_file {
	struct xe_device *xe;
	struct drm_file *drm;
	struct xe_drm_client *client;
	struct { struct mutex lock; struct xarray xa; } vm, exec_queue;
	struct kref refcount;
	char *process_name;
	pid_t pid;
};
struct xe_vm { struct xe_file *xef; };
typedef struct { int counter; } atomic_t;
#define atomic_read(a) ((a)->counter)
struct xe_guc_exec_queue { u32 id; atomic_t state; };
struct xe_exec_queue {
	struct xe_gt *gt; struct xe_hw_engine *hwe; struct xe_guc_exec_queue *guc; struct xe_vm *vm;
	unsigned long flags; u32 width; struct xe_lrc *lrc[1];
};
struct xe_sched_job { u32 lrc_seqno; int started; };

static struct xe_device *to_xe_device(struct drm_device *d) { (void)d; static struct xe_device xe; return &xe; }
static struct xe_device *gt_to_xe(struct xe_gt *gt) { return gt->xe; }

/* register and memory reads: fixed values */
#define XE_REG(x) (x)
#define RING_HEAD(b) 0x34
#define RING_TAIL(b) 0x30
#define RING_ACTHD(b) 0x74
#define RING_EIR(b) 0xb0
#define RING_MI_MODE(b) 0x9c
#define XE_GUC_CT_STATE_ENABLED 3
static int gt_to_fw(struct xe_gt *gt) { (void)gt; return 0; }
static unsigned xe_force_wake_get(int fw, int d) { (void)fw; return (unsigned)d; }
static int xe_force_wake_ref_has_domain(unsigned r, int d) { (void)r; (void)d; return 1; }
static void xe_force_wake_put(int fw, unsigned r) { (void)fw; (void)r; }
static u32 xe_hw_engine_mmio_read32(struct xe_hw_engine *h, u32 reg)
{
	(void)h;
	return reg == 0x74 ? 0x3fffc2d8 : reg == 0x34 ? 0x68c : reg == 0x30 ? 0x6c8 : reg == 0x9c ? 0x1000 : 0;
}
static int xe_root_tile_mmio(struct xe_device *xe) { (void)xe; return 0; }
static u32 xe_mmio_read32(int m, u32 reg) { (void)m; (void)reg; return 0; }
#define xe_map_rd_field(xe, map, off, type, field) ((void)(xe), (void)(map), 0x2c4u)
static int bsxe_irq_counters(unsigned long long *d, unsigned *v) { *d = 11285; *v = 1; return 0; }
static u32 xe_sched_job_lrc_seqno(struct xe_sched_job *j) { return j->lrc_seqno; }
static int xe_sched_job_started(struct xe_sched_job *j) { return j->started; }
static int xe_sched_job_completed(struct xe_sched_job *j) { (void)j; return 0; }
static int xe_lrc_seqno(struct xe_lrc *l) { return (int)l->seqno; }
static int xe_lrc_start_seqno(struct xe_lrc *l) { return (int)l->start_seqno; }
static u32 xe_lrc_ring_head(struct xe_lrc *l) { return l->head; }
static u32 xe_lrc_ctx_timestamp(struct xe_lrc *l) { (void)l; return 0x2e09; }
static u32 xe_lrc_ctx_job_timestamp(struct xe_lrc *l) { (void)l; return 0x2e09; }

/* linux/jiffies.h on this port: hz 1000. The flood mode moves the clock as runW's loop did. */
static unsigned long fake_jiffies = 5000;
#define jiffies fake_jiffies
static unsigned long msecs_to_jiffies(unsigned long ms) { return ms; }
static unsigned int jiffies_to_msecs(unsigned long j) { return (unsigned int)j; }
/* bsxe_hooks.h: the v1 log clock; the same counter as jiffies here (the port starts it later on the Surface) */
static unsigned long long bsxe_log_now_ms(void) { return fake_jiffies; }
static unsigned long ring_lines;

/* the ring: bsxe_log_v1 prints what LogLine would carry ("ev=step rc=0 <pairs>"); a value with a blank fails */
static void bsxe_log_v1(const char *ev, int rc, const char *pairs)
{
	const char *p = pairs;
	while (*p) {
		const char *tok = p;
		while (*p && *p != ' ')
			p++;
		const char *eq = memchr(tok, '=', (size_t)(p - tok));
		if (!eq || eq == tok || memchr(eq + 1, '=', (size_t)(p - eq - 1))) {
			fprintf(stderr, "bad pair in: %s\n", pairs);
			exit(3);
		}
		while (*p == ' ')
			p++;
	}
	ring_lines++;
	printf("ev=%s rc=%d %s\n", ev, rc, pairs);
}

/* glue/xe/bsxe_tdr_capture.c, tested on its own (TdrCaptureTests.c) */
static void bsxe_tdr_capture_begin(struct xe_exec_queue *q, struct xe_sched_job *job, const char *owner)
{
	(void)q; (void)job; (void)owner;
}
static void bsxe_tdr_capture_decide(struct xe_exec_queue *q, const char *verdict) { (void)q; (void)verdict; }

// ACTUAL_FILE_OPEN

// ACTUAL_OWNER_AND_REPORT

// ACTUAL_VERDICT

int main(int argc, char **argv)
{
	if (argc != 6 && argc != 7)
		return 2;
	const int flood = argc == 7 ? atoi(argv[6]) : 0;	/* TDR invocations, one every 25 us (runW) */
	fake_proc.p_pid = atoi(argv[1]);
	strscpy(fake_proc.p_comm, argv[2], sizeof(fake_proc.p_comm));
	const int before = atoi(argv[3]);
	const u32 jobs = (u32)atoi(argv[4]), nr = (u32)atoi(argv[5]);

	struct drm_device dev;
	struct drm_file file = { .pid = 8155 };	/* the thread id drm-kmod stores */
	if (xe_file_open(&dev, &file) != 0)
		return 4;
	struct xe_file *xef = file.driver_priv;
	struct xe_device *xe = xef->xe;
	xe->gt.xe = xe;
	xe->wedged.mode = 1;
	xe->gt.uc.guc.ct.state = XE_GUC_CT_STATE_ENABLED;

	static struct xe_exec_queue queues[8];
	static struct xe_guc_exec_queue gucs[8];
	static struct xe_lrc lrcs[8];
	struct xe_hw_engine rcs = { "rcs0", 1 };
	struct xe_vm vm = { xef };
	for (int i = 0; i <= before; i++) {
		queues[i] = (struct xe_exec_queue){ &xe->gt, &rcs, &gucs[i], &vm, 0, 1, { &lrcs[i] } };
		gucs[i].id = 60 + (u32)i;
		lrcs[i].fence_ctx.next_seqno = (u32)XE_FENCE_INITIAL_SEQNO + (i == before ? jobs : 3);
		xef->exec_queue.xa.slot[i + 1] = &queues[i];
	}
	struct xe_exec_queue *q = &queues[before];
	struct xe_sched_job job = { (u32)XE_FENCE_INITIAL_SEQNO + nr - 1, 1 };
	q->lrc[0]->seqno = job.lrc_seqno - 1;
	q->lrc[0]->start_seqno = job.lrc_seqno;
	gucs[before].state.counter = 3;

	if (flood) {
		/* runW: the same queue's TDR every ~25 us, a state line and a ban-gt-reset verdict each time */
		for (int i = 0; i < flood; i++) {
			bsxe_tdr_report(q, &job);
			bsxe_tdr_verdict(q, "ban-gt-reset", 1);
			if (i % 40 == 39)
				fake_jiffies++;
			if (i == 0)
				q->lrc[0]->seqno = job.lrc_seqno;	/* later lines differ from the first one */
		}
		char first[800];
		bsxe_tdr_first_copy(first, sizeof(first));
		printf("summary invocations=%d ring-lines=%lu elapsed-ms=%lu\nfirst %s\n", flood, ring_lines,
		       fake_jiffies - 5000, first);
		free(xef->process_name);
		free(xef);
		return 0;
	}
	char none[8];
	if (bsxe_tdr_first_copy(none, sizeof(none)) != 0)
		return 5;
	bsxe_tdr_report(q, &job);
	bsxe_tdr_verdict(q, "ban", 1);

	/* a kernel queue (no vm): no owner */
	struct xe_exec_queue kq = *q;
	kq.vm = NULL;
	bsxe_tdr_verdict(&kq, "gt-reset", 0);
	free(xef->process_name);
	free(xef);
	return 0;
}
