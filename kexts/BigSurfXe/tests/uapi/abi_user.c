/* SPDX-License-Identifier: MIT */
/*
 * Userland side of the D2 ABI table: BSXE_UAPI_ABI_TABLE expanded against
 * the macOS SDK and userspace/BigSurfXe/include, printed as one JSON line {"arch", "names", "values"} in table
 * order. The kernel side is bsxe_uapi_abi_values[] in the d2 object bsxe_uapi_lkpi.o (entry 0 = count);
 * tools/audit-xe.py T-UAPI-ABI compares the two. Also a host suite (it must compile and run).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../../../../userspace/BigSurfXe/include/uapi/drm/drm.h"
#include "../../../../userspace/BigSurfXe/include/uapi/drm/xe_drm.h"
#include "../../../../userspace/BigSurfXe/include/bsxe_drm_uapi.h"

#include "../../glue/include/bsxe_surface_fence.h"
#include "../../glue/include/bsxe_tdr_crumb.h"
#include "../../glue/include/bsxe_boot_args.h"
#include "../../glue/xnu/uapi/bsxe_uapi_abi.h"

static int first = 1;

static void entry(const char *name, uint64_t value)
{
    printf("%s[\"%s\",%llu]", first ? "" : ",", name, (unsigned long long)value);
    first = 0;
}

#define U_S(t) entry(#t, sizeof(struct t));
#define U_O(t, m) entry(#t "." #m, offsetof(struct t, m));
#define U_C(name, def) entry(#def, (uint32_t)(def));

int main(void)
{
#if defined(__x86_64__)
    printf("{\"arch\":\"x86_64\",\"count\":%d,\"entries\":[", (int)BSXE_UAPI_ABI_COUNT);
#elif defined(__arm64__)
    printf("{\"arch\":\"arm64\",\"count\":%d,\"entries\":[", (int)BSXE_UAPI_ABI_COUNT);
#else
    printf("{\"arch\":\"other\",\"count\":%d,\"entries\":[", (int)BSXE_UAPI_ABI_COUNT);
#endif
    BSXE_UAPI_ABI_TABLE(U_S, U_O, U_C)
    printf("]}\n");
    return 0;
}
