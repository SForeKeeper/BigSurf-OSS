"""#126 X3: Linux's DP link, joiner, DSC and FEC code on the Studio Display XDR's capabilities, on the host.

kexts/BigSurfXe/tests/kms/dsc/predict_dsc.py pastes the vendored intel_dp.c, intel_vdsc.c, intel_qp_tables.c,
intel_ddi.c, drm_dsc_helper.c and drm_dp_helper.c functions into DscPredict.c and runs them on the XDR's DPCD as
BigSurfXe-178 reported it on the Surface (0x000-0x00e,
0x060-0x06f, 0x090, LTTPR 0xf0000-0xf0007) and EDID byte 0x14 = 0xc5 (12 bpc), with the EDID's 5K60, 4K120 and 5K120
timings. The enable steps run in mtl_ddi_pre_enable_dp's order against a DPCD array and a register write log.
Run: python3 -I tools/tests/test_xe_dsc_predict.py
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/dsc/predict_dsc.py'
XDR = ['--dpcd-000', '141ec483010001c0020100010f0084', '--dpcd-060', '0521000f2b04000000010e220c000000',
       '--dpcd-090', '0xff', '--lttpr', '141e80aa04000000', '--bpc', '12']
M5K60 = '924140,5120,5200,2880,2962'
M4K120 = '1076180,3840,3920,2160,2287'
M5K120 = '1903240,5120,5200,2880,3049'
M5K69 = '1067430,5120,5200,2880,2975'
M5K119 = '1884977,5120,5200,2880,3049'
RESULT = re.compile(r'result: joined pipes (\d) \(joiner_pipes (0x[0-9a-f]+)\), dsc (\d), fec (\d), link (\d+) kHz '
                    r'x(\d), pipe_bpp (\d+), compressed_bpp_x16 (\d+) \([0-9.]+\), slices (\d+), vdsc per pipe (\d+)')


def load_harness():
    sys.dont_write_bytecode = True   # the host run checks that no source changes while it runs
    spec = importlib.util.spec_from_file_location('predict_dsc', HARNESS)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class DscPredict(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe, r = load_harness().build(cls.tmp.name)
        cls.build_error = r.stderr[-4000:] if r.returncode else None

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_harness(self, *args):
        self.assertIsNone(self.build_error, self.build_error)
        r = subprocess.run([str(self.exe), *XDR, *args], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertNotIn('linux WARN', r.stdout)
        return r.stdout

    @staticmethod
    def results(out):
        return [tuple(int(v, 0) for v in m) for m in RESULT.findall(out)]

    def test_linux_decision_without_the_switch(self):
        # 5K60 and 4K120 fit HBR3 x4 at 24 bpp uncompressed (the Surface's 5K60 today); 5K120 joins pipes B+C and
        # compresses by itself: 8 slices, 12-bit input, 13.1875 bpp, FEC
        out = self.run_harness('--mode', M5K60, '--mode', M4K120, '--mode', M5K120, '--no-enable')
        self.assertIn('slices max 8 (sink), slice width max 3840, line buf 13', out)
        self.assertEqual(self.results(out), [
            (1, 0x0, 0, 0, 810000, 4, 24, 0, 0, 0),
            (1, 0x0, 0, 0, 810000, 4, 24, 0, 0, 0),
            (2, 0x6, 1, 1, 810000, 4, 36, 211, 8, 2),
        ])
        self.assertIn('dsc config: v1.2 bpc 12 bpp_x16 211 slice 640x120 pic 5120x2880', out)
        # the joined pipes' DSC minimum CDCLK stays under the 480 MHz step 5K60 uses
        self.assertEqual(int(re.search(r'vdsc min cdclk (\d+)', out).group(1)), 475810)

    def test_69hz_one_pipe(self):
        # #627: the 69 Hz timing glue/display/bsxe_ext_modes.c adds runs on one pipe at 24 bpp on HBR3 x4,
        # uncompressed (3 202 290 of 3 240 000 kB/s)
        out = self.run_harness('--mode', M5K69, '--no-enable')
        self.assertEqual(self.results(out), [(1, 0x0, 0, 0, 810000, 4, 24, 0, 0, 0)])

    def test_119hz_joined(self):
        # #595: the 118.89 Hz mode bsxe_ext_modes.c derives from the 120.042 Hz timing gets the 120 Hz plan:
        # pipes B+C joined, DSC at 12-bit input, 8 slices, FEC, HBR3 x4; the lower clock leaves room for
        # 13.3125 bpp compressed (213/16) where 120.042 Hz gets 13.1875
        out = self.run_harness('--mode', M5K119, '--mode', M5K120, '--no-enable')
        self.assertEqual(self.results(out), [(2, 0x6, 1, 1, 810000, 4, 36, 213, 8, 2),
                                             (2, 0x6, 1, 1, 810000, 4, 36, 211, 8, 2)])

    def test_forced_5k60(self):
        # force_dsc_en with force_dsc_bpc 10: 30 bpp in, the forced cap of 18 bpp out, 4 slices on two VDSC engines,
        # FEC, and the lowest link that carries it (HBR2 x4); then the enable writes in Linux's order
        out = self.run_harness('--mode', M5K60, '--force-dsc')
        self.assertIn('Try DSC (fallback=no, joiner=no, force=yes)', out)
        self.assertEqual(self.results(out), [(1, 0x0, 1, 1, 540000, 4, 30, 288, 4, 2)])
        self.assertEqual(int(re.search(r'vdsc min cdclk (\d+)', out).group(1)), 462070)
        enable = out[out.index('-- enable'):]
        self.assertEqual(re.findall(r'aux write (0x[0-9a-f]+) <- (0x[0-9a-f]+)', enable),
                         [('0x160', '0x01'), ('0x120', '0x01'), ('0x280', '0x03')])
        self.assertIn('write_infoframe type 0x10 len 132', enable)
        self.assertIn('fec status wait: 0', enable)
        # DP_TP_CTL as link training leaves it (enable, SST, enhanced framing, normal) plus FEC: the Surface's 0xc0040300
        self.assertIn('dss_ctl1 0x40000000 dss_ctl2 0x80008000 dp_tp_ctl 0xc0040300', enable)
        pps = re.search(r'dsc0 pps: ([0-9a-f ]+)\n  dsc1 pps: ([0-9a-f ]+)', enable)
        self.assertEqual(pps.group(1), pps.group(2))
        self.assertEqual(pps.group(1).split()[:3], ['0012da21', '00000120', '0a000b40'])
        self.assertIn('sink: dpcd 0x120 0x01 0x160 0x01 0x280 0x01', enable)

    def test_forced_4k120(self):
        # #128 X5b-3: the deep head forces DSC on 4K120 too: 30 bpp in, the forced cap of 18 bpp out, 4 slices on two
        # VDSC engines, FEC, and HBR3 x4 (the rate 5K60's HBR2 x4 does not carry)
        out = self.run_harness('--mode', M4K120, '--force-dsc', '--no-enable')
        self.assertIn('Try DSC (fallback=no, joiner=no, force=yes)', out)
        self.assertEqual(self.results(out), [(1, 0x0, 1, 1, 810000, 4, 30, 288, 4, 2)])

    def test_joined_5k120_enable(self):
        # the primary pipe B's DSS_CTL1: small joiner, big joiner, big-joiner primary
        out = self.run_harness('--mode', M5K120)
        self.assertEqual(self.results(out), [(2, 0x6, 1, 1, 810000, 4, 36, 211, 8, 2)])
        self.assertIn('dss_ctl1 0x70000000 dss_ctl2 0x80008000', out)
        # #127 X4: the secondary pipe C gets small and big joiner without the primary bit, and the same PPS words
        self.assertIn('secondary pipe C dss_ctl1 0x60000000 dss_ctl2 0x80008000', out)
        pps = re.search(r'  dsc0 pps: ([0-9a-f ]+)\n  dsc1 pps: ([0-9a-f ]+)\n', out)
        sec = re.search(r'sec dsc0 pps: ([0-9a-f ]+)\n  sec dsc1 pps: ([0-9a-f ]+)\n', out)
        self.assertEqual(sec.group(1), pps.group(1))
        self.assertEqual(sec.group(2), pps.group(2))

    def test_aux_failure_on_decompression_enable(self):
        # Linux logs it and goes on: FEC_READY, the PPS SDP and the pipe's DSC registers are still written, the
        # connector counts decompression as enabled, and the sink's 0x160 stays 0 (what the report reads back)
        out = self.run_harness('--mode', M5K60, '--force-dsc', '--fail-aux', '0x160')
        self.assertIn('Failed to enable sink decompression state', out)
        enable = out[out.index('-- enable'):]
        self.assertEqual(re.findall(r'aux write (0x[0-9a-f]+)', enable), ['0x120', '0x280'])
        self.assertIn('write_infoframe type 0x10 len 132', enable)
        self.assertIn('dss_ctl1 0x40000000 dss_ctl2 0x80008000', enable)
        self.assertIn('sink: dpcd 0x120 0x01 0x160 0x00 0x280 0x01, decompression_enabled 1', enable)

    def test_fec_not_reported(self):
        # the sink never sets FEC_DECODE_EN_DETECTED: the wait polls 0x280 for 200 ms and returns -ETIMEDOUT, which
        # the transcoder enable does not act on (intel_ddi.c:3545); a port whose FEC never goes live fails earlier
        out = self.run_harness('--mode', M5K60, '--force-dsc', '--fec-not-detected')
        self.assertIn('Failed waiting for FEC enabled to get detected: -60', out)
        self.assertIn('fec status wait: -60 (21 DPCD polls)', out)
        self.assertIn('dss_ctl1 0x40000000 dss_ctl2 0x80008000', out)
        out = self.run_harness('--mode', M5K60, '--force-dsc', '--fec-not-live')
        self.assertIn('linux err: Timeout waiting for FEC live state to get enabled', out)
        self.assertIn('fec status wait: -60 (0 DPCD polls)', out)


    def test_fec_failed_wait_once(self):
        # #127: a sink that misses the decode enable (the XDR after an in-session switch from 5K60 without FEC, or one
        # that never reports): the enable makes Linux 6.14's single wait (21 polls of 0x280), the report gets its
        # result, and DP_TP_CTL keeps FEC on with no off/on toggle on the live link (intel_ddi.c:3545); a sink that
        # reports passes the same single wait
        for fault in ('--fec-stale', '--fec-not-detected'):
            out = self.run_harness('--mode', M5K120, fault)
            self.assertIn('fec status wait: -60 (21 DPCD polls)', out)
            self.assertIn('fec waits 1: -60, sink 0x280 0x00', out)
            self.assertIn('dp_tp_ctl 0xc0040300', out)
            self.assertNotIn('Retry FEC enabling', out)
        out = self.run_harness('--mode', M5K120)
        self.assertIn('fec waits 1: 0, sink 0x280 0x01', out)


if __name__ == '__main__':
    unittest.main()
