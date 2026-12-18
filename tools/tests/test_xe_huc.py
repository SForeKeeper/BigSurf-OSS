"""#112 K1: HuC on the Lunar Lake media GT through the kext's own code, on the pinned xe/lnl_huc.bin.

kexts/BigSurfXe/tests/huc/HucTests.c gets the fork-edited xe_uc_fw.c (table to xe_uc_fw_upload), xe_huc.c (init,
upload, GuC authentication), xe_uc.c (xe_uc_init, xe_uc_init_hw), xe_guc.c xe_guc_auth_huc, xe_query.c
query_uc_fw_version, the HuC switch of glue/xe/bsxe_xe_module.c and xe_device_probe's GT loops with the G2/G3
gates (fork-edited xe_device.c), so the uC steps run in the port's GT order. The blob is read as data from
refs/linux-firmware at the path, size and SHA-256 of kexts/BigSurfXe/firmware-disp/firmware.lock.

A second build uses xe_uc_fw.c with the Lunar Lake HuC entry deleted, as the port had it before K1; with the switch
off both builds must produce the same trace (MMIO writes, DMA, CT actions, uC steps, statuses, query result).
Run: python3 -I tools/tests/test_xe_huc.py
"""
import hashlib
import importlib.util
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / 'kexts/BigSurfXe'
XE = 'vendor/linux-6.14/drivers/gpu/drm/xe/'
BASE = KEXT / 'tests/huc'
REGS = [('regs/xe_guc_regs.h', ['HUC_KERNEL_LOAD_INFO', 'HUC_LOAD_SUCCESSFUL', 'DMA_ADDR_0_LOW', 'DMA_ADDR_0_HIGH',
                                'DMA_ADDR_1_LOW', 'DMA_ADDR_1_HIGH', 'DMA_ADDR_SPACE_MASK', 'DMA_ADDRESS_SPACE_WOPCM',
                                'DMA_ADDRESS_SPACE_GGTT', 'DMA_COPY_SIZE', 'DMA_CTRL', 'HUC_UKERNEL', 'START_DMA']),
        ('regs/xe_gsc_regs.h', ['MTL_GSC_HECI1_BASE', 'HECI_FWSTS5', 'HECI1_FWSTS5_HUC_AUTH_DONE'])]
PRE_K1_HUC = ('\tfw_def(LUNARLAKE,\tno_ver(xe,\thuc,\t\tlnl))\t\t\\\n', '')

spec = importlib.util.spec_from_file_location('fork_xe', ROOT / 'tools/fork-xe.py')
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for e in fx.load(KEXT / 'fork_edits.py'):
        if e.path == rel:
            text, _ = fx._apply_one(text, e)
    return text


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


def regs():
    lines = []
    for rel, names in REGS:
        text = (KEXT / XE / rel).read_text()
        for name in names:
            found = re.findall(r'^#define\s+%s[\s(].*$' % name, text, re.M)
            if len(found) != 1:
                raise AssertionError('register define %s: %d matches' % (name, len(found)))
            lines.append(found[0])
    return '\n'.join(lines)


def lock_row(name):
    rows = (KEXT / 'firmware-disp/firmware.lock').read_text().splitlines()
    header = rows[0].split('\t')
    for line in rows[1:]:
        row = dict(zip(header, line.split('\t')))
        if row['name'] == name:
            return row
    raise KeyError(name)


def sources(uc_fw):
    huc = (KEXT / XE / 'xe_huc.c').read_text()
    uc = (KEXT / XE / 'xe_uc.c').read_text()
    glue = (KEXT / 'glue/xe/bsxe_xe_module.c').read_text()
    device = edited(XE + 'xe_device.c')
    return {
        '// ACTUAL_PROBE_HWCONFIG': cut(device, '\t/* BigSurf G2:', '\terr = xe_devcoredump_init(xe);'),
        '// ACTUAL_PROBE_GT_INIT': cut(device, '\tfor_each_gt(gt, xe, id) {\n\t\tlast_gt = id;',
                                       '\txe_heci_gsc_init(xe);'),
        '// ACTUAL_REGS': regs(),
        '// ACTUAL_GUC_AUTH': cut((KEXT / XE / 'xe_guc.c').read_text(), 'int xe_guc_auth_huc(',
                                  'int xe_guc_mmio_send_recv('),
        '// ACTUAL_HUC_SELECT': cut(glue, 'static int bsxe_xe_huc_select(void)', '/* END HUC_SELECT */'),
        '// ACTUAL_UC_FW': cut(uc_fw, 'struct uc_fw_entry {', 'static const char *version_type_repr('),
        '// ACTUAL_HUC': cut(huc, 'static struct xe_gt *\nhuc_to_gt(', '#define huc_auth_msg_wr(') +
                         cut(huc, 'static const struct {\n\tconst char *name;\n\tstruct xe_reg reg;',
                             'void xe_huc_sanitize('),
        '// ACTUAL_UC': cut(uc, 'static struct xe_gt *\nuc_to_gt(', '/**\n * xe_uc_init_post_hwconfig') +
                        cut(uc, 'int xe_uc_init_hw(', 'int xe_uc_fini_hw('),
        '// ACTUAL_QUERY': cut(edited(XE + 'xe_query.c'), 'static int\nquery_uc_fw_version(',
                               'static size_t calc_oa_unit_query_size('),
    }


def build(d, name, uc_fw):
    text = (BASE / 'HucTests.c').read_text()
    for key, value in sources(uc_fw).items():
        if key not in text:
            raise AssertionError(key)
        text = text.replace(key, value)
    src = Path(d) / (name + '.c')
    src.write_text(text)
    exe = Path(d) / name
    r = subprocess.run(['xcrun', 'clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-missing-field-initializers', '-Wno-pointer-sign',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I' + str(BASE / 'stubs'), '-I' + str(KEXT / XE),
                        '-I' + str(ROOT / 'userspace/BigSurfXe/include/uapi'), str(src), '-o', str(exe)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-4000:])
    return exe


def run(exe, *args):
    return subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120,
                          env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))


class Huc(unittest.TestCase):
    def test_lnl_huc_load_auth_query_and_switch(self):
        row = lock_row('xe/lnl_huc.bin')
        blob = ROOT / 'refs' / row['ref'] / row['path']
        if not blob.is_file():
            self.skipTest('refs/linux-firmware not fetched')
        data = blob.read_bytes()
        self.assertEqual((len(data), hashlib.sha256(data).hexdigest()), (int(row['size']), row['sha256']))
        version = re.search(r'ver (\d+\.\d+\.\d+)', row['version']).group(1)
        uc_fw = edited(XE + 'xe_uc_fw.c')
        self.assertEqual(uc_fw.count(PRE_K1_HUC[0]), 1)
        with tempfile.TemporaryDirectory() as d:
            exe = build(d, 'huc', uc_fw)
            r = run(exe, str(blob), version)
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
            self.assertIn('huc PASS', r.stdout)

            pre = build(d, 'huc-pre-k1', uc_fw.replace(*PRE_K1_HUC))
            now_off, pre_off = run(exe, str(blob), 'trace-off'), run(pre, str(blob), 'trace-off')
            self.assertEqual((now_off.returncode, pre_off.returncode), (0, 0), now_off.stderr + pre_off.stderr)
            self.assertIn('gt1 guc-upload', now_off.stdout)
            self.assertEqual(now_off.stdout, pre_off.stdout)


if __name__ == '__main__':
    unittest.main(verbosity=2)
