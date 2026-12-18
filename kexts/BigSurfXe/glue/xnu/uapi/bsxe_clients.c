/* SPDX-License-Identifier: MIT */
/*
 * GPU run time per open xe file, read two ways. It is xe's own fdinfo accounting (xe_drm_client.c show_run_ticks,
 * which CONFIG_PROC_FS guards and XNU has no fdinfo to reach): xef->run_ticks[class], which
 * xe_exec_queue_update_run_ticks advances from the context image's CTX_TIMESTAMP. With GuC submission xe 6.14 calls
 * that when a queue is destroyed (xe_exec_queue_fini) and when a reader asks, as show_run_ticks does and as the
 * readers here do for every queue of a file (bsxe_cl_update); no job or submit path calls it (only the execlist
 * backend, which this device does not use, updates per job). Nothing here runs unless one of the two readers is
 * called.
 *
 * What a reading holds, both from xe 6.14 as vendored:
 *   - A context that is running counts up to its last switch-out: xe_lrc_update_timestamp reads the saved image
 *     only. Its time since then arrives in the reading after it is switched out.
 *   - CTX_TIMESTAMP is 32 bits and a queue's delta is taken modulo 2^32 (xe_exec_queue_update_run_ticks): a
 *     context that runs for more than 2^32 ticks between two updates (224 s of a 19.2 MHz clock) loses the
 *     multiples of 2^32. A reader that polls every few seconds never meets it.
 *
 * #428 debug.bigsurfxe_clients (the sysctl is glue/xnu/service/ServiceSysctl.cpp, its gate entry uapiClients in
 * glue/xnu/uapi/bsxe_devfs.cpp), bsxe_clients_copy: every open file's ticks per engine class with the engine
 * timestamp (RING_TIMESTAMP) as the total, so two reads a few seconds apart give each process's share of each
 * engine. Both count the GT's reference clock, so
 *   share of a class = (ticks2 - ticks1) / (total2 - total1) / engines of that class.
 * Text, one line per file:
 *   "v1 total=<ticks> hz=<reference clock> files=<n>\n" then
 *   "pid=<pid> comm=<name> rcs=<ticks> vcs=<ticks> vecs=<ticks> bcs=<ticks> ccs=<ticks>\n"
 * (xe's class order and names, xe_hw_engine_class_to_str; a class the device does not expose to userspace is left
 * out; blanks and '=' in comm become '_').
 *
 * #1050 busy time in nanoseconds per engine class for macOS's registry readers (glue/include/bsxe_busy.h; gate
 * entry bsxe_uapi_client_busy in bsxe_devfs.cpp), bsxe_clients_busy: one open's own file, or the device's sums,
 * each with the class's engine count (show_run_ticks' drm-engine-capacity). A device sum adds the files that are
 * open and bsxe_cl_gone, the final ticks of every file that was destroyed (bsxe_clients_file_gone, from
 * xe_file_destroy), so it does not lose a client's time when the client exits. Linux has no such sum: its readers
 * add up fdinfo of the processes they can see, and its device-wide figure in later kernels is the GuC's engine
 * activity (xe_pmu.c engine-active-ticks, xe_guc_engine_activity.c), which 6.14 does not have.
 * Differences from show_run_ticks, each for one reason:
 *   - nanoseconds, not ticks with a RING_TIMESTAMP total: the registry keys are times, and the readers divide by
 *     wall time themselves. Reading RING_TIMESTAMP needs the engine's forcewake; these readings take none, so a
 *     poll every second does not keep the GT out of RC6.
 *   - no runtime-PM resume: xe_pm_runtime_get_if_active, and a suspended device is left asleep. The context image
 *     is system memory on this integrated GPU, and no context has run since the device suspended.
 *   - each class converts with the clock of the GT that exposes it, where show_run_ticks reports one GT timestamp
 *     for every class: nanoseconds need each context's own tick rate, and the media GT's may differ.
 *
 * Locks are Linux's: dev->filelist under dev->filelist_mutex with a reference per file (as bsxe_kill_queue.c) and a
 * file's queues under xef->exec_queue.lock with a reference per queue and the update outside the lock;
 * bsxe_clients_copy adds a runtime-PM reference and the forcewake of the engine whose timestamp it reads. Unlike
 * show_run_ticks nothing waits for xef->exec_queue.pending_removal: a queue being destroyed adds its last ticks in
 * xe_exec_queue_fini, and the next read has them.
 *
 * One lock is added, bsxe_cl_update_lock around a file's queue walk. xe_exec_queue_update_run_ticks is not
 * serialized in Linux: two fdinfo reads of one file at the same moment can both add the same delta. A top-like
 * reader recovers at its next sample; the device's sum here only grows, so a delta counted twice would stay. The
 * registry has several readers at once (Activity Monitor, Ace, ioreg), each on its own thread. The race with
 * xe_exec_queue_fini on a queue being destroyed remains, as in Linux.
 */
#include <linux/atomic.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/xarray.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>

#include "xe_device.h"
#include "xe_device_types.h"
#include "xe_exec_queue.h"
#include "xe_exec_queue_types.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_gt_types.h"
#include "xe_hw_engine.h"
#include "xe_hw_engine_types.h"
#include "xe_pm.h"

#include "bsxe_busy.h"
#include "bsxe_hooks.h"

_Static_assert(BSXE_BUSY_CLASSES == XE_ENGINE_CLASS_MAX, "bsxe_busy.h carries one slot per xe engine class");

/* The text read holds at most this many files (Mesa opens one per VkDevice; a desktop session has a few dozen):
 * its buffer is one page of lines. The device's busy sum has no such bound, see bsxe_cl_files. */
#define BSXE_CL_FILES	96
/* Files that may open between the device sum's count and its collection without being left out of one reading. */
#define BSXE_CL_SLACK	16

/* Final run ticks, per engine class, of every xe file destroyed since the kext loaded. Atomic: xe_file_destroy
 * runs on whichever thread drops the file's last reference, a queue's destroy worker included. */
static atomic64_t bsxe_cl_gone[XE_ENGINE_CLASS_MAX];

/* Serializes the readers' queue walks (bsxe_cl_update). Taken before xef->exec_queue.lock, never inside it.
 * DEFINE_MUTEX is a SYSINIT of the shim port; every reader is inside a uAPI gate entry, which the port's start
 * precedes. */
static DEFINE_MUTEX(bsxe_cl_update_lock);

/* xe_drm_client.c any_engine / force_wake_get_any_engine (static there) */
static struct xe_hw_engine *bsxe_cl_any_engine(struct xe_device *xe)
{
	struct xe_gt *gt;
	unsigned long gt_id;

	for_each_gt(gt, xe, gt_id) {
		struct xe_hw_engine *hwe = xe_gt_any_hw_engine(gt);

		if (hwe)
			return hwe;
	}
	return NULL;
}

static bool bsxe_cl_force_wake(struct xe_device *xe, struct xe_hw_engine **phwe, unsigned int *pfw_ref)
{
	enum xe_force_wake_domains domain;
	struct xe_hw_engine *hwe = bsxe_cl_any_engine(xe);
	struct xe_force_wake *fw;
	unsigned int fw_ref;

	if (!hwe)
		return false;
	domain = xe_hw_engine_to_fw_domain(hwe);
	fw = gt_to_fw(hwe->gt);
	fw_ref = xe_force_wake_get(fw, domain);
	if (!xe_force_wake_ref_has_domain(fw_ref, domain)) {
		xe_force_wake_put(fw, fw_ref);
		return false;
	}
	*phwe = hwe;
	*pfw_ref = fw_ref;
	return true;
}

/* The device's open files, a reference each; the caller puts each and kfrees the array. NULL: no memory. A file
 * on dev->filelist holds its drm_file's reference, so xe_file_get is safe under the mutex.
 *
 * limit > 0: at most that many, the newest (drm_open_helper's list_add puts a new file at the head). limit 0: all
 * of them. The array is sized from a count taken first, because the mutex is not held across the allocation; when
 * more than BSXE_CL_SLACK files open in between, the oldest beyond the array are left out of this one reading. The
 * device's sum must not use a fixed bound: the oldest file is the window server's, the busiest one. */
static struct xe_file **bsxe_cl_files(struct xe_device *xe, unsigned int limit, unsigned int *count)
{
	struct xe_file **files;
	struct drm_file *file;
	unsigned int n = 0;

	if (!limit) {
		mutex_lock(&xe->drm.filelist_mutex);
		list_for_each_entry(file, &xe->drm.filelist, lhead)
			limit++;
		mutex_unlock(&xe->drm.filelist_mutex);
		limit += BSXE_CL_SLACK;
	}
	files = kcalloc(limit, sizeof(*files), GFP_KERNEL);
	if (!files)
		return NULL;
	mutex_lock(&xe->drm.filelist_mutex);
	list_for_each_entry(file, &xe->drm.filelist, lhead) {
		struct xe_file *xef = to_xe_file(file);

		if (xef && n < limit)
			files[n++] = xe_file_get(xef);
	}
	mutex_unlock(&xe->drm.filelist_mutex);
	*count = n;
	return files;
}

/* show_run_ticks' queue walk: brings xef->run_ticks up to date from every queue of the file. The caller holds a
 * reference on xef (or is an ioctl on its open). Reads the context images, no register. May sleep. */
static void bsxe_cl_update(struct xe_file *xef)
{
	struct xe_exec_queue *q;
	unsigned long idx;

	mutex_lock(&bsxe_cl_update_lock);
	mutex_lock(&xef->exec_queue.lock);
	xa_for_each(&xef->exec_queue.xa, idx, q) {
		xe_exec_queue_get(q);
		mutex_unlock(&xef->exec_queue.lock);

		xe_exec_queue_update_run_ticks(q);

		mutex_lock(&xef->exec_queue.lock);
		xe_exec_queue_put(q);
	}
	mutex_unlock(&xef->exec_queue.lock);
	mutex_unlock(&bsxe_cl_update_lock);
}

/* Fills buf (size bytes, NUL-terminated) and returns the text's length; a negative XNU errno with buf empty:
 * -ENODEV no device or no engine to read, -ECANCELED wedged, -ENOMEM. Caller inside a uAPI gate entry. */
int bsxe_clients_copy(char *buf, unsigned long size)
{
	unsigned long capacity[XE_ENGINE_CLASS_MAX] = { };
	struct xe_file **files;
	struct xe_hw_engine *hwe;
	struct xe_device *xe;
	struct xe_gt *gt;
	unsigned long gt_id, class;
	unsigned int nfiles = 0, fw_ref, i;
	unsigned long n;
	u64 total;

	if (!buf || !size)
		return -22;
	buf[0] = 0;
	xe = bsxe_xe_device();
	if (!xe)
		return -BSXE_ENODEV;
	if (xe_device_wedged(xe))
		return -BSXE_ECANCELED;
	files = bsxe_cl_files(xe, BSXE_CL_FILES, &nfiles);
	if (!files)
		return -12;

	xe_pm_runtime_get(xe);
	if (!bsxe_cl_force_wake(xe, &hwe, &fw_ref)) {
		xe_pm_runtime_put(xe);
		for (i = 0; i < nfiles; i++)
			xe_file_put(files[i]);
		kfree(files);
		return -BSXE_ENODEV;
	}
	for (i = 0; i < nfiles; i++)
		bsxe_cl_update(files[i]);
	total = xe_hw_engine_read_timestamp(hwe);
	xe_force_wake_put(gt_to_fw(hwe->gt), fw_ref);
	xe_pm_runtime_put(xe);

	for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
		for_each_gt(gt, xe, gt_id)
			capacity[class] += gt->user_engines.instances_per_class[class];

	n = (unsigned long)scnprintf(buf, size, "v1 total=%llu hz=%u files=%u\n", (unsigned long long)total,
				     hwe->gt->info.reference_clock, nfiles);
	for (i = 0; i < nfiles; i++) {
		struct xe_file *xef = files[i];
		char comm[32];
		char *c;

		strscpy(comm, xef->process_name ? xef->process_name : "?", sizeof(comm));
		for (c = comm; *c; c++)
			if (*c == ' ' || *c == '=' || *c == '\n')
				*c = '_';
		n += (unsigned long)scnprintf(buf + n, size - n, "pid=%d comm=%s", (int)xef->pid, comm);
		for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
			if (capacity[class])
				n += (unsigned long)scnprintf(buf + n, size - n, " %s=%llu",
							      xe_hw_engine_class_to_str((enum xe_engine_class)class),
							      (unsigned long long)xef->run_ticks[class]);
		n += (unsigned long)scnprintf(buf + n, size - n, "\n");
		xe_file_put(xef);
	}
	kfree(files);
	return (int)n;
}

/* The reference clock that counts a class's run ticks: the GT that exposes the class to userspace (on Lunar Lake
 * the media GT for vcs and vecs, the primary GT for the rest). 0: no GT exposes it, and no file has ticks in it. */
static u32 bsxe_cl_class_hz(struct xe_device *xe, unsigned long class)
{
	struct xe_gt *gt;
	unsigned long gt_id;

	for_each_gt(gt, xe, gt_id)
		if (gt->user_engines.instances_per_class[class])
			return gt->info.reference_clock;
	return 0;
}

/* xe_file_destroy, before the file is freed (fork edit E-1050-GONE): every queue of the file has been through
 * xe_exec_queue_fini by now, because a queue holds a reference on its file, so run_ticks is final. Any thread;
 * does not sleep. */
void bsxe_clients_file_gone(struct xe_file *xef)
{
	unsigned long class;

	for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
		if (xef->run_ticks[class])
			atomic64_add((s64)xef->run_ticks[class], &bsxe_cl_gone[class]);
}

/* drm-engine-capacity of show_run_ticks: the class's engines that userspace can use, every GT added. */
static u32 bsxe_cl_class_engines(struct xe_device *xe, unsigned long class)
{
	struct xe_gt *gt;
	unsigned long gt_id;
	u32 engines = 0;

	for_each_gt(gt, xe, gt_id)
		engines += gt->user_engines.instances_per_class[class];
	return engines;
}

/* BSXE_DRM_IOCTL_CLIENT_BUSY on a DRM file (nmx_drm_node_ioctl): the file's own run time per engine class. The
 * ioctl entry keeps the open, and so the file, for the call. 0 or an XNU errno. May sleep (xef->exec_queue.lock). */
int bsxe_client_busy(struct drm_file *file, struct bsxe_client_busy *arg)
{
	struct xe_file *xef = file ? to_xe_file(file) : NULL;
	struct xe_device *xe = xef ? xef->xe : NULL;
	unsigned long class;

	if (!xe || !arg)
		return BSXE_ENODEV;
	if (xe_device_wedged(xe))
		return BSXE_ECANCELED;
	if (xe_pm_runtime_get_if_active(xe)) {
		bsxe_cl_update(xef);
		xe_pm_runtime_put(xe);
	}
	for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
		arg->ns[class] = bsxe_busy_ticks_to_ns(xef->run_ticks[class], bsxe_cl_class_hz(xe, class));
	return 0;
}

/* nmx_linux_cdev.c: the node's ioctl entry for one open; fflag is read only for a node without file operations */
int nmx_cdev_ioctl(int open_id, unsigned long cmd, void *data, int fflag);

/* "bsxeClientBusy": minor >= 0 is one open's own time; the caller is inside a uAPI gate entry and holds the open
 * (the open table's acquire), as an ioctl on it would. BSXE_CLIENT_BUSY_DEVICE is the device's sums, gone files
 * included; the caller is inside a uAPI gate entry, so the device cannot be handed back during the walk. Either
 * way reading->engines is the device's engine count per class.
 * 0 with *reading set, or an XNU errno with *reading untouched: EBADF no such open, ENODEV no device, ECANCELED
 * wedged, ENOMEM. May sleep. */
int bsxe_clients_busy(int minor, struct bsxe_busy_reading *reading)
{
	u64 run[XE_ENGINE_CLASS_MAX];
	struct xe_device *xe = bsxe_xe_device();
	struct xe_file **files;
	unsigned long class;
	unsigned int nfiles = 0, i;
	bool active;

	if (minor != BSXE_CLIENT_BUSY_DEVICE) {
		struct bsxe_client_busy arg = { { 0 } };
		int err = nmx_cdev_ioctl(minor, BSXE_DRM_IOCTL_CLIENT_BUSY, &arg, 0);

		if (err)
			return err;
		if (!xe)
			return BSXE_ENODEV;
		for (class = 0; class < XE_ENGINE_CLASS_MAX; class++) {
			reading->ns[class] = arg.ns[class];
			reading->engines[class] = bsxe_cl_class_engines(xe, class);
		}
		return 0;
	}
	if (!xe)
		return BSXE_ENODEV;
	if (xe_device_wedged(xe))
		return BSXE_ECANCELED;
	files = bsxe_cl_files(xe, 0, &nfiles);
	if (!files)
		return 12;

	/* The gone ticks are read while the references are held: a file collected above cannot reach
	 * bsxe_clients_file_gone before its put below, so no file is counted both open and gone. A file that
	 * was closed (off dev->filelist) and whose queues are still being destroyed is in neither until its
	 * last queue's xe_exec_queue_fini drops it: for that long the sums are lower by the file's whole run
	 * time, and bsxe_busy_window_close holds its window open over the dip. */
	for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
		run[class] = (u64)atomic64_read(&bsxe_cl_gone[class]);
	active = xe_pm_runtime_get_if_active(xe);
	for (i = 0; i < nfiles; i++) {
		if (active)
			bsxe_cl_update(files[i]);
		for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
			run[class] += files[i]->run_ticks[class];
	}
	if (active)
		xe_pm_runtime_put(xe);
	for (i = 0; i < nfiles; i++)
		xe_file_put(files[i]);
	kfree(files);

	for (class = 0; class < XE_ENGINE_CLASS_MAX; class++) {
		reading->ns[class] = bsxe_busy_ticks_to_ns(run[class], bsxe_cl_class_hz(xe, class));
		reading->engines[class] = bsxe_cl_class_engines(xe, class);
	}
	return 0;
}
