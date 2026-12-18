/* SPDX-License-Identifier: MIT */
/*
 * #624 stage 5: debug.bigsurfxe_kill_queue=<pid> (profile d2 only; the sysctl is
 * glue/xnu/service/ServiceSysctl.cpp, its gate entry uapiKillQueue in glue/xnu/uapi/bsxe_devfs.cpp).
 *
 * Kills every render-class exec queue the process <pid> created with DRM_XE_EXEC_QUEUE_CREATE, through xe's own
 * xe_exec_queue_kill, so the Surface acceptance can ban WindowServer's queue on purpose. What the owner sees is what
 * a TDR ban leaves: guc_exec_queue_kill sets EXEC_QUEUE_STATE_KILLED, which guc_exec_queue_reset_status reads
 * (exec_queue_killed_or_banned_or_wedged, xe_guc_submit.c:1655), so DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN reads 1
 * (xe_exec_queue.c:686) and DRM_IOCTL_XE_EXEC returns -ECANCELED (xe_exec.c:146-147); its immediate TDR
 * (xe_guc_exec_queue_trigger_cleanup) sets BANNED too, deregisters the context and completes the pending jobs with
 * an error (the first -ETIME, the rest -ECANCELED, xe_guc_submit.c:1195-1217) and signals their fences.
 *
 * Bookkeeping and locks are Linux's own:
 *   - the device's files: dev->filelist under dev->filelist_mutex, as xe walks it in xe_gt_ccs_mode.c:142; a file
 *     on the list has not reached xe_file_close (drm_close_helper unlinks it first), so xe_file_get is safe there;
 *   - the owner: xef->pid, which xe_file_open fills from the opening BSD process (E-NM-3, bsxe_file_owner);
 *   - a file's queues: xef->exec_queue.xa under xef->exec_queue.lock with a reference per queue, as
 *     xe_exec_queue_lookup (xe_exec_queue.c:307-315);
 *   - the kill: outside every lock, then the reference dropped, as xe_exec_queue_destroy_ioctl (xe_exec_queue.c:
 *     849-852; xe_file_close notes that holding exec_queue.lock across the kill makes it depend on vm->lock);
 *   - the device: refused ECANCELED while wedged, and a runtime-PM reference across the pass, as xe_drm_ioctl
 *     (xe_device.c:202-208) around every ioctl.
 * Kernel queues (migration, GSC, display's) are never in a file's xarray, and VM bind queues are copy class, so
 * neither is touched. Unlike destroy, the queue stays in the file's xarray and its hw engine group: the owner still
 * holds it and finds it banned, as after a TDR.
 */
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/xarray.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>

#include "xe_device.h"
#include "xe_device_types.h"
#include "xe_exec_queue.h"
#include "xe_exec_queue_types.h"
#include "xe_guc_exec_queue_types.h"
#include "xe_hw_engine_types.h"
#include "xe_pm.h"

#include "bsxe_hooks.h"

/* XNU errno values (bsd/sys/errno.h); BSXE_ECANCELED and BSXE_ENODEV are bsxe_hooks.h's */
#define BSXE_KQ_EPERM	1
#define BSXE_KQ_ENOENT	2
#define BSXE_KQ_ESRCH	3
#define BSXE_KQ_EINVAL	22

/* A pass holds at most this many of the pid's files and render queues (Mesa opens one file per VkDevice and creates
 * a render queue, plus 9008's companion, per VkQueue); beyond that the rest are left alone. */
#define BSXE_KQ_FILES	16
#define BSXE_KQ_QUEUES	32

struct bsxe_kq_victim {
	struct xe_exec_queue *q;
	unsigned long id;	/* DRM_XE_EXEC_QUEUE_CREATE id in its file */
};

int bsxe_kill_queue(int pid, int root)
{
	struct xe_file *files[BSXE_KQ_FILES];
	struct bsxe_kq_victim v[BSXE_KQ_QUEUES];
	struct drm_file *file;
	struct xe_exec_queue *q;
	struct xe_device *xe;
	unsigned long idx;
	unsigned int nfiles = 0, nv = 0, i;
	char pairs[160];

	if (pid <= 0)
		return BSXE_KQ_EINVAL;
	if (!root)
		return BSXE_KQ_EPERM;
	xe = bsxe_xe_device();
	if (!xe)
		return BSXE_ENODEV;
	if (xe_device_wedged(xe))
		return BSXE_ECANCELED;

	mutex_lock(&xe->drm.filelist_mutex);
	list_for_each_entry(file, &xe->drm.filelist, lhead) {
		struct xe_file *xef = to_xe_file(file);

		if (xef && xef->pid == pid && nfiles < BSXE_KQ_FILES)
			files[nfiles++] = xe_file_get(xef);
	}
	mutex_unlock(&xe->drm.filelist_mutex);
	if (!nfiles)
		return BSXE_KQ_ESRCH;

	for (i = 0; i < nfiles; i++) {
		mutex_lock(&files[i]->exec_queue.lock);
		xa_for_each(&files[i]->exec_queue.xa, idx, q) {
			if (q->class != XE_ENGINE_CLASS_RENDER || nv >= BSXE_KQ_QUEUES)
				continue;
			v[nv].q = xe_exec_queue_get(q);
			v[nv++].id = idx;
		}
		mutex_unlock(&files[i]->exec_queue.lock);
	}

	if (nv)
		xe_pm_runtime_get(xe);
	for (i = 0; i < nv; i++) {
		q = v[i].q;
		xe_exec_queue_kill(q);
		snprintf(pairs, sizeof(pairs), "what=queue-kill-injected pid=%d eq-id=%lu guc-id=%u engine=%s", pid,
			 v[i].id, q->guc->id, q->hwe->name);
		bsxe_log_v1("step", 0, pairs);
		xe_exec_queue_put(q);
	}
	if (nv)
		xe_pm_runtime_put(xe);

	for (i = 0; i < nfiles; i++)
		xe_file_put(files[i]);
	return nv ? 0 : BSXE_KQ_ENOENT;
}
