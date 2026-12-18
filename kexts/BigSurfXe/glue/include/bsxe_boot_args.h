/* SPDX-License-Identifier: MIT */
/*
 * The kernel's boot-args string for a process that cannot read the kern.bootargs sysctl (#123 options in sandboxed
 * processes). Chromium's and Electron's GPU-process sandbox denies that sysctl but admits the DRM user client the
 * process already uses for its GPU ioctls, so the Metal plugin (userspace/BigSurfMetal/plugin/nvmtl_boot_args.h)
 * asks the node with BSXE_DRM_IOCTL_BOOT_ARGS on a DRM file of its own and parses the answer as it parses the sysctl.
 *
 * Kernel side: the service copies PE_boot_args() once at start (bsxe_boot_args_capture, glue/xnu/service/
 * BigSurfXe.cpp), before the uAPI gate first opens, and never writes it again; the node answers from that copy
 * (fork edit E-SANDBOX-BOOTARGS in nmx_drm_node_ioctl, bsxe_boot_args_query in glue/xnu/uapi/bsxe_uapi.cpp), so a
 * query reads no registry and takes no lock. Each answered query counts in BigSurfXeUapi `boot-args-queries`.
 *
 * The struct and bsxe_boot_args_answer are plain C with <stdint.h> types and no library calls, so the C node, the
 * C++ service, the plugin and the host tests share them; the ioctl word needs the kernel's or userspace's _IOWR, so
 * it is C only, as in the sibling headers (bsxe_tdr_crumb.h).
 */
#ifndef BSXE_BOOT_ARGS_H
#define BSXE_BOOT_ARGS_H

#include <stdint.h>

/* XNU's BOOT_LINE_LENGTH on x86_64 (pexpert/i386/boot.h, MacOSX SDK 26): the boot line with its NUL. */
#define BSXE_BOOT_ARGS_MAX 1024u

struct bsxe_boot_args {
	uint32_t size;				/* in: bytes of args[] the caller accepts, 1..BSXE_BOOT_ARGS_MAX */
	uint32_t length;			/* out: strlen(args) */
	char args[BSXE_BOOT_ARGS_MAX];		/* out: the boot-args, NUL-terminated at args[length] */
};

/*
 * Fills *arg from src, the service's copy (NUL-terminated within BSXE_BOOT_ARGS_MAX bytes). Returns 0, or a
 * positive errno with *arg unchanged: 22 (EINVAL) for a size of 0 or above BSXE_BOOT_ARGS_MAX, 28 (ENOSPC) when the
 * string and its NUL do not fit in size bytes. On success it writes args[0..length] and length, nothing at or past
 * args[size]. The transports copy the whole struct back only on 0 (DrmClientCore.hpp selector 0, XNU ioctl(2)), and
 * the bytes this leaves alone are the caller's own, copied in with the argument. EINVAL and ENOSPC have these values
 * on XNU, FreeBSD and Linux alike, which is why they are literals: the C node's and the C++ service's errno headers
 * are not the same file.
 */
static inline int bsxe_boot_args_answer(const char *src, struct bsxe_boot_args *arg)
{
	uint32_t n = 0, i;

	if (arg->size == 0 || arg->size > BSXE_BOOT_ARGS_MAX)
		return 22;
	while (n + 1 < BSXE_BOOT_ARGS_MAX && src[n])
		n++;
	if (n + 1 > arg->size)
		return 28;
	for (i = 0; i < n; i++)
		arg->args[i] = src[i];
	arg->args[n] = '\0';
	arg->length = n;
	return 0;
}

#ifndef __cplusplus
/* 0x4a is the kernel-only BSXE_DRM_IOCTL_CLIENT_BUSY (bsxe_busy.h). The uAPI filter admits this word under rule 2. */
#define BSXE_DRM_IOCTL_BOOT_ARGS _IOWR('N', 0x4b, struct bsxe_boot_args)
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* The node's handler: bsxe_boot_args_answer from the service's copy, counted when it returns 0. Any thread, any
 * context that may run an ioctl; no lock. */
int bsxe_boot_args_query(struct bsxe_boot_args *arg);
/* Service start, once, before the uAPI gate first opens: copies args (PE_boot_args(); NULL leaves ""), cut to
 * BSXE_BOOT_ARGS_MAX - 1 bytes. */
void bsxe_boot_args_capture(const char *args);
#ifdef __cplusplus
}
#endif

#endif
