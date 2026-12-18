// #123 bigsurf-metal-opt (nvmtl_opt.h): the mask the plugin reads from kern.bootargs and NVMTL_OPT.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra tests/OptTests.c -o OptTests && ./OptTests
#include <assert.h>
#include "../plugin/nvmtl_opt.h"

int main(void) {
    // Absent: every optimisation off (kit 021).
    assert(nvmtl_opt_decide(NULL, NULL) == 0);
    assert(nvmtl_opt_decide("", NULL) == 0);
    assert(nvmtl_opt_decide("keepsyms=1 bigsurf-metal-early=0", NULL) == 0);
    // 0, each bit alone, all bits; decimal and hex.
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0", NULL) == 0);
    const uint32_t bits[] = { NVMTL_OPT_FB_CACHE, NVMTL_OPT_WIDE_CLEAR, NVMTL_OPT_FENCE_REUSE, NVMTL_OPT_SAMPLER_ARRAYS, NVMTL_OPT_PSO_SKIP };
    const char *dec[] = { "bigsurf-metal-opt=1", "bigsurf-metal-opt=2", "bigsurf-metal-opt=4", "bigsurf-metal-opt=8", "bigsurf-metal-opt=16" };
    const char *hex[] = { "bigsurf-metal-opt=0x1", "bigsurf-metal-opt=0x02", "bigsurf-metal-opt=0x4", "bigsurf-metal-opt=0X8", "bigsurf-metal-opt=0x10" };
    for (int i = 0; i < 5; i++) { assert(nvmtl_opt_decide(dec[i], NULL) == bits[i]); assert(nvmtl_opt_decide(hex[i], NULL) == bits[i]); }
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x40", NULL) == NVMTL_OPT_SET_LEAN);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x80", NULL) == NVMTL_OPT_HEAP_TEX);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x3f", NULL) == (0xfffu & ~(NVMTL_OPT_SET_LEAN | NVMTL_OPT_HEAP_TEX | NVMTL_OPT_TAB_PUSH | NVMTL_OPT_SAMP_HEAP | NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x7f", NULL) == (0xfffu & ~(NVMTL_OPT_HEAP_TEX | NVMTL_OPT_TAB_PUSH | NVMTL_OPT_SAMP_HEAP | NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0xff", NULL) == (0xfffu & ~(NVMTL_OPT_TAB_PUSH | NVMTL_OPT_SAMP_HEAP | NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=255", NULL) == (0xfffu & ~(NVMTL_OPT_TAB_PUSH | NVMTL_OPT_SAMP_HEAP | NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x100", NULL) == NVMTL_OPT_TAB_PUSH);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=256", NULL) == NVMTL_OPT_TAB_PUSH);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x1ff", NULL) == (0xfffu & ~(NVMTL_OPT_SAMP_HEAP | NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x200", NULL) == NVMTL_OPT_SAMP_HEAP);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x3ff", NULL) == (0xfffu & ~(NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=1023", NULL) == (0xfffu & ~(NVMTL_OPT_FINISH_THROTTLE | NVMTL_OPT_MEM_BUCKET)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x400", NULL) == NVMTL_OPT_FINISH_THROTTLE);   // #921
    assert(nvmtl_opt_decide("bigsurf-metal-opt=1024", NULL) == NVMTL_OPT_FINISH_THROTTLE);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x7ff", NULL) == (0xfffu & ~NVMTL_OPT_MEM_BUCKET));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=2047", NULL) == (0xfffu & ~NVMTL_OPT_MEM_BUCKET));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x800", NULL) == NVMTL_OPT_MEM_BUCKET);   // #922 SM2
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0xfff", NULL) == 0xfffu);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=4095", NULL) == 0xfffu);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x1000", NULL) == NVMTL_OPT_FP_CONTRACT);   // #923 SM3 D2
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x1fff", NULL) == (0x7fffu & ~(NVMTL_OPT_CONST_REORDER | NVMTL_OPT_FP16_MODE_ON_USE)));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x2000", NULL) == NVMTL_OPT_CONST_REORDER);   // #923 SM3 D3
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x3fff", NULL) == (0x7fffu & ~NVMTL_OPT_FP16_MODE_ON_USE));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x4000", NULL) == NVMTL_OPT_FP16_MODE_ON_USE);   // #923 SM3 D1
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x7fff", NULL) == (NVMTL_OPT_ALL & ~NVMTL_OPT_SAMPVAR_AT_CREATE));
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x8000", NULL) == NVMTL_OPT_SAMPVAR_AT_CREATE);   // #892
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0xffff", NULL) == NVMTL_OPT_ALL);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=65535", NULL) == NVMTL_OPT_ALL);
    assert(nvmtl_opt_decide(NULL, "0x3ff") == 0x3ff);   // NVMTL_OPT=0x3ff: everything but the throttle return
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x13", NULL) == (NVMTL_OPT_FB_CACHE | NVMTL_OPT_WIDE_CLEAR | NVMTL_OPT_PSO_SKIP));
    // Invalid: unknown bit, garbage, empty value, sign, trailing junk, bare 0x -> 0 (all off), never a partial mask.
    const char *bad[] = { "bigsurf-metal-opt=0x10000", "bigsurf-metal-opt=0x1ffff", "bigsurf-metal-opt=65536", "bigsurf-metal-opt=x",
                          "bigsurf-metal-opt=", "bigsurf-metal-opt= 1", "bigsurf-metal-opt=-1", "bigsurf-metal-opt=+1",
                          "bigsurf-metal-opt=1x", "bigsurf-metal-opt=0x", "bigsurf-metal-opt=0xg", "bigsurf-metal-opt=1,2",
                          "bigsurf-metal-opt=99999999999999999999999" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) assert(nvmtl_opt_decide(bad[i], NULL) == 0);
    // Token boundaries: only a whole token counts; the value ends at a space, tab or newline.
    assert(nvmtl_opt_decide("-v bigsurf-metal-opt=0x5 debug=0", NULL) == 0x5);
    assert(nvmtl_opt_decide("a=1\tbigsurf-metal-opt=4\n", NULL) == 4);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=8", NULL) == 8);
    assert(nvmtl_opt_decide("xbigsurf-metal-opt=0x1f", NULL) == 0);
    assert(nvmtl_opt_decide("nobigsurf-metal-opt=3 bigsurf-metal-early=3", NULL) == 0);
    assert(nvmtl_opt_decide("bigsurf-metal-opts=3", NULL) == 0);
    assert(nvmtl_opt_decide("bigsurf-metal-opt-x=3", NULL) == 0);
    assert(nvmtl_opt_decide("xbigsurf-metal-opt=1 bigsurf-metal-opt=2", NULL) == 2);   // the whole token after the prefixed one
    // NVMTL_OPT wins over the boot-arg, also when it is 0 or invalid.
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x1f", "0") == 0);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=0x1f", "junk") == 0);
    assert(nvmtl_opt_decide(NULL, "0x4") == 4);
    assert(nvmtl_opt_decide("bigsurf-metal-opt=1", "") == 0);
    return 0;
}
