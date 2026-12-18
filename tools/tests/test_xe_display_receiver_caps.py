#!/usr/bin/env python3
"""#738: run the production receiver-cap collector against a small AUX double.
Run: python3 -I tools/tests/test_xe_display_receiver_caps.py
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
source = (KEXT / 'glue/xe/bsxe_display_xe.c').read_text()
collector = source[source.index('static void bsxe_display_receiver_caps('):
                   source.index('\nint bsxe_display_sample(')]
preamble = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include "bsxe_display.h"
#define DP_DPCD_REV 0
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
struct drm_dp_aux { int unused; };
struct intel_dp { uint8_t dpcd[15]; struct drm_dp_aux aux; };
#define READ_ONCE(x) (x)
static uint32_t bsxe_display_vrr_readout;   /* #839: off, as on a boot without the VRR switches */
static void bsxe_display_vrr_dpcd(struct intel_dp *dp, struct bsxe_display_sample *out) { (void)dp; (void)out; }
static int reads;
static ssize_t result;
static uint8_t base_caps[16] = {0x12, 0x14, 0x84, 1, 2, 3, 4, 0x80, 6, 7, 8, 9, 10, 11, 12, 0xa5};
static ssize_t drm_dp_dpcd_read(struct drm_dp_aux *aux, unsigned offset, void *buf, size_t n)
{
    assert(aux && offset == 0 && n == 16);
    reads++;
    if (result > 0) memcpy(buf, base_caps, (size_t)result);
    return result;
}
'''
cases = r'''
int main(void)
{
    /* Effective receiver cache can be the 0x2200 copy, differing from actual base caps. */
    struct intel_dp dp = { .dpcd = {0x14, 0x1e, 0x84, 0, 0, 0, 0, 0x40} };
    struct bsxe_display_sample s = {0};
    const uint8_t zeros[16] = {0};
    result = 16;
    bsxe_display_receiver_caps(NULL, &s, 1);
    assert(!reads && !s.dpcd_cached_valid && s.dpcd_rc == -ENODATA);
    struct intel_dp empty = {0};
    bsxe_display_receiver_caps(&empty, &s, 1);
    assert(!reads && !s.dpcd_cached_valid && s.dpcd_rc == -ENODATA);

    /* Automatic reports and a dark CRTC never add an AUX transaction or fabricate base caps. */
    s.crtc_active = 1;
    bsxe_display_receiver_caps(&dp, &s, 0);
    assert(!reads && s.dpcd_cached_valid && s.dpcd_rc == -ENODATA);
    assert(!memcmp(s.dpcd_cached, dp.dpcd, 15) && !memcmp(s.dpcd, zeros, 16));
    s.crtc_active = 0;
    bsxe_display_receiver_caps(&dp, &s, 1);
    assert(!reads && s.dpcd_rc == -ENODATA);

    s.crtc_active = 1;
    bsxe_display_receiver_caps(&dp, &s, 1);
    assert(reads == 1 && s.dpcd_cached_valid && s.dpcd_rc == 0);
    assert(!memcmp(s.dpcd_cached, dp.dpcd, 15) && !memcmp(s.dpcd, base_caps, 16));
    assert(s.dpcd_cached[7] == 0x40 && s.dpcd[7] == 0x80);
    assert(s.dpcd[15] == 0xa5);

    /* Short/failed base reads preserve effective cache but never complete16 validity. */
    const ssize_t failures[] = {0, 1, 15, -EIO, -ETIMEDOUT, -ENODEV};
    for (unsigned i = 0; i < sizeof(failures)/sizeof(failures[0]); i++) {
        memset(&s, 0, sizeof(s));
        s.crtc_active = 1;
        result = failures[i];
        bsxe_display_receiver_caps(&dp, &s, 1);
        assert(reads == (int)i + 2 && s.dpcd_cached_valid);
        assert(s.dpcd_rc == (result < 0 ? result : -EIO));
        assert(!memcmp(s.dpcd_cached, dp.dpcd, 15));
        if (result > 0) assert(!memcmp(s.dpcd, base_caps, (size_t)result));
        else assert(!memcmp(s.dpcd, zeros, 16));
    }
    /* Opposite bit6 values also stay tied to their actual sources. */
    dp.dpcd[7] = 0x80;
    base_caps[7] = 0x40;
    memset(&s, 0, sizeof(s));
    s.crtc_active = 1;
    result = 16;
    bsxe_display_receiver_caps(&dp, &s, 1);
    assert(s.dpcd_cached[7] == 0x80 && s.dpcd[7] == 0x40);
    assert(s.dpcd_rc == 0 && reads == 8);
    puts("ReceiverCapsTests: pass (effective/base separation, missing/uninitialized, live/active gate, one 16-byte AUX read, short/error)");
    return 0;
}
'''
vrr_reader = source[source.index('static void bsxe_display_vrr_dpcd('):
                    source.index('\nstatic void bsxe_display_receiver_caps(')]
vrr_preamble = r'''
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include "bsxe_display.h"
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct drm_dp_aux { int unused; };
struct intel_dp { struct drm_dp_aux aux; };
static uint8_t sink[0x2300];
static unsigned order[8], calls, fail_at = ~0u;
static ssize_t drm_dp_dpcd_read(struct drm_dp_aux *aux, unsigned offset, void *buf, size_t n)
{
    assert(aux && offset + n <= sizeof(sink));
    order[calls] = offset;
    if (calls++ == fail_at) return -ETIMEDOUT;
    memcpy(buf, sink + offset, n);
    return (ssize_t)n;
}
'''
vrr_cases = r'''
int main(void)
{
    struct intel_dp dp = {{0}};
    struct bsxe_display_sample s;
    /* the panel's values on the Surface (#738/r14) and a DOWNSPREAD_CTRL with MSA_TIMING_PAR_IGNORE_EN set */
    sink[0x2214] = 0x01; sink[0x070] = 0x03; sink[0x0b0] = 0x00; sink[0x0b1] = 0x11; sink[0x0b2] = 0x22;
    sink[0x02e] = 0x01; sink[0x107] = 0x80; sink[0x106] = 0x55; sink[0x108] = 0x66;
    memset(&s, 0xee, sizeof s);
    bsxe_display_vrr_dpcd(&dp, &s);
    const uint8_t want[7] = {0x01, 0x03, 0x00, 0x11, 0x22, 0x01, 0x80};
    assert(s.vrr_dpcd_rc == 0 && !memcmp(s.vrr_dpcd, want, 7));
    assert(calls == 5 && order[0] == 0x2214 && order[1] == 0x070 && order[2] == 0x0b0 && order[3] == 0x02e &&
           order[4] == 0x107);
    /* the first failure is kept and the later reads still run (one AUX read each) */
    calls = 0; fail_at = 1;
    bsxe_display_vrr_dpcd(&dp, &s);
    assert(calls == 5 && s.vrr_dpcd_rc == -ETIMEDOUT && s.vrr_dpcd[6] == 0x80);
    /* the fields after the byte array keep their offsets: 7 bytes fit the padding the 6 had */
    _Static_assert(offsetof(struct bsxe_display_sample, drrs_has) ==
                   ((offsetof(struct bsxe_display_sample, vrr_dpcd) + 6 + 3) & ~(size_t)3), "layout");
    puts("VrrDpcdTests: pass (0x2214, 0x070, 0x0b0-0x0b2, 0x02e, 0x107 in order; first failure kept)");
    return 0;
}
'''


def build_and_run(tmp, text):
    path = Path(tmp)
    (path / 'test.c').write_text(text)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I' + str(KEXT / 'glue/include'), str(path / 'test.c'),
                    '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)


class VrrDpcdTests(unittest.TestCase):
    def test_vrr_dpcd_reads(self):
        with tempfile.TemporaryDirectory(prefix='bsxe-vrr-dpcd-') as tmp:
            build_and_run(tmp, vrr_preamble + vrr_reader + vrr_cases)


class ReceiverCapsTests(unittest.TestCase):
    def test_receiver_caps(self):
        with tempfile.TemporaryDirectory(prefix='bsxe-receiver-caps-') as tmp:
            path = Path(tmp)
            (path / 'test.c').write_text(preamble + collector + cases)
            subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-I' + str(KEXT / 'glue/include'), str(path / 'test.c'),
                            '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()
