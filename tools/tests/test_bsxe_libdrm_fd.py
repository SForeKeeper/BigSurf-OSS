"""Over-validation audit F-06/F-10: the staged libdrm binds a fd
to its IOKit DRM client once and makes no fstat(2) per ioctl; its sandbox token is a pipe.

Builds userspace/BigSurfXe/tests/libdrm_fd_tests.c and the test-only interposer libdrm_fd_interpose.c (fstat/ioctl
counters, open/opendir denial, a stand-in for BigSurfXeAccel's 'BSXD' user client) as x86_64 against the B1 build in
BSXE_XE_USERLAND (default: the newest passing build/xe-userland-NNN) and runs it under Rosetta with the interposer
inserted. Skips when that build or Rosetta is missing. Nothing touches a GPU or the IOKit registry.
"""

import json
import os
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def latest_userland():
    """The newest passing B1 build (as tools/tests/test_xe_drm_shim.py chooses it)."""
    builds = []
    for path in (ROOT / 'build').glob('xe-userland-[0-9][0-9][0-9]'):
        try:
            if json.loads((path / 'build.json').read_text()).get('pass') is True:
                builds.append(path)
        except (OSError, ValueError):
            continue
    return max(builds, key=lambda p: p.name) if builds else ROOT / 'build/xe-userland-005'


def rosetta():
    return platform.system() == 'Darwin' and (platform.machine() == 'x86_64' or subprocess.run(
        ['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0)


USERLAND = Path(os.environ.get('BSXE_XE_USERLAND', latest_userland()))
TESTS = ROOT / 'userspace/BigSurfXe/tests'
XCODE = Path('/Applications/Xcode.app/Contents/Developer')
TARGET = 'x86_64-apple-macos14.4'
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Wshadow', '-Wformat=2', '-Wconversion', '-Wno-sign-conversion',
            '-Wstrict-prototypes']
CALLS = 1000
RESULT = None


def build_and_run(userland, out):
    env = {'PATH': '/usr/bin:/bin:/usr/sbin:/sbin', 'HOME': os.environ.get('HOME', '/tmp'),
           'DEVELOPER_DIR': os.environ.get('DEVELOPER_DIR', str(XCODE))}
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, env=env).strip()
    lib = userland / 'stage/lib'
    include = userland / 'root/opt/bigsurf-xe/include'
    common = ['xcrun', 'clang', '-target', TARGET, '-isysroot', sdk, '-std=c17', '-O1', '-g', *WARNINGS]
    interposer = out / 'libdrm_fd_interpose.dylib'
    subprocess.run([*common, '-dynamiclib', f'-Wl,-install_name,{interposer}', str(TESTS / 'libdrm_fd_interpose.c'),
                    '-framework', 'IOKit', '-framework', 'CoreFoundation', '-o', str(interposer)], check=True, env=env)
    probe = out / 'libdrm_fd_tests'
    subprocess.run([*common, f'-I{include}', f'-I{include / "libdrm"}', f'-I{TESTS}', str(TESTS / 'libdrm_fd_tests.c'),
                    str(lib / 'libdrm.2.dylib'), str(interposer), f'-Wl,-rpath,{lib}', '-o', str(probe)],
                   check=True, env=env)
    run_env = {'PATH': env['PATH'], 'HOME': env['HOME'], 'DYLD_INSERT_LIBRARIES': str(interposer)}
    done = subprocess.run([str(probe)], capture_output=True, text=True, env=run_env, timeout=60)
    if done.returncode != 0:
        raise AssertionError(f'libdrm_fd_tests exit {done.returncode}: {done.stderr}')
    return json.loads(done.stdout.strip().splitlines()[-1])


def setUpModule():
    global RESULT
    if not (USERLAND / 'stage/lib/libdrm.2.dylib').exists() or not rosetta():
        raise unittest.SkipTest(f'needs a B1 build at {USERLAND} and Rosetta')
    with tempfile.TemporaryDirectory(prefix='bsxe-libdrm-fd-') as tmp:
        RESULT = build_and_run(USERLAND, Path(tmp))


class FdBindingTests(unittest.TestCase):
    def test_unbound_fd_reaches_ioctl_without_fstat(self):
        r = RESULT['unbound']
        self.assertEqual(r['calls'], {'fstat': 0, 'ioctl': CALLS, 'uc_open': 0, 'uc_call': 0, 'uc_close': 0})
        self.assertEqual(r['ok'], 0)
        self.assertNotEqual(r['errno'], 1)          # never EPERM: /dev/null refuses a DRM ioctl otherwise

    def test_token_is_a_bound_pipe_and_its_ioctls_make_no_syscall(self):
        r = RESULT['token']
        self.assertTrue(r['fifo'])
        self.assertTrue(r['cloexec'])
        self.assertEqual(r['open'], {'fstat': 0, 'ioctl': 0, 'uc_open': 1, 'uc_call': 0, 'uc_close': 0})
        self.assertEqual((r['ok'], r['errno']), (CALLS, 0))
        self.assertEqual(r['calls'], {'fstat': 0, 'ioctl': 0, 'uc_open': 0, 'uc_call': CALLS, 'uc_close': 0})

    def test_token_describes_the_render_node_through_its_client(self):
        r = RESULT['token']
        self.assertEqual(r['get_device'], 0)
        self.assertEqual((r['node'], r['render'], r['vendor'], r['device']), ('/dev/dri/renderD128', True, 0x8086,
                                                                              0x64a0))
        # drmGetDevice2's own fstat (upstream libdrm makes it too), one GET_PCIINFO through the bound client
        self.assertEqual(r['get_device_counts'], {'fstat': 1, 'ioctl': 0, 'uc_open': 0, 'uc_call': 1, 'uc_close': 0})

    def test_drm_nmx_close_closes_the_client(self):
        self.assertTrue(RESULT['drmNmxClose'])
        self.assertEqual(RESULT['token']['close'], {'fstat': 0, 'ioctl': 0, 'uc_open': 0, 'uc_call': 0,
                                                    'uc_close': 1})
        r = RESULT['reopened']
        self.assertTrue(r['same_fd'])
        self.assertEqual(r['calls'], {'fstat': 0, 'ioctl': 1, 'uc_open': 0, 'uc_call': 0, 'uc_close': 0})

    def test_first_eperm_binds_once(self):
        r = RESULT['eperm']
        self.assertEqual((r['ok'], r['errno']), (CALLS, 0))
        # one ioctl(2) refused, one fstat for the file type, one client; every call after goes to it
        self.assertEqual(r['calls'], {'fstat': 1, 'ioctl': 1, 'uc_open': 1, 'uc_call': CALLS, 'uc_close': 0})
        self.assertEqual(r['close'], {'fstat': 0, 'ioctl': 0, 'uc_open': 0, 'uc_call': 0, 'uc_close': 1})

    def test_open_drops_a_binding_close2_left(self):
        r = RESULT['stale']
        self.assertTrue(r['same_fd'])
        self.assertEqual(r['open'], {'fstat': 0, 'ioctl': 0, 'uc_open': 0, 'uc_call': 0, 'uc_close': 1})
        self.assertEqual(r['calls'], {'fstat': 0, 'ioctl': 1, 'uc_open': 0, 'uc_call': 0, 'uc_close': 0})

    def test_denied_dri_directory_enumerates_the_render_node(self):
        r = RESULT['enumerate']
        self.assertEqual((r['count'], r['node'], r['vendor'], r['device']), (1, '/dev/dri/renderD128', 0x8086,
                                                                              0x64a0))
        self.assertEqual(r['calls'], {'fstat': 0, 'ioctl': 0, 'uc_open': 1, 'uc_call': 1, 'uc_close': 1})


class PatchShapeTests(unittest.TestCase):
    """The staged libdrm carries one token mechanism (A-OV-2): no dladdr, no /dev/null fallback."""

    def test_token_fallbacks_are_gone(self):
        source = (USERLAND / 'src/libdrm/xf86drm.c').read_text()
        darwin = source[source.index('static io_connect_t nmx_uc_conn[OPEN_MAX];'):]
        self.assertNotIn('dladdr', darwin)
        self.assertNotIn('"/dev/null"', darwin)
        self.assertNotIn('nmx_ucs;', darwin)


if __name__ == '__main__':
    unittest.main()
