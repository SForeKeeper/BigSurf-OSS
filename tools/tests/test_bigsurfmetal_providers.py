"""Apply 9003 to D2 libdrm and exercise its real provider loop against fake IOKit."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / 'userspace/BigSurfMetal/patches/9003-libdrm-bigsurf-accel.patch'
USERLAND = Path(os.environ.get('BSXE_XE_USERLAND', ROOT / 'build/xe-userland-005'))

PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int io_connect_t; typedef int io_service_t; typedef int kern_return_t;
#define kIOMainPortDefault 0
#define KERN_SUCCESS 0
#define os_log_error(...) ((void)0)
static int mode, matches, opens, releases, order[2], type_seen;
static const char *IOServiceMatching(const char *p) { return p; }
static int IOServiceGetMatchingService(int port, const char *p) {
 assert(port == 0); int n = !strcmp(p,"BigSurfAccel") ? 1 : !strcmp(p,"BigSurfXeAccel") ? 2 : 0;
 assert(n && matches < 2); order[matches++] = n;
 return (mode == 1 && n == 1) || mode == 3 ? 0 : n;
}
static int IOServiceOpen(int svc, int task, int type, int *conn) {
 assert(task == 42); ++opens; type_seen = type;
 if ((mode == 2 && svc == 1) || mode == 4) { *conn = 999; return 1; }
 *conn = svc == 1 ? 101 : 202; return 0;
}
static int IOObjectRelease(int svc) { assert(svc == 1 || svc == 2); ++releases; return 0; }
static int mach_task_self(void) { return 42; }
'''
SUFFIX = r'''
int main(void) {
 for (mode=0; mode<5; ++mode) {
  matches=opens=releases=type_seen=0; order[0]=order[1]=0;
  int conn=nmx_uc_connect();
  assert(matches == (mode == 0 ? 1 : 2)); assert(order[0] == 1);
  if (matches == 2) assert(order[1] == 2);
  assert(opens == (mode == 3 ? 0 : mode == 2 || mode == 4 ? 2 : 1));
  assert(releases == opens);
  if (opens) assert(type_seen == 'BSXD');
  assert(conn == (mode == 0 ? 101 : mode == 1 || mode == 2 ? 202 : 0));
 }
 puts("provider-priority: PASS"); return 0;
}
'''

class ProviderTests(unittest.TestCase):
    def test_patched_provider_loop(self):
        source = USERLAND / 'src/libdrm/xf86drm.c'
        self.assertTrue(source.is_file(), f'missing D2 source {source}')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); (root / 'xf86drm.c').write_bytes(source.read_bytes())
            subprocess.run(['/usr/bin/patch', '-p1', '-i', str(PATCH)], cwd=root, check=True,
                           capture_output=True, text=True)
            text = (root / 'xf86drm.c').read_text(); start = text.index('static io_connect_t nmx_uc_connect(void)')
            end = text.index('\nstatic io_connect_t nmx_uc_get(', start)
            # The extracted production function is compiled unchanged; only its IOKit boundary is faked.
            harness = root / 'provider.c'; harness.write_text(PREFIX + text[start:end] + SUFFIX)
            binary = root / 'provider'
            subprocess.run(['xcrun', 'clang', '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-multichar',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(harness), '-o', str(binary)],
                           check=True, capture_output=True, text=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn('provider-priority: PASS', result.stdout)

if __name__ == '__main__': unittest.main()
