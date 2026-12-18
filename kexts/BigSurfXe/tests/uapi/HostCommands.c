/* SPDX-License-Identifier: MIT */
/*
 * Host side of glue/include/bsxe_uapi_cmds.h: the filter's command words from the userspace copies of the uAPI
 * headers (userspace/BigSurfXe/include: drm-kmod drm.h subset, Linux 6.14 xe_drm.h, NullMoth's nmx_drm_uapi.h
 * behind a BigSurf header line; tools/tests/test_bsxe_xe_tool.py checks they equal the vendored kernel copies).
 * The kernel fills the same struct from the vendored headers (glue/xnu/uapi/bsxe_uapi_lkpi.c); T-UAPI-ABI checks
 * that both compilations agree.
 */
#include <stddef.h>
#include <stdint.h>

#include "../../../../userspace/BigSurfXe/include/uapi/drm/drm.h"
#include "../../../../userspace/BigSurfXe/include/uapi/drm/xe_drm.h"
#include "../../../../userspace/BigSurfXe/include/bsxe_drm_uapi.h"

#include "../../glue/include/bsxe_surface_fence.h"
#include "../../glue/include/bsxe_tdr_crumb.h"
#include "../../glue/include/bsxe_boot_args.h"
#include "../../glue/include/bsxe_uapi_cmds.h"

int bsxe_uapi_commands_fill(struct bsxe_uapi_commands *out)
{
    BSXE_UAPI_COMMANDS_FILL(out);
    return 0;
}
