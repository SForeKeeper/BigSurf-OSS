// SPDX-License-Identifier: MIT
/*
 * #880: how long the BO calls a frame can reach take, by cause, read as text through debug.bigsurfxe_waits
 * (glue/xnu/service/ServiceSysctl.cpp; debug.bigsurfxe_waits_reset=1 zeroes it). Fork edits E-BO-WAIT time one
 * span each: a lock or fence wait, or a whole call.
 *
 * A span is one mach_absolute_time before and one after; bsxe_wt_add puts it in its row with relaxed atomics: no
 * allocation, no lock. Rows (bsxe_hooks.h):
 *   create            xe_gem_create_ioctl from the VM lookup to its return
 *   create-vm-resv    its xe_vm_lock (the VM's reservation object)
 *   map               nmx_mmap from its mmap_sem request to the mapping in the task (a map that succeeded)
 *   map-mmap-sem      its down_write(mmap_sem)
 *   map-resv          ttm_bo_vm_reserve in xe_gem_fault, once per fault of the map's two passes
 *   map-kernel-fence  ttm_bo_vm_fault_idle's wait on a kernel fence, only a fault that waits
 *   map-user          nmx_xnu_map_user (the mapping into the task's address space)
 *   bind              xe_vm_bind_ioctl while it holds vm->lock
 *   bind-vm-lock      its down_write_killable(vm->lock)
 *   kernel-sa         drm_suballoc_new for a kernel batch or for a bind job's page-table slots
 *   free-pages        xe_ttm_tt_unpopulate: a BO's pages back to TTM's pool or the page pool
 *   pool-grow         a 2 MB chunk from xnu for the page pool
 * The header counts xe_migrate_clear calls from xe_bo_move by the BO's CPU caching, and the pages free-pages gave
 * back.
 */
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/dma-resv.h>

uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);

/* Only the ordinary TTM kernel-fence waits >=1 ms get caller stamps. Producers never wait for
 * another writer or a reader. Serial and dropped are boot-lifetime, independent of counter resets. */
void *bsxe_wait_thread(void) __asm("_current_thread");
uint64_t bsxe_wait_tid(void *thread) __asm("_thread_tid");
int proc_selfpid(void);

#define WT_FENCE_SLOTS 16
struct wt_fence_event { unsigned long long begin, end, tid, bytes; int pid, caching, shared, mem_type; struct bsxe_fault_fence fence; };
static struct {
	unsigned long long written;
	struct wt_fence_event events[WT_FENCE_SLOTS];
} wt_fences;
static int wt_fence_busy;
static unsigned long long wt_fence_dropped;

static void wt_fence_record(struct wt_fence_event event)
{
	event.tid = bsxe_wait_tid(bsxe_wait_thread());
	event.pid = proc_selfpid();
	if (__atomic_exchange_n(&wt_fence_busy, 1, __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&wt_fence_dropped, 1, __ATOMIC_RELAXED);
		return;
	}
	wt_fences.events[wt_fences.written++ % WT_FENCE_SLOTS] = event;
	__atomic_store_n(&wt_fence_busy, 0, __ATOMIC_RELEASE);
}

struct bsxe_wt_row {
	unsigned long long count, total_ns, max_ns, over_1ms, over_8ms;
};

static struct bsxe_wt_row wt_rows[BSXE_WT_ROWS];
static unsigned long long wt_clears[2], wt_freed_pages;

static const char *const wt_names[BSXE_WT_ROWS] = {
	"create", "create-vm-resv", "map", "map-mmap-sem", "map-resv", "map-kernel-fence", "map-user",
	"bind", "bind-vm-lock", "kernel-sa", "free-pages", "pool-grow",
};

unsigned long long bsxe_wt_now(void)
{
	return bsxe_gpu_stats ? mach_absolute_time() : 0;
}

static void wt_add(int row, unsigned long long ns)
{
	struct bsxe_wt_row *r = &wt_rows[row];
	unsigned long long old = __atomic_load_n(&r->max_ns, __ATOMIC_RELAXED);
	__atomic_fetch_add(&r->count, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&r->total_ns, ns, __ATOMIC_RELAXED);
	if (ns >= 1000000)
		__atomic_fetch_add(&r->over_1ms, 1, __ATOMIC_RELAXED);
	if (ns >= 8000000)
		__atomic_fetch_add(&r->over_8ms, 1, __ATOMIC_RELAXED);
	while (ns > old && !__atomic_compare_exchange_n(&r->max_ns, &old, ns, true, __ATOMIC_RELAXED,
						       __ATOMIC_RELAXED))
		;
}

void bsxe_wt_add(int row, unsigned long long t0)
{
	uint64_t ns;
	if (!bsxe_gpu_stats)
		return;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	wt_add(row, ns);
}

/* the callers outside xe (the shim's mmap and page pool, TTM's fault) name their row by function */
void bsxe_wt_map(unsigned long long t0) { bsxe_wt_add(BSXE_WT_MAP, t0); }
void bsxe_wt_map_sem(unsigned long long t0) { bsxe_wt_add(BSXE_WT_MAP_SEM, t0); }
void bsxe_wt_map_kfence(unsigned long long t0, const struct bsxe_fault_fence *f, unsigned long long bytes,
                        int caching, int shared, int mem_type)
{
	uint64_t ns, end = mach_absolute_time();
	absolutetime_to_nanoseconds(end - t0, &ns);
	if (ns >= 1000000)
		wt_fence_record((struct wt_fence_event){ .begin=t0, .end=end, .bytes=bytes, .caching=caching,
			.shared=shared, .mem_type=mem_type, .fence=*f });
	wt_add(BSXE_WT_MAP_KFENCE, ns);
}
void bsxe_wt_map_user(unsigned long long t0) { bsxe_wt_add(BSXE_WT_MAP_USER, t0); }
void bsxe_wt_pool_grow(unsigned long long t0) { bsxe_wt_add(BSXE_WT_POOL_GROW, t0); }

void bsxe_wt_clear(int wb)
{
	__atomic_fetch_add(&wt_clears[wb != 0], 1, __ATOMIC_RELAXED);
}

void bsxe_wt_freed(unsigned long pages)
{
	__atomic_fetch_add(&wt_freed_pages, pages, __ATOMIC_RELAXED);
}

void bsxe_wt_read(int row, unsigned long long out[5])
{
	const struct bsxe_wt_row *r = &wt_rows[row];

	out[0] = __atomic_load_n(&r->count, __ATOMIC_RELAXED);
	out[1] = __atomic_load_n(&r->total_ns, __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&r->max_ns, __ATOMIC_RELAXED);
	out[3] = __atomic_load_n(&r->over_1ms, __ATOMIC_RELAXED);
	out[4] = __atomic_load_n(&r->over_8ms, __ATOMIC_RELAXED);
}

void bsxe_wt_head(unsigned long long out[3])
{
	out[0] = __atomic_load_n(&wt_clears[1], __ATOMIC_RELAXED);
	out[1] = __atomic_load_n(&wt_clears[0], __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&wt_freed_pages, __ATOMIC_RELAXED);
}

void bsxe_wt_reset(void)
{
	unsigned int i;

	for (i = 0; i < BSXE_WT_ROWS; i++) {
		struct bsxe_wt_row *r = &wt_rows[i];

		__atomic_store_n(&r->count, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->total_ns, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->max_ns, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->over_1ms, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&r->over_8ms, 0, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&wt_clears[0], 0, __ATOMIC_RELAXED);
	__atomic_store_n(&wt_clears[1], 0, __ATOMIC_RELAXED);
	__atomic_store_n(&wt_freed_pages, 0, __ATOMIC_RELAXED);
}

/* One header line, then one line per row: name count total-ns max-ns over-1ms over-8ms. */
unsigned long bsxe_wt_snapshot_size(void)
{
	return sizeof(wt_fences);
}

int bsxe_wt_format(char *buf, unsigned long size, void *snapshot)
{
	unsigned long long v[5];
	unsigned long n;
	unsigned int i;
	int w;

	bsxe_wt_head(v);
	w = snprintf(buf, size, "clears-wb=%llu clears-other=%llu freed-pages=%llu", v[0], v[1], v[2]);
	if (w < 0 || (unsigned long)w >= size)
		return -1;
	n = (unsigned long)w;
	for (i = 0; i < BSXE_WT_ROWS; i++) {
		bsxe_wt_read((int)i, v);
		w = snprintf(buf + n, size - n, "\n%s count=%llu total-ns=%llu max-ns=%llu over-1ms=%llu over-8ms=%llu",
			     wt_names[i], v[0], v[1], v[2], v[3], v[4]);
		if (w < 0 || (unsigned long)w >= size - n)
			return -1;
		n += (unsigned long)w;
	}
	/* Snapshot once, then format without holding the gate. A busy snapshot is explicitly incomplete. */
	if (__atomic_exchange_n(&wt_fence_busy, 1, __ATOMIC_ACQUIRE)) {
		w = snprintf(buf + n, size - n, "\nfence-history busy=1");
		return w < 0 || (unsigned long)w >= size - n ? -1 : (int)(n + (unsigned long)w);
	}
	const unsigned long long sample = mach_absolute_time();
	/* The reader owns the aligned snapshot so historical rows do not consume its kernel stack. */
	typeof(wt_fences) *copy = snapshot;
	*copy = wt_fences;
	const unsigned long long dropped = __atomic_load_n(&wt_fence_dropped, __ATOMIC_RELAXED);
	__atomic_store_n(&wt_fence_busy, 0, __ATOMIC_RELEASE);
	w = snprintf(buf + n, size - n, "\nfence-history sample=%llu written=%llu dropped=%llu", sample, copy->written, dropped);
	if (w < 0 || (unsigned long)w >= size - n) return -1;
	n += (unsigned long)w;
	for (unsigned long long k = copy->written > WT_FENCE_SLOTS ? copy->written - WT_FENCE_SLOTS : 0;
	     k < copy->written; k++) {
		const struct wt_fence_event *e = &copy->events[k % WT_FENCE_SLOTS];
		w = snprintf(buf + n, size - n, "\nfence-span serial=%llu pid=%d tid=%llu begin=%llu end=%llu",
			     k + 1, e->pid, e->tid, e->begin, e->end);
		if (w < 0 || (unsigned long)w >= size - n) return -1;
		n += (unsigned long)w;
		w = snprintf(buf + n, size - n, "\nfence-origin serial=%llu bytes=%llu caching=%d shared=%d mem=%d"
			     " waits=%llu longest-ticks=%llu ctx=%llu seq=%llu add-site=%ld",
			     k+1, e->bytes, e->caching, e->shared, e->mem_type, e->fence.calls,
			     e->fence.longest_ticks, e->fence.context, e->fence.seqno, e->fence.site);
		if (w < 0 || (unsigned long)w >= size - n) return -1;
		n += (unsigned long)w;
		w = snprintf(buf + n, size - n, "\nfence-object serial=%llu ops-offset=%ld tlb-gt=%d tlb-seq=%u status=%d wait-start=%llu request-ns=%llu pending-ns=%llu signal-ns=%llu",
			k + 1, e->fence.ops_offset, e->fence.tlb_gt, e->fence.tlb_seqno, e->fence.status, e->fence.wait_start,
			e->fence.request_ns, e->fence.pending_ns, e->fence.signal_ns);
		if (w < 0 || (unsigned long)w >= size - n) return -1;
		n += (unsigned long)w;
		const struct bsxe_pt_trace *pt = &e->fence.pt;
		if (pt->path) {
			w = snprintf(buf + n, size - n, "\nfence-pt serial=%llu path=%u sched-finished=%u dep-ctx=%llu dep-seq=%llu"
				     " scheduled-ns=%llu finished-ns=%llu enqueue-ns=%llu work-ns=%llu",
				     k + 1, pt->path, pt->sched_finished, pt->context, pt->seqno,
				     pt->scheduled_ns, pt->finished_ns, pt->enqueue_ns, pt->work_ns);
			if (w < 0 || (unsigned long)w >= size - n) return -1;
			n += (unsigned long)w;
		}
	}
	return (int)n;
}
