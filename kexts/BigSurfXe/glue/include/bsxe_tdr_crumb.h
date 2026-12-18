/* SPDX-License-Identifier: MIT */
/*
 * #731: the owner's breadcrumb in a job-timeout capture (#728, glue/xe/bsxe_tdr_capture.c).
 *
 * A process keeps one small buffer in its own GPU VM (the BigSurf Metal plugin: plugin/nvmtl_tdr_crumb.h). At each
 * command buffer's start the GPU writes that command buffer's sequence number to `started` (VK_AMD_buffer_marker,
 * top of pipe); at each submit the CPU writes the command buffer's slot: its sequence number, its handle, the last
 * pipeline it bound with that pipeline's function name and variant key. The process names the buffer's GPU address
 * once with BSXE_DRM_IOCTL_TDR_CRUMB on any DRM file it opened; the kernel keeps (process, address) and, when a queue
 * of that process times out, the capture reads the buffer from the queue's VM with the batch (phase 2) and prints the
 * slot whose sequence number equals `started`: what the hung batch was running in the owner's terms.
 *
 * Linux's xe_devcoredump takes no userspace annotation: it names the owner by process (xef->pid, process_name) and
 * reads what userspace marked DRM_XE_VM_BIND_FLAG_DUMPABLE. This is the same idea, a user buffer read from the
 * hung queue's VM, with the address named by an ioctl instead of a bind flag ANV does not let a Vulkan client set.
 *
 * Plain C with <stdint.h> types so the plugin, the kernel and the host tests share it; the ioctl part is C only and
 * needs _IOW.
 */
#ifndef BSXE_TDR_CRUMB_H
#define BSXE_TDR_CRUMB_H

#include <stdint.h>

#define BSXE_TDR_CRUMB_MAGIC	0x42544352u	/* "RCTB" little-endian */
#define BSXE_TDR_CRUMB_VERSION	1u
#define BSXE_TDR_CRUMB_SLOTS	16u		/* slot = seq % SLOTS */
#define BSXE_TDR_CRUMB_NAME	48u

enum { BSXE_TDR_CRUMB_KIND_NONE, BSXE_TDR_CRUMB_KIND_RENDER, BSXE_TDR_CRUMB_KIND_COMPUTE };

struct bsxe_tdr_crumb_slot {
	uint32_t seq;			/* the command buffer's sequence number, 1 first; 0 empty */
	uint32_t kind;			/* BSXE_TDR_CRUMB_KIND_* of the last pipeline bound */
	uint64_t cmdbuf;		/* the VkCommandBuffer handle */
	uint64_t pipeline;		/* the VkPipeline last bound (the variant's own pipeline) */
	uint32_t variant[3];		/* compute: the variant's threadgroup lengths; render: 0, its identity
					 * being the function name (the plugin keeps no stable key
					 * for a vertex+fragment pair) */
	uint32_t pad;
	char function[BSXE_TDR_CRUMB_NAME];	/* NUL-terminated; "vertex/fragment" for a render pipeline */
};

struct bsxe_tdr_crumb {
	uint32_t magic;			/* BSXE_TDR_CRUMB_MAGIC */
	uint32_t version;		/* BSXE_TDR_CRUMB_VERSION */
	uint32_t started;		/* GPU-written: the last command buffer whose first command the CS executed */
	uint32_t submitted;		/* CPU-written: the last sequence number submitted */
	uint64_t pad[2];
	struct bsxe_tdr_crumb_slot slot[BSXE_TDR_CRUMB_SLOTS];
};

#ifndef __cplusplus
struct bsxe_tdr_crumb_register {
	uint64_t address;		/* GPU VA of a struct bsxe_tdr_crumb in this process's VM; 0 forgets */
	uint32_t size;			/* sizeof(struct bsxe_tdr_crumb) */
	uint32_t flags;			/* 0 */
};

/* 0x45/0x46 reserved for fence transfer, 0x47 xetool's unknown probe, 0x48 SURFACE_WRITE_FENCE */
#define BSXE_DRM_IOCTL_TDR_CRUMB _IOW('N', 0x49, struct bsxe_tdr_crumb_register)

struct drm_file;
/* The kernel's handler (glue/xe/bsxe_tdr_capture.c). Returns 0 or a positive errno: EINVAL (flags, size, an
 * unaligned or out-of-range address), ENOENT (the file has no owning process). */
int bsxe_tdr_crumb_register(struct drm_file *file, const struct bsxe_tdr_crumb_register *arg);
#endif

#endif
