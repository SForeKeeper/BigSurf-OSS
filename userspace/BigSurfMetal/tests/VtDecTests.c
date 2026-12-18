#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "../plugin/nvmtl_vtdec.h"

int main(void) {
    // Off unless asked for: no token, another token with the same prefix, a malformed or out-of-range value.
    assert(nvmtl_vtdec_decide("keepsyms=1 bigsurf-metal-vtstub=1", NULL, "VTDecoderXPCService") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_decide(NULL, NULL, "VTDecoderXPCService") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_decide("xbigsurf-metal-vtdec=1", NULL, "a") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=11", NULL, "a") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=5", NULL, "a") == NVMTL_VTDEC_OFF);
    // The token selects back end and registration point, anywhere in the line.
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=1", NULL, "VTDecoderXPCService") == NVMTL_VTDEC_VK_INIT);
    assert(nvmtl_vtdec_decide("-v bigsurf-metal-vtdec=4 keepsyms=1", NULL, "a") == NVMTL_VTDEC_SW_LOAD);
    assert(nvmtl_vtdec_decide("xbigsurf-metal-vtdec=2 bigsurf-metal-vtdec=3", NULL, "a") == NVMTL_VTDEC_VK_LOAD);
    // The environment overrides the boot-arg both ways; a malformed value is off.
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=1", "0", "a") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_decide(NULL, "2", "a") == NVMTL_VTDEC_SW_INIT);
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=1", "on", "a") == NVMTL_VTDEC_OFF);
    // WindowServer never registers it.
    assert(nvmtl_vtdec_decide("bigsurf-metal-vtdec=1", "3", "WindowServer") == NVMTL_VTDEC_OFF);
    assert(nvmtl_vtdec_vulkan(NVMTL_VTDEC_VK_INIT) && nvmtl_vtdec_vulkan(NVMTL_VTDEC_VK_LOAD) && !nvmtl_vtdec_vulkan(NVMTL_VTDEC_SW_LOAD));
    assert(nvmtl_vtdec_at_load(NVMTL_VTDEC_SW_LOAD) && !nvmtl_vtdec_at_load(NVMTL_VTDEC_VK_INIT) && !nvmtl_vtdec_at_load(NVMTL_VTDEC_OFF));
    // ANV_DEBUG gains video-decode once, keeping what is there.
    char b[64];
    assert(nvmtl_vtdec_anv_debug(NULL, b, sizeof b) == 1 && !strcmp(b, "video-decode"));
    assert(nvmtl_vtdec_anv_debug("", b, sizeof b) == 1 && !strcmp(b, "video-decode"));
    assert(nvmtl_vtdec_anv_debug("bo-trace", b, sizeof b) == 1 && !strcmp(b, "bo-trace,video-decode"));
    assert(nvmtl_vtdec_anv_debug("bo-trace,video-decode", b, sizeof b) == 0);
    assert(nvmtl_vtdec_anv_debug("video-decode,x", b, sizeof b) == 0);
    assert(nvmtl_vtdec_anv_debug("no-video-decode-x", b, sizeof b) == 1 && !strcmp(b, "no-video-decode-x,video-decode"));
    assert(nvmtl_vtdec_anv_debug("0123456789012345678901234567890123456789012345678901", b, sizeof b) == -1);
    // #963: a traced session's picture times pass the log's per-format cap with its ring; its running tallies do not.
    assert(nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 pid 554 picture pts 12-23 of 547: 12,37500 13,45833"));
    assert(nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 pid 554 picture ring 12-23 of 547 base=1: 0,1,2"));
    assert(nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 hvc1 ends in a pid 554: 547 samples") && nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 hvc1 idle in a pid 554: 1 samples"));
    assert(!nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 hvc1 running in a pid 554: 60 samples") && !nvmtl_vtdec_keeps("bsvdec_vt: decoder 4 takes hvc1"));
    return 0;
}
