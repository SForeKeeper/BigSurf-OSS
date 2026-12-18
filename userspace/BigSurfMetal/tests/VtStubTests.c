#include <assert.h>
#include <stddef.h>
#include "../plugin/nvmtl_vtstub.h"

int main(void) {
    // Off unless asked for: no token, another token with the same prefix, a malformed value.
    assert(nvmtl_vtstub_decide("keepsyms=1 bigsurfxe=1", NULL, "QuickTime Player") == NVMTL_VTSTUB_OFF);
    assert(nvmtl_vtstub_decide(NULL, NULL, "VTDecoderXPCService") == NVMTL_VTSTUB_OFF);
    assert(nvmtl_vtstub_decide("xbigsurf-metal-vtstub=1", NULL, "a") == NVMTL_VTSTUB_OFF);
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=12", NULL, "a") == NVMTL_VTSTUB_OFF);
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=3", NULL, "a") == NVMTL_VTSTUB_OFF);
    // The boot-arg token selects the mode, anywhere in the line.
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=1", NULL, "VTDecoderXPCService") == NVMTL_VTSTUB_SESSION);
    assert(nvmtl_vtstub_decide("keepsyms=1 bigsurf-metal-vtstub=2 -v", NULL, "a") == NVMTL_VTSTUB_FACTORY);
    assert(nvmtl_vtstub_decide("xbigsurf-metal-vtstub=2 bigsurf-metal-vtstub=1", NULL, "a") == NVMTL_VTSTUB_SESSION);
    // The environment overrides the boot-arg both ways; a malformed value is off.
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=1", "0", "a") == NVMTL_VTSTUB_OFF);
    assert(nvmtl_vtstub_decide(NULL, "2", "a") == NVMTL_VTSTUB_FACTORY);
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=2", "yes", "a") == NVMTL_VTSTUB_OFF);
    // WindowServer never registers it.
    assert(nvmtl_vtstub_decide("bigsurf-metal-vtstub=1", "1", "WindowServer") == NVMTL_VTSTUB_OFF);
    return 0;
}
