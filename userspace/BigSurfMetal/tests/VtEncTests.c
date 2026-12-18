// Host unit tests for plugin/nvmtl_vtenc.h: verifies bigsurf-metal-vtenc / NVMTL_VTENC
// token parsing, WindowServer exclusion, environment overrides, and VA path defaults (#773).
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "../plugin/nvmtl_vtenc.h"

int main(void)
{
    // Off unless explicitly configured: missing token, prefix collision, multi-digit or out-of-range value.
    assert(nvmtl_vtenc_decide("keepsyms=1 bigsurf-metal-vtdec=1", NULL, "parsecd") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide(NULL, NULL, "parsecd") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide("xbigsurf-metal-vtenc=1", NULL, "parsecd") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=11", NULL, "parsecd") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=5", NULL, "parsecd") == NVMTL_VTENC_OFF);

    // Whole token anywhere in kern.bootargs selects backend and registration mode.
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=1", NULL, "parsecd") == NVMTL_VTENC_VA_INIT);
    assert(nvmtl_vtenc_decide("-v\tbigsurf-metal-vtenc=2 keepsyms=1", NULL, "a") == NVMTL_VTENC_SW_INIT);
    assert(nvmtl_vtenc_decide("xbigsurf-metal-vtenc=2 bigsurf-metal-vtenc=3\n", NULL, "a") == NVMTL_VTENC_VA_LOAD);
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=4", NULL, "a") == NVMTL_VTENC_SW_LOAD);

    // NVMTL_VTENC overrides kern.bootargs in both directions; malformed env disables registration.
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=1", "0", "parsecd") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide(NULL, "1", "parsecd") == NVMTL_VTENC_VA_INIT);
    assert(nvmtl_vtenc_decide(NULL, "2", "parsecd") == NVMTL_VTENC_SW_INIT);
    assert(nvmtl_vtenc_decide(NULL, "3", "parsecd") == NVMTL_VTENC_VA_LOAD);
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=1", "on", "parsecd") == NVMTL_VTENC_OFF);

    // WindowServer never registers the encoder regardless of boot-args or environment.
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=1", NULL, "WindowServer") == NVMTL_VTENC_OFF);
    assert(nvmtl_vtenc_decide("bigsurf-metal-vtenc=1", "3", "WindowServer") == NVMTL_VTENC_OFF);

    assert(nvmtl_vtenc_va(NVMTL_VTENC_VA_INIT) && nvmtl_vtenc_va(NVMTL_VTENC_VA_LOAD));
    assert(!nvmtl_vtenc_va(NVMTL_VTENC_SW_INIT) && !nvmtl_vtenc_va(NVMTL_VTENC_OFF));
    assert(nvmtl_vtenc_at_load(NVMTL_VTENC_VA_LOAD) && nvmtl_vtenc_at_load(NVMTL_VTENC_SW_LOAD));
    assert(!nvmtl_vtenc_at_load(NVMTL_VTENC_VA_INIT) && !nvmtl_vtenc_at_load(NVMTL_VTENC_OFF));

    // Default and overridden VA runtime library directory and DRM render node paths.
    assert(!strcmp(nvmtl_vtenc_va_lib(NULL), "/opt/bigsurf-va/lib"));
    assert(!strcmp(nvmtl_vtenc_va_lib(""), "/opt/bigsurf-va/lib"));
    assert(!strcmp(nvmtl_vtenc_va_lib("/tmp/mock-va"), "/tmp/mock-va"));
    assert(!strcmp(nvmtl_vtenc_drm_device(NULL), "/dev/dri/renderD128"));
    assert(!strcmp(nvmtl_vtenc_drm_device(""), "/dev/dri/renderD128"));
    assert(!strcmp(nvmtl_vtenc_drm_device("/dev/dri/renderD129"), "/dev/dri/renderD129"));
    return 0;
}
