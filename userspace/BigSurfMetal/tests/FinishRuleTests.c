// #921 (SM1) the throttle-finish rule (plugin/nvmtl_finish_rule.h): the decision table, the call-site names, the
// 4-entry verdict table.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra tests/FinishRuleTests.c -o FinishRuleTests && ./FinishRuleTests
#include <assert.h>
#include <stdio.h>
#include "../plugin/nvmtl_finish_rule.h"

int main(void) {
    // Returns at submit only when every condition holds.
    for (int on = 0; on < 2; on++) for (int site = 0; site < 2; site++) for (int err = 0; err < 2; err++)
        for (unsigned inflight = 0; inflight <= 9; inflight++) {
            const nvfr_in in = { on, site, err, inflight, 8 };
            const int want = on && site && !err && inflight < 8 ? NVFR_SUBMITTED : NVFR_WAIT;
            assert(nvfr_decide(&in) == want);
        }
    // 7 parts of other buffers in flight: returns; 8 (the bound) or more: waits; a bound of 0 always waits.
    assert(nvfr_decide(&(nvfr_in){ 1, 1, 0, 7, 8 }) == NVFR_SUBMITTED);
    assert(nvfr_decide(&(nvfr_in){ 1, 1, 0, 8, 8 }) == NVFR_WAIT);
    assert(nvfr_decide(&(nvfr_in){ 1, 1, 0, 0, 0 }) == NVFR_WAIT);
    // The site is finish() called from set_surface(), as dladdr names them (no leading underscore).
    assert(nvfr_site_names("_ZN2CA3OGL12MetalContext6finishEv", "_ZN2CA3OGL12MetalContext11set_surfaceEPNS0_7SurfaceE"));
    assert(!nvfr_site_names("_ZN2CA3OGL12MetalContext11set_surfaceEPNS0_7SurfaceE", "_ZN2CA3OGL12MetalContext6finishEv"));
    assert(!nvfr_site_names("_ZN12MetalContext6FinishEv", "_ZL29desktop_window_effects_updateP9CGXWindowb"));   // SkyLight
    assert(!nvfr_site_names("_ZN2CA3OGL12MetalContext6finishEv", "_ZN2CA3OGL7Context20prepare_destination_Ev"));
    assert(!nvfr_site_names("_ZN2CA3OGL12MetalContext6finishEv", NULL) && !nvfr_site_names(NULL, NULL));
    // Verdicts per address pair; a fifth pair replaces the oldest.
    nvfr_sites t = { 0 };
    int a[6], b[6];
    assert(nvfr_site_get(&t, &a[0], &b[0]) == -1);
    for (int i = 0; i < 4; i++) nvfr_site_put(&t, &a[i], &b[i], i & 1);
    for (int i = 0; i < 4; i++) assert(nvfr_site_get(&t, &a[i], &b[i]) == (i & 1));
    assert(nvfr_site_get(&t, &a[0], &b[1]) == -1);
    nvfr_site_put(&t, &a[4], &b[4], 1);
    assert(nvfr_site_get(&t, &a[4], &b[4]) == 1 && nvfr_site_get(&t, &a[0], &b[0]) == -1);
    assert(nvfr_site_get(&t, &a[1], &b[1]) == 1 && nvfr_site_get(&t, &a[3], &b[3]) == 1);
    nvfr_site_put(&t, &a[5], &b[5], 0);
    assert(nvfr_site_get(&t, &a[5], &b[5]) == 0 && nvfr_site_get(&t, &a[1], &b[1]) == -1 && nvfr_site_get(&t, &a[4], &b[4]) == 1);
    puts("FinishRuleTests: ok");
    return 0;
}
