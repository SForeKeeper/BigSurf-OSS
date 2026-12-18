/* SPDX-License-Identifier: MIT */
/*
 * D2 (#98) uAPI glue, LinuxKPI side (profile d2 only; build-config stage_profiles d0/d1 exclude glue/xnu/uapi).
 *
 * Compiled with the kernel include set of the xe glue, so the uAPI headers here are exactly the ones the kernel's
 * ioctl path is built with: drm-kmod's include/uapi/drm/drm.h, Linux 6.14's include/uapi/drm/xe_drm.h and NullMoth's
 * bsdcompat/include/nmx_drm_uapi.h. It provides
 *   - bsxe_uapi_commands_fill(): the command words and argument offsets for the filter (glue/core/UapiFilter), by name;
 *   - bsxe_uapi_abi_values[]: the kernel side of the section 5.2.6 ABI table (tools/audit-xe.py T-UAPI-ABI);
 *   - bsxe_uapi_malloc_types(): bytes in use per NullMoth malloc type, for BigSurfXeUapi malloc-inuse.
 */
#include <sys/param.h>
#include <sys/malloc.h>

#include <linux/stddef.h>
#include <linux/types.h>

#include <uapi/drm/drm.h>
#include <uapi/drm/xe_drm.h>

#include "nmx_drm_uapi.h"

#include "bsxe_hooks.h"
#include "bsxe_surface_fence.h"
#include "bsxe_tdr_crumb.h"
#include "bsxe_boot_args.h"
#include "bsxe_uapi_cmds.h"
#include "bsxe_uapi_abi.h"

int bsxe_uapi_commands_fill(struct bsxe_uapi_commands *out)
{
	BSXE_UAPI_COMMANDS_FILL(out);
	return 0;
}

/* ---- section 5.2.6 ABI table: [0] = entry count, then one value per BSXE_UAPI_ABI_TABLE entry ------------------- */

#define BSXE_ABI_S(t) (uint64_t)sizeof(struct t),
#define BSXE_ABI_O(t, m) (uint64_t)offsetof(struct t, m),
#define BSXE_ABI_C(name, def) (uint64_t)(uint32_t)(def),
const uint64_t bsxe_uapi_abi_values[1 + BSXE_UAPI_ABI_COUNT] __attribute__((used)) = {
	(uint64_t)BSXE_UAPI_ABI_COUNT,
	BSXE_UAPI_ABI_TABLE(BSXE_ABI_S, BSXE_ABI_O, BSXE_ABI_C)
};

/* ---- malloc-inuse: the NullMoth malloc types the D2 paths allocate from (bsdcompat/include/sys/malloc.h) -------- */

MALLOC_DECLARE(M_KMALLOC);
MALLOC_DECLARE(M_NMXPAGE);
MALLOC_DECLARE(M_NMXCDEV);
MALLOC_DECLARE(M_UMA);
MALLOC_DECLARE(M_NMXMISC);
MALLOC_DECLARE(M_TASKQUEUE);
MALLOC_DECLARE(M_DMABUF);
MALLOC_DECLARE(DRM_MEM_DRIVER);
MALLOC_DECLARE(DRM_MEM_MANAGED);
MALLOC_DECLARE(M_SYSCTLOID);
MALLOC_DECLARE(M_NMXBUS);
MALLOC_DECLARE(M_BUSDMA);
MALLOC_DECLARE(M_NMXFPU);
MALLOC_DECLARE(M_LKPI_FW);

int bsxe_uapi_malloc_types(const char **names, unsigned long long *inuse, int max)
{
	struct malloc_type *const types[] = {
		M_KMALLOC, M_NMXPAGE, M_NMXCDEV, M_TEMP, M_DEVBUF, M_UMA, M_NMXMISC, M_TASKQUEUE,
		M_DMABUF, DRM_MEM_DRIVER, DRM_MEM_MANAGED, M_SYSCTLOID, M_NMXBUS, M_BUSDMA, M_NMXFPU, M_LKPI_FW,
	};
	int n = 0;

	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]) && n < max; i++) {
		names[n] = types[i]->ks_shortdesc;
		inuse[n] = __atomic_load_n(&types[i]->ks_inuse, __ATOMIC_RELAXED);
		n++;
	}
	return n;
}
