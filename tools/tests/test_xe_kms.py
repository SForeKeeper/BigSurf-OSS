"""#107 S2 B3/B4: the KMS bridge and the Linux code it relies on, on the host.

KmsBridgeTests: glue/xe/bsxe_kms_bridge.c on a DRM double with two CRTCs (three for #127 X4's joiner) and three
connectors, with Linux's event and fence delivery (drm_file.c, drm_vblank.c, drm_crtc.c) cut in. EventFenceTests:
those Linux functions alone on a fileless event with an out fence. SetupCommitTests: Linux's stall_checks, drm_atomic_helper_setup_commit and
drm_atomic_helper_wait_for_dependencies. TakeoverTests: E-DISP-INIT's block test and the takeover probe checks. FlipLastTests: the #704 last-flip sysctl handler.
FlipHeadsTests: the #705 per-slot flip sysctl handler. DsbPoolTests: the #741 per-pipe DSB buffer pool on a buffer
object double (fork edits applied; the pristine text is the control).
Run: python3 -I tools/tests/test_xe_kms.py
"""
import importlib.util
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
BASE = KEXT / 'tests/kms'
DRM = KEXT / 'vendor/drm-kmod/drivers/gpu/drm'
R0_INPUTS = ROOT / 'private/lane-c/r0/boot1/inputs'


def cut(text, start, end, include_end=False):
    a = text.index(start)
    b = text.index(end, a)
    return text[a:b + (len(end) if include_end else 0)]


def display_source(file):
    spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
    fx = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fx)
    rel = str((DRM / file).relative_to(KEXT))
    text = (KEXT / rel).read_text()
    for edit in fx.load(KEXT / 'fork_edits.py'):
        if edit.path == rel:
            text, _ = fx._apply_one(text, edit)
    return text


def event_fence():
    f = display_source('drm_file.c')
    v = (DRM / 'drm_vblank.c').read_text()
    c = (DRM / 'drm_crtc.c').read_text()
    return '\n'.join([
        cut(f, 'void drm_event_cancel_free(', 'EXPORT_SYMBOL(drm_event_cancel_free);'),
        cut(f, 'static void drm_send_event_helper(', '/**\n * drm_send_event_timestamp_locked'),
        cut(f, 'void drm_send_event_timestamp_locked(', 'EXPORT_SYMBOL(drm_send_event_timestamp_locked);'),
        cut(f, 'void drm_send_event_locked(', 'EXPORT_SYMBOL(drm_send_event_locked);'),
        cut(v, 'static void send_vblank_event(', '/**\n * drm_crtc_arm_vblank_event'),
        cut(v, 'void drm_crtc_send_vblank_event(', 'EXPORT_SYMBOL(drm_crtc_send_vblank_event);'),
        cut(c, 'static const struct dma_fence_ops drm_crtc_fence_ops;', '/**\n * DOC: standard CRTC properties'),
    ])


def setup_commit():
    h = (DRM / 'drm_atomic_helper.c').read_text()
    a = (DRM / 'drm_atomic.c').read_text()
    return '\n'.join([
        cut(a, 'int drm_crtc_commit_wait(', 'EXPORT_SYMBOL(drm_crtc_commit_wait);'),
        cut(h, 'static int stall_checks(', 'int drm_atomic_helper_setup_commit('),
        cut(h, 'int drm_atomic_helper_setup_commit(', 'EXPORT_SYMBOL(drm_atomic_helper_setup_commit);'),
        cut(h, 'void drm_atomic_helper_wait_for_dependencies(', 'EXPORT_SYMBOL(drm_atomic_helper_wait_for_dependencies);'),
    ])


def fb_pin():
    """#108 R2: xe's display pin and unpin of a framebuffer's GGTT node, and the bridge's one bind per framebuffer."""
    pin = (KEXT / 'vendor/linux-6.14/drivers/gpu/drm/xe/display/xe_fb_pin.c').read_text()
    fb = (KEXT / 'glue/xe/bsxe_kms_fb.c').read_text()
    return (cut(pin, 'static int __xe_pin_fb_vma_ggtt(', 'static struct i915_vma *__xe_pin_fb_vma('),
            cut(pin, 'static void __xe_unpin_fb_vma(', '\nstruct i915_vma *\nintel_fb_pin_to_ggtt('),
            cut(fb, 'static void bsxe_kms_ggtt_bind(', '/* end of bsxe_kms_ggtt_bind */'))


def ggtt_map():
    """#108 R2: xe_ggtt_map_bo pristine and with fork edit E-GGTT-MAP-CURSOR, and what it calls."""
    import runpy
    xe = KEXT / 'vendor/linux-6.14/drivers/gpu/drm/xe'
    g = (xe / 'xe_ggtt.c').read_text()
    cur = (xe / 'xe_res_cursor.h').read_text()
    bo = (xe / 'xe_bo.c').read_text()
    rows = []
    runpy.run_path(str(KEXT / 'fork_edits.py'), init_globals={
        'Edit': lambda *a: rows.append(a), 'Cut': lambda *a: None})
    pristine = cut(g, 'void xe_ggtt_map_bo(struct xe_ggtt *ggtt, struct xe_bo *bo)\n{', '\nstatic int __xe_ggtt_insert_bo_at(')
    edited = pristine
    for row in rows:
        if row[0] == 'E-GGTT-MAP-CURSOR' and row[2] in edited:
            edited = edited.replace(row[2], row[3])
    assert edited != pristine
    cursor = '\n'.join([cut(cur, 'struct xe_res_cursor {', '};', True),
                        cut(cur, 'static inline void __xe_res_sg_next(', '/**\n * xe_res_first_sg'),
                        cut(cur, 'static inline void xe_res_first_sg(', '/**\n * xe_res_next'),
                        cut(cur, 'static inline void xe_res_next(', '/**\n * xe_res_dma'),
                        cut(cur, 'static inline u64 xe_res_dma(', '\n}\n', True)])
    addr = cut(bo, 'dma_addr_t __xe_bo_addr(', 'dma_addr_t xe_bo_addr(') + cut(bo, 'dma_addr_t xe_bo_addr(', '\n}\n', True)
    encode = cut(g, 'static u64 xelp_ggtt_pte_encode_bo(', 'static unsigned int probe_gsm_size(')
    return cursor, addr, encode, pristine.replace('void xe_ggtt_map_bo(', 'static void pristine_xe_ggtt_map_bo(', 1), \
        edited.replace('void xe_ggtt_map_bo(', 'static void xe_ggtt_map_bo(', 1)


def mode_sort():
    """#362: drm_mode_compare and drm_mode_sort, the shim's list_sort with fork edit E-LKPI-LIST-SORT, NullMoth's
    qsort_r (renamed off the host's)."""
    import runpy
    rows = []
    runpy.run_path(str(KEXT / 'fork_edits.py'), init_globals={
        'Edit': lambda *a: rows.append(a), 'Cut': lambda *a: None})
    compat = (KEXT / 'shim/nullmoth/override/src/linux_compat.c').read_text()
    sort = cut(compat, 'struct list_sort_thunk {', '\tfree(ar, M_KMALLOC);\n}\n', True)
    edits = [row for row in rows if row[0] == 'E-LKPI-LIST-SORT']
    assert len(edits) == 3
    for row in edits:
        assert sort.count(row[2]) == row[4]
        sort = sort.replace(row[2], row[3])
    sort = sort.replace('malloc(', 'lkpi_malloc(').replace('free(ar, ', 'lkpi_free(ar, ')
    qsort = cut((KEXT / 'shim/nullmoth/bsdcompat/src/nmx_misc.c').read_text(), 'static void qs_swap(',
                '/* poll() on a DRM node')
    modes = cut((DRM / 'drm_modes.c').read_text(), 'static int drm_mode_compare(', 'EXPORT_SYMBOL(drm_mode_sort);')
    return '\n'.join([qsort, sort, modes]).replace('qsort_r(', 'nmx_qsort_r(')


def dbuf():
    w = (DRM / 'i915/display/skl_watermark.c').read_text()
    types = (DRM / 'i915/display/intel_wm_types.h').read_text()
    regs = (DRM / 'i915/display/skl_universal_plane_regs.h').read_text()
    return '\n'.join([
        cut(regs, '#define   PLANE_BUF_END_MASK', '#define   PLANE_BUF_START(start)'),
        cut(types, 'struct skl_ddb_entry {', '};', True),
        cut(types, 'static inline u16 skl_ddb_entry_size', '\n}\n', True),
        cut(w, 'static u16 skl_ddb_entry_init(', 'static unsigned int intel_crtc_ddb_weight('),
        cut(w, 'static void skl_ddb_entry_init_from_hw(', '\n}\n', True),
        cut(w, 'struct dbuf_slice_conf_entry {', '};', True),
        cut(w, 'static const struct dbuf_slice_conf_entry adlp_allowed_dbufs[] = {', '\n};\n', True),
        cut(w, 'static u8 compute_dbuf_slices(', 'static u8 icl_compute_dbuf_slices('),
        cut(w, 'static void skl_ddb_entry_union(', '\n}\n', True),
    ])


def without_includes(path):
    return '\n'.join('' if line.startswith('#include ') else line for line in path.read_text().splitlines())


def dsb_pool_sources(on):
    """#741: intel_dsb.c's prepare and cleanup, xe's DSB buffer, intel_crtc_destroy and the pool glue."""
    spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
    fx = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fx)
    edits = fx.load(KEXT / 'fork_edits.py')

    def edited(rel):
        text = (KEXT / rel).read_text()
        for e in edits:
            if on and e.path == rel:
                text, _ = fx._apply_one(text, e)
        return text
    dsb = edited('vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_dsb.c')
    buf = edited('vendor/linux-6.14/drivers/gpu/drm/xe/display/xe_dsb_buffer.c')
    crtc = edited('vendor/drm-kmod/drivers/gpu/drm/i915/display/intel_crtc.c')
    return {'// ACTUAL_DSB_STRUCT': cut(dsb, '#define CACHELINE_BYTES', '/**\n * DOC: DSB'),
            '// ACTUAL_DSB_PREPARE': cut(dsb, '/**\n * intel_dsb_prepare()', 'void intel_dsb_irq_handler('),
            '// ACTUAL_DSB_BUFFER': cut(buf, 'bool intel_dsb_buffer_create(', 'void intel_dsb_buffer_flush_map('),
            '// ACTUAL_POOL': without_includes(KEXT / 'glue/display/bsxe_dsb_pool.c'),
            '// ACTUAL_CRTC_DESTROY': cut(crtc, 'static void intel_crtc_destroy(', 'static int intel_crtc_late_register(')}


def run_fixture(test, name, replacements, marker):
    with tempfile.TemporaryDirectory() as d:
        text = (BASE / name).read_text()
        for key, value in replacements.items():
            test.assertIn(key, text)
            text = text.replace(key, value)
        fixture = Path(d) / Path(name).name
        fixture.write_text(text)
        exe = fixture.with_suffix('')
        r = subprocess.run(['clang', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
                            '-I' + str(BASE / 'stubs'), '-I' + str(KEXT / 'glue/include'), str(fixture), '-o', str(exe)],
                           capture_output=True, text=True)
        test.assertEqual(r.returncode, 0, r.stderr[-4000:])
        r = subprocess.run([str(exe)], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        test.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        test.assertIn(marker, r.stdout)


def run_takeover(test):
    with tempfile.TemporaryDirectory() as d:
        oracle = Path(d) / 'DbufOracle.c'
        text = (BASE / 'DbufOracle.c').read_text()
        test.assertIn('// ACTUAL_DBUF', text)
        oracle.write_text(text.replace('// ACTUAL_DBUF', dbuf()))
        exe = Path(d) / 'takeover'
        san = ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Werror']
        steps = [['clang', '-std=gnu11', *san, '-Wno-unused-function', '-c', str(oracle), '-o', str(oracle.with_suffix('.o'))],
                 ['clang++', '-std=c++17', *san, '-Wextra', '-I' + str(KEXT / 'glue/xnu/probe'),
                  '-I' + str(KEXT / 'glue/include'), str(BASE / 'TakeoverTests.cpp'),
                  str(KEXT / 'glue/xnu/probe/TakeoverChecks.cpp'), str(oracle.with_suffix('.o')), '-o', str(exe)]]
        for argv in steps:
            r = subprocess.run(argv, capture_output=True, text=True)
            test.assertEqual(r.returncode, 0, r.stderr[-4000:])
        r = subprocess.run([str(exe)], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        test.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        test.assertIn('takeover PASS', r.stdout)


def modeset_rule():
    """drm_atomic_check_only's allow_modeset refusal and drm_atomic_crtc_needs_modeset (#47 I2 G1b)."""
    a = (DRM / 'drm_atomic.c').read_text()
    h = (KEXT / 'vendor/drm-kmod/include/drm/drm_atomic.h').read_text()
    return (cut(h, 'static inline bool\ndrm_atomic_crtc_needs_modeset(', '\n}\n', True),
            cut(a, '\tif (!state->allow_modeset) {',
                '\tfor_each_new_crtc_in_state(state, crtc, new_crtc_state, i) {\n\t\tif (new_crtc_state->enable)'))


def run_display_takeover(test):
    """#47 I3: the display pre-checks, admission, refusals and dark timer (DisplayTakeoverTests.cpp)."""
    with tempfile.TemporaryDirectory() as d:
        exe = Path(d) / 'display'
        r = subprocess.run(['clang++', '-std=c++17', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Wextra', '-Werror', '-I' + str(KEXT / 'glue/xnu/probe'),
                            '-I' + str(KEXT / 'glue/xnu/display'), str(BASE / 'DisplayTakeoverTests.cpp'),
                            str(KEXT / 'glue/xnu/probe/TakeoverChecks.cpp'),
                            str(KEXT / 'glue/xnu/display/DisplayTakeover.cpp'), '-o', str(exe)],
                           capture_output=True, text=True)
        test.assertEqual(r.returncode, 0, r.stderr[-4000:])
        # #108 I7: R0's private OpRegion/VBT capture, when this checkout has it (never committed)
        env = dict(os.environ)
        if (R0_INPUTS / 'opregion.bin').is_file() and (R0_INPUTS / 'vbt.bin').is_file():
            env['BSXE_R0_INPUTS'] = str(R0_INPUTS)
        r = subprocess.run([str(exe)], capture_output=True, text=True, env=env)
        test.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        test.assertIn('display takeover PASS', r.stdout)


def run_flip_last(test):
    """#704: debug.bigsurfxe_display_flip_last's handler over bsxe_kms_flip_samples (FlipLastTests.cpp)."""
    xnu = (KEXT / 'glue/xnu/display/bsxe_display_xnu.cpp').read_text()
    bridge = (KEXT / 'glue/xe/bsxe_kms_bridge.c').read_text()
    run_sysctl_fixture(test, 'FlipLastTests.cpp', {
        '// ACTUAL_FLIP_SAMPLES': cut(bridge, 'uint32_t bsxe_kms_flip_samples(struct', '\n}\n', True),
        '// ACTUAL_FLIP_LAST': cut(xnu, 'struct FlipLast {', '\n}\n', True)}, 'flip last PASS')


def run_flip_heads(test):
    """#705: debug.bigsurfxe_display_flip_heads's handler over bsxe_kms_flip_heads (FlipHeadsTests.cpp)."""
    xnu = (KEXT / 'glue/xnu/display/bsxe_display_xnu.cpp').read_text()
    bridge = (KEXT / 'glue/xe/bsxe_kms_bridge.c').read_text()
    run_sysctl_fixture(test, 'FlipHeadsTests.cpp', {
        '// ACTUAL_FLIP_HEADS_READER': cut(bridge, 'void bsxe_kms_flip_heads(struct', '\n}\n', True),
        '// ACTUAL_FLIP_HEADS': cut(xnu, 'struct FlipHeads {', 'int flipHeadsHandler(', False)
        + cut(xnu, 'int flipHeadsHandler(', '\n}\n', True)}, 'flip heads PASS')


def run_sysctl_fixture(test, name, cuts, marker):
    text = (BASE / name).read_text()
    for key, value in cuts.items():
        test.assertIn(key, text)
        text = text.replace(key, value)
    with tempfile.TemporaryDirectory() as d:
        fixture = Path(d) / name
        fixture.write_text(text)
        exe = fixture.with_suffix('')
        r = subprocess.run(['clang++', '-std=c++17', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-I' + str(KEXT / 'glue/include'),
                            str(fixture), '-o', str(exe)], capture_output=True, text=True)
        test.assertEqual(r.returncode, 0, r.stderr[-4000:])
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        test.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        test.assertIn(marker, r.stdout)


class Kms(unittest.TestCase):
    def test_bridge_on_drm_double(self):
        needs_modeset, rule = modeset_rule()
        run_fixture(self, 'KmsBridgeTests.c',
                    {'// ACTUAL_EVENT_FENCE': event_fence(),
                     '// ACTUAL_VRR_PHASE': cut((KEXT / 'glue/xe/bsxe_display_xe.c').read_text(),
                                                   'static uint32_t bsxe_display_vrr_readout;', '/* #868:'),
                     '// ACTUAL_NEEDS_MODESET': needs_modeset,
                     '// ACTUAL_MODESET_RULE': rule,
                     '// ACTUAL_VREFRESH': cut((DRM / 'drm_modes.c').read_text(), 'int drm_mode_vrefresh(',
                                              'EXPORT_SYMBOL(drm_mode_vrefresh);'),
                     '// ACTUAL_MODE_SORT': mode_sort(),
                     '// ACTUAL_BRIDGE': without_includes(KEXT / 'glue/xe/bsxe_kms_bridge.c'),
                     '// ACTUAL_FORMATS': cut((KEXT / 'glue/xe/bsxe_kms_fb.c').read_text(),
                                             '/* #128 X5b-1: the contract\'s scanout formats', '/* end of bsxe_kms formats */')},
                    'kms bridge PASS')

    def test_ext_modes(self):
        """#627: the XDR's 5K at 69 Hz from glue/display/bsxe_ext_modes.c, with drm_modes.c's own mode helpers."""
        modes = (DRM / 'drm_modes.c').read_text()
        helpers = '\n'.join(cut(modes, start, f'EXPORT_SYMBOL({name});', True) for start, name in [
            ('void drm_mode_probed_add(', 'drm_mode_probed_add'),
            ('void drm_mode_set_name(', 'drm_mode_set_name'),
            ('int drm_mode_vrefresh(', 'drm_mode_vrefresh'),
            ('void drm_mode_copy(', 'drm_mode_copy'),
            ('struct drm_display_mode *drm_mode_duplicate(', 'drm_mode_duplicate')])
        run_fixture(self, 'ExtModesTests.c',
                    {'// ACTUAL_MODES': helpers,
                     '// ACTUAL_EXT_MODES': without_includes(KEXT / 'glue/display/bsxe_ext_modes.c')},
                    'ext modes PASS')

    def test_pipe_crc(self):
        """#128 X5b-1: the glue's pipe CRC on a register double, with Linux's register definitions."""
        regs = (DRM / 'i915/display/intel_pipe_crc_regs.h').read_text()
        disp = (DRM / 'i915/display/intel_display.c').read_text()
        fb = (KEXT / 'glue/xe/bsxe_kms_fb.c').read_text()
        defs = '\n'.join([cut(regs, '#define _PIPE_CRC_CTL_A', '#define   PIPE_CRC_SOURCE_PLANE_3_SKL'),
                          cut(regs, '#define _PIPE_CRC_RES_1_A_IVB', '\n\n')])
        run_fixture(self, 'crc/CrcTests.c',
                    {'// ACTUAL_CRC_REGS': defs,
                     '// ACTUAL_JOINED_MASK': cut(disp, 'u8 intel_crtc_joined_pipe_mask(', '\n}\n', True),
                     '// ACTUAL_CRC': cut(fb, 'static void bsxe_kms_crc_pipe(', '/* end of bsxe_kms_crc */')},
                    'pipe crc PASS')

    def test_cursor_fb_import(self):
        """#297 stage 1: cursor ARGB import and unchanged primary formats, including cleanup/budgets."""
        fb = (KEXT / 'glue/xe/bsxe_kms_fb.c').read_text()
        run_fixture(self, 'CursorFbTests.c', {
            '// ACTUAL_FORMATS': cut(fb, "/* #128 X5b-1: the contract's scanout formats",
                                    '/* end of bsxe_kms formats */'),
            '// ACTUAL_FB_CMD': cut(fb, 'static void bsxe_kms_fb_cmd(', 'struct drm_device *bsxe_kms_drm('),
            '// ACTUAL_BUF': cut(fb, 'struct bsxe_kms_buf {', '};', True),
            '// ACTUAL_FB_IMPORT': cut(fb, "/* #986: an image the framebuffer's owner wrote with the CPU",
                                      '/* #479: a level set')}, 'cursor fb PASS')

    def test_fb_pin(self):
        pin, unpin, bind = fb_pin()
        run_fixture(self, 'FbPinTests.c', {'// ACTUAL_FB_PIN': pin + unpin, '// ACTUAL_GGTT_BIND': bind}, 'fb pin PASS')

    def test_backlight_apply(self):
        """#479: a level set while the panel is offline (lid closed, external online) is the next enable's level."""
        bl = (DRM / 'i915/display/intel_backlight.c').read_text()
        linux = '\n'.join([
            cut(bl, 'static u32 scale(', '/*\n * Scale user_level'),
            cut(bl, 'static u32 clamp_user_to_hw(', '/* Scale hw_level'),
            cut(bl, 'static u32 scale_hw_to_user(', 'u32 intel_backlight_invert_pwm_level('),
            cut(bl, 'static void\nintel_panel_actually_set_backlight(', '/* set backlight brightness'),
            cut(bl, 'void intel_backlight_set_acpi(', 'static void lpt_disable_backlight('),
            cut(bl, 'static void __intel_backlight_enable(', 'void intel_backlight_enable(')])
        apply = cut((KEXT / 'glue/xe/bsxe_kms_fb.c').read_text(), 'static void bsxe_kms_backlight_apply(',
                    '/* end of bsxe_kms_backlight_apply */')
        run_fixture(self, 'BacklightApplyTests.c', {'// ACTUAL_LINUX_BACKLIGHT': linux, '// ACTUAL_APPLY': apply},
                    'backlight apply PASS')

    def test_ggtt_map(self):
        cursor, addr, encode, pristine, edited = ggtt_map()
        run_fixture(self, 'GgttMapTests.c', {'// ACTUAL_CURSOR': cursor, '// ACTUAL_ADDR': addr, '// ACTUAL_ENCODE': encode,
                                              '// ACTUAL_MAP_PRISTINE': pristine, '// ACTUAL_MAP_EDITED': edited},
                    'ggtt map PASS')

    def test_vrr_timestamp(self):
        intel = display_source('i915/display/intel_vblank.c')
        drm = display_source('drm_vblank.c')
        source = [cut(intel, 'static bool i915_get_crtc_scanoutpos(', '\n}\n', True),
                  cut(drm, 'bool\ndrm_crtc_vblank_helper_get_vblank_timestamp_internal(', '\n}\n', True),
                  cut(intel, 'bool intel_crtc_get_vblank_timestamp(', '\n}\n', True),
                  cut(drm, 'static bool\ndrm_crtc_get_last_vbltimestamp(', '\n}\n', True)]
        run_fixture(self, 'VrrTimestampTests.c', {'// ACTUAL_TIMESTAMP': '\n'.join(source)}, 'VRR timestamp PASS')

    def test_event_fence(self):
        run_fixture(self, 'EventFenceTests.c', {'// ACTUAL_EVENT_FENCE': event_fence()}, 'event fence PASS')

    def test_setup_commit(self):
        run_fixture(self, 'SetupCommitTests.c', {'// ACTUAL_SETUP_COMMIT': setup_commit()}, 'setup commit PASS')

    def test_takeover_checks(self):
        run_takeover(self)

    def test_display_takeover(self):
        run_display_takeover(self)

    def test_flip_last(self):
        run_flip_last(self)

    def test_flip_heads(self):
        run_flip_heads(self)

    def test_dsb_pool(self):
        """#741: commits on the joined pipes make no xnu memory call after warm-up; no executing buffer is reused."""
        run_fixture(self, 'DsbPoolTests.c', dsb_pool_sources(True), 'dsb pool PASS')

    def test_dsb_pool_control(self):
        """The pristine intel_dsb.c allocates and frees per commit, so the fixture fails on it."""
        with self.assertRaises(AssertionError) as cm:
            run_fixture(self, 'DsbPoolTests.c', dsb_pool_sources(False), 'dsb pool PASS')
        self.assertIn('xnu_calls - warm_calls == 0', str(cm.exception))


if __name__ == '__main__':
    unittest.main()
