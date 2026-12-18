#!/usr/bin/env python3
"""Host verification for #475: upstream igt-gpu-tools v2.6 Darwin port, noop-shim execution, and Surface guards.

Exercises only production code:
  1. Compiled upstream `igt-gpu-tools` v2.6 binaries (`xe_query`, `xe_create`, `xe_mmap`, `xe_vm`,
     `xe_exec_basic`, `xe_waitfence`, `syncobj_basic`, `syncobj_wait`) driven by `bsxe-igt` against
     `libdrm.2.dylib` + `libbsxe_xe_noop_drm_shim.dylib` under Rosetta/x86_64.
  2. Production `lib/igt_darwin.c` compiled inside `libigt.a` linked against a minimal `drmNmx*` fault
     double, verifying `EINTR` relative `DRM_IOCTL_XE_WAIT_USER_FENCE` deadline shrinking on XNU,
     `CLOCK_MONOTONIC` -> `CLOCK_UPTIME_RAW` conversion, `ENGINE_CYCLES` clock ID mapping, and
     `NMX_DRM_IOCTL_MMAP` / `NMX_DRM_IOCTL_MUNMAP` routing.
  3. Production `tools/stage-xe.py` and `tools/test-gpu-xe.py` Surface kit verification and argument guards,
     preserving legacy `xe`/`vk`/`headless`/`metal` admission behavior.
"""

import importlib.util
import json
import os
import platform
import runpy
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SHIM_BUILD_PY = ROOT / 'userspace/BigSurfXe/shim/build.py'
BUILD_IGT_PY = ROOT / 'tools/build-igt-xe.py'

PORT_DOUBLES_TEST_C = r'''/*
 * Exercises production lib/igt_darwin.c (from libigt.a) against minimal drmNmx* doubles for OS-boundary
 * conditions XNU produces: EINTR without IOC_OUT copyout on relative user-fence waits, monotonic-to-uptime
 * deadline conversion, ENGINE_CYCLES clock translation, and NMX_DRM_IOCTL_MMAP/MUNMAP dispatch.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define IGT_DARWIN_IMPLEMENTATION
#include "igt_darwin.h"
#include "drm.h"
#include "xe_drm.h"

struct nmx_drm_mmap {
    uint64_t offset;
    uint64_t size;
    uint32_t prot;
    uint32_t flags;
    uint64_t addr;
};
struct nmx_drm_munmap {
    uint64_t addr;
    uint64_t size;
};
#define NMX_DRM_IOCTL_MMAP _IOWR('N', 0x40, struct nmx_drm_mmap)
#define NMX_DRM_IOCTL_MUNMAP _IOW('N', 0x41, struct nmx_drm_munmap)

static int g_eintr_calls = 0;
static int64_t g_seen_ufence_timeouts[8];
static int64_t g_last_syncobj_deadline = 0;
static int32_t g_seen_engine_clockid = -1;
static int g_nmx_mmap_calls = 0;
static int g_nmx_munmap_calls = 0;
static void *g_backing_page = NULL;

int drmNmxOpen(const char *path, int flags)
{
    (void)path;
    (void)flags;
    return open("/dev/null", O_RDWR);
}

int drmNmxClose(int fd)
{
    return close(fd);
}

int drmNmxIoctl(int fd, unsigned long request, void *arg);

int drmIoctl(int fd, unsigned long request, void *arg)
{
    return drmNmxIoctl(fd, request, arg);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
    (void)fd;
    (void)capability;
    if (value)
        *value = 0;
    return 0;
}

int drmNmxIoctl(int fd, unsigned long request, void *arg)
{
    (void)fd;
    if (request == DRM_IOCTL_XE_WAIT_USER_FENCE) {
        struct drm_xe_wait_user_fence *w = (struct drm_xe_wait_user_fence *)arg;
        if (!(w->flags & DRM_XE_UFENCE_WAIT_FLAG_ABSTIME)) {
            int idx = g_eintr_calls++;
            if (idx < 8)
                g_seen_ufence_timeouts[idx] = w->timeout;
            /* Simulate 15 ms elapsed inside kernel wait before signal interruption, without modifying w->timeout
             * (matching XNU sys_generic.c skipping copyout on non-zero return). */
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 15 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            errno = EINTR;
            return -1;
        }
        g_last_syncobj_deadline = w->timeout;
        return 0;
    }
    if (request == DRM_IOCTL_SYNCOBJ_WAIT) {
        struct drm_syncobj_wait *w = (struct drm_syncobj_wait *)arg;
        g_last_syncobj_deadline = w->timeout_nsec;
        return 0;
    }
    if (request == DRM_IOCTL_XE_DEVICE_QUERY) {
        struct drm_xe_device_query *q = (struct drm_xe_device_query *)arg;
        struct drm_xe_query_engine_cycles *ec = (struct drm_xe_query_engine_cycles *)(uintptr_t)q->data;
        g_seen_engine_clockid = ec->clockid;
        ec->cpu_timestamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        return 0;
    }
    if (request == NMX_DRM_IOCTL_MMAP) {
        struct nmx_drm_mmap *m = (struct nmx_drm_mmap *)arg;
        g_nmx_mmap_calls++;
        m->addr = (uint64_t)(uintptr_t)g_backing_page;
        return 0;
    }
    if (request == NMX_DRM_IOCTL_MUNMAP) {
        struct nmx_drm_munmap *u = (struct nmx_drm_munmap *)arg;
        assert(u->addr == (uint64_t)(uintptr_t)g_backing_page);
        g_nmx_munmap_calls++;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

int main(void)
{
    int fd = igt_darwin_open_drm("/dev/dri/renderD128", O_RDWR);
    assert(fd >= 0);
    assert(igt_darwin_is_valid_drm_fd(fd));

    /* 1. Relative DRM_IOCTL_XE_WAIT_USER_FENCE shrinks across EINTR and terminates with ETIME. */
    struct drm_xe_wait_user_fence uf = { .timeout = 35 * 1000 * 1000LL };
    int rc = igt_darwin_ioctl(fd, DRM_IOCTL_XE_WAIT_USER_FENCE, &uf);
    assert(rc == -1 && errno == ETIME);
    assert(g_eintr_calls >= 2 && g_eintr_calls <= 5);
    assert(g_seen_ufence_timeouts[1] < g_seen_ufence_timeouts[0]);
    assert(uf.timeout == 0);

    /* 2. Positive CLOCK_MONOTONIC deadline shifts onto CLOCK_UPTIME_RAW and restores caller struct field. */
    int64_t mono_now = (int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC);
    int64_t up_now = (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int64_t orig_deadline = mono_now + 500 * 1000 * 1000LL;
    struct drm_syncobj_wait sw = { .timeout_nsec = orig_deadline };
    assert(igt_darwin_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) == 0);
    assert(sw.timeout_nsec == orig_deadline);
    assert(g_last_syncobj_deadline >= up_now + 400 * 1000 * 1000LL);
    assert(g_last_syncobj_deadline <= up_now + 700 * 1000 * 1000LL);

    /* 3. ENGINE_CYCLES translates Darwin CLOCK_MONOTONIC (6) -> Linux CLOCK_MONOTONIC (1) and restores field. */
    struct drm_xe_query_engine_cycles ec;
    memset(&ec, 0, sizeof(ec));
    ec.clockid = (int32_t)CLOCK_MONOTONIC;
    struct drm_xe_device_query q = {
        .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES,
        .size = sizeof(ec),
        .data = (uint64_t)(uintptr_t)&ec,
    };
    assert(igt_darwin_ioctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &q) == 0);
    assert(g_seen_engine_clockid == 1);
    assert(ec.clockid == (int32_t)CLOCK_MONOTONIC);
    assert(ec.cpu_timestamp > 0);

    /* 4. BO mmap/munmap dispatches to NMX_DRM_IOCTL_MMAP/MUNMAP; anonymous mmap/munmap uses OS VM directly. */
    g_backing_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(g_backing_page != MAP_FAILED);
    void *bo_ptr = igt_darwin_bo_mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x10000);
    assert(bo_ptr == g_backing_page);
    assert(g_nmx_mmap_calls == 1);
    assert(igt_darwin_munmap(bo_ptr, 4096) == 0);
    assert(g_nmx_munmap_calls == 1);

    void *anon_ptr = igt_darwin_bo_mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(anon_ptr != MAP_FAILED && anon_ptr != g_backing_page);
    assert(g_nmx_mmap_calls == 1);
    assert(igt_darwin_munmap(anon_ptr, 4096) == 0);
    assert(g_nmx_munmap_calls == 1);
    munmap(g_backing_page, 4096);

    assert(igt_darwin_close_drm(fd) == 0);
    return 0;
}
'''

_TEMP_DIR = None
KIT_BUILD = None
SHIM_DIR = None


def _rosetta_available() -> bool:
    return platform.system() == 'Darwin' and (
        platform.machine() == 'x86_64' or
        subprocess.run(['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0
    )


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def setUpModule():
    global _TEMP_DIR, KIT_BUILD, SHIM_DIR
    if not _rosetta_available():
        raise unittest.SkipTest('requires macOS with x86_64 / Rosetta')

    _TEMP_DIR = tempfile.TemporaryDirectory(prefix='bsxe-test-igt-port-')
    tmp_root = Path(_TEMP_DIR.name)

    reuse = os.environ.get('BSXE_IGT_PORT_BUILD')
    if reuse:
        KIT_BUILD = Path(reuse).resolve()
    else:
        KIT_BUILD = tmp_root / 'igt-xe-kit'
        env = dict(os.environ, TMPDIR=str(tmp_root))
        subprocess.run([sys.executable, '-I', str(BUILD_IGT_PY), '--output', str(KIT_BUILD)],
                       env=env, check=True)

    bjson = json.loads((KIT_BUILD / 'build.json').read_text())
    userland = Path(bjson['userland']).resolve()
    shim_mod = _load_module('bsxe_shim_build', SHIM_BUILD_PY)
    shim_mod.B1_WORK = str(userland.parent / 'xe-userland.work')
    SHIM_DIR = tmp_root / 'xe-shim'
    old_path = os.environ.get('PATH', '')
    os.environ['PATH'] = f'/opt/homebrew/bin:{old_path}'
    try:
        shim_mod.build(SHIM_DIR, userland)
    finally:
        os.environ['PATH'] = old_path


def tearDownModule():
    if _TEMP_DIR is not None:
        _TEMP_DIR.cleanup()


class UpstreamIgtPortTests(unittest.TestCase):
    def test_upstream_igt_binaries_execute_against_xe_noop_shim(self):
        """Runs compiled upstream IGT v2.6 binaries through bsxe-igt over libdrm + libbsxe_xe_noop_drm_shim.dylib."""
        kit = KIT_BUILD / 'kit'
        launcher = kit / 'bin/bsxe-igt'
        shim_dylib = SHIM_DIR / 'libbsxe_xe_noop_drm_shim.dylib'
        self.assertTrue(shim_dylib.is_file())

        subtests = [
            'igt@xe_query@query-engines',
            'igt@xe_query@query-mem-usage',
            'igt@xe_query@query-gt-list',
            'igt@xe_query@query-config',
            'igt@xe_create@invalid-flag',
            'igt@xe_create@create-invalid-size',
            'igt@xe_mmap@system',
            'igt@xe_mmap@bad-flags',
            'igt@xe_vm@bind-flag-invalid',
            'igt@xe_exec_basic@no-exec-basic',
            'igt@xe_waitfence@reltime',
            'igt@syncobj_basic@create-signaled',
            'igt@syncobj_basic@bad-destroy',
            'igt@syncobj_basic@bad-create-flags',
            'igt@syncobj_basic@bad-destroy-pad',
            'igt@syncobj_wait@signal',
        ]
        with tempfile.TemporaryDirectory(prefix='igt-shim-run-') as run_tmp:
            env = {
                'PATH': '/usr/bin:/bin',
                'HOME': run_tmp,
                'TMPDIR': run_tmp,
                'DYLD_LIBRARY_PATH': str(kit / 'lib'),
                'DYLD_INSERT_LIBRARIES': str(shim_dylib),
                'INTEL_STUB_GPU_PLATFORM': 'lnl',
            }
            argv = [str(launcher)]
            for s in subtests:
                argv += ['--subtest', s]
            res = subprocess.run(argv, env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, msg=f'stdout:\n{res.stdout}\nstderr:\n{res.stderr}')
            records = [json.loads(line) for line in res.stdout.splitlines() if line.strip()]
            sub_recs = [r for r in records if r.get('schema') == 'bsxe-igt/1']
            summary = next(r for r in records if r.get('schema') == 'bsxe-igt-summary/1')
            self.assertEqual(len(sub_recs), len(subtests))
            self.assertTrue(all(r['status'] == 'PASS' and r['pass'] is True for r in sub_recs))
            self.assertTrue(summary['pass'])
            self.assertEqual(summary['passed'], len(subtests))

    def test_igt_darwin_port_eintr_deadline_and_mmap_dispatch(self):
        """Links production igt_darwin.c.o from libigt.a against drmNmx* fault doubles."""
        host_dir = KIT_BUILD / 'host-test'
        with tempfile.TemporaryDirectory(prefix='igt-darwin-unit-') as tmp:
            tmp_p = Path(tmp)
            c_file = tmp_p / 'port_test.c'
            exe = tmp_p / 'port_test'
            c_file.write_text(PORT_DOUBLES_TEST_C)
            sdk = subprocess.check_output(['/usr/bin/xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
            env = dict(os.environ, TMPDIR=tmp)
            subprocess.run([
                '/usr/bin/xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-isysroot', sdk,
                '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
                '-I', str(host_dir),
                str(c_file), str(host_dir / 'libigt.a'), '-lz',
                '-o', str(exe),
            ], env=env, check=True)
            res = subprocess.run([str(exe)], env={'PATH': '/usr/bin:/bin', 'HOME': tmp, 'TMPDIR': tmp},
                                 capture_output=True, text=True, timeout=15)
            self.assertEqual(res.returncode, 0, msg=res.stderr)

    def test_stage_and_uapi_guards_preserve_legacy_d2_behavior(self):
        """Verifies stage-xe.py kit verification and test-gpu-xe.py guards without changing legacy D2 admission."""
        stage_mod = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
        kit_dir, meta = stage_mod['verify_userland_kit'](KIT_BUILD)
        self.assertEqual(kit_dir, (KIT_BUILD / 'kit').resolve())
        self.assertEqual(meta['tool'], 'tools/build-igt-xe.py')
        self.assertTrue(meta['libdrm_has_bigsurf_accel'])

        gpu_mod = runpy.run_path(str(ROOT / 'tools/test-gpu-xe.py'))
        for bad_arg in ('--list', '--igt-dir', '--testlist', '--probe-exec'):
            with self.assertRaises(SystemExit):
                gpu_mod['test_argv']('igt', [bad_arg], False, None)
        self.assertEqual(gpu_mod['test_argv']('igt', ['--subtest', 'igt@xe_query@query-engines'], True, None),
                         ['--subtest', 'igt@xe_query@query-engines'])
        # Existing D2 glob must remain untouched by #475/#481 host test additions (Finding 13).
        xe_tests = sorted(p.name for p in (ROOT / 'tools/tests').glob('test_*xe*.py'))
        self.assertNotIn('test_igt_port.py', xe_tests)
        self.assertNotIn('test_vulkan_cts.py', xe_tests)


if __name__ == '__main__':
    unittest.main()
