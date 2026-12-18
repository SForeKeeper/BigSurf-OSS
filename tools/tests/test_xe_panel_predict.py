"""#47/#45 xe internal I1: Linux's panel code on the internal panel's inputs, on the host.

kexts/BigSurfXe/tests/kms/panel/predict_panel.py pastes the vendored drm_edid.c, drm_displayid.c, drm_modes.c,
intel_panel.c, intel_dp.c, intel_display.c, intel_cdclk.c, intel_backlight.c, intel_dp_aux_backlight.c,
intel_psr.c and intel_bios.c functions into PanelPredict.c and runs them on a local
panel EDID capture, a VBT built from intel_vbt_defs.h's structs and a DPCD image. Real VBT, DPCD and register
words go through the same binary (PLAN-xe-internal.md stage I7).
Run: python3 -I tools/tests/test_xe_panel_predict.py
"""
import importlib.util
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / 'kexts/BigSurfXe/tests/kms/panel/predict_panel.py'
EDID = ROOT / 'private/surface-01/drm/card1-eDP-1/edid.bin'
VBT = ROOT / 'private/lane-c/r0/boot1/inputs/vbt.bin'   # R0's capture of the Surface's VBT (never committed)
# #843: the Studio Display XDR on slot 1, its EDID and the report's DPCD lines (dpcd-000, dpcd-2210) from one boot
XDR_RUN = ROOT / 'private/lane-c/xdr/joiner/run-20261113T0945Z/a'


def load_harness():
    spec = importlib.util.spec_from_file_location('predict_panel', HARNESS)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PanelPredict(unittest.TestCase):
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
        if not EDID.is_file():
            self.skipTest('private/surface-01 EDID not present')
        r = subprocess.run([str(self.exe), '--edid', str(EDID), *args], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertNotIn('linux WARN', r.stdout)
        return r.stdout

    @staticmethod
    def section(out, title, after=None):
        a = out.index(title, out.index(after) if after else 0)
        b = out.find('\n== ', a + 1)
        return out[a:b if b > 0 else len(out)]

    def test_panel_modes_link_and_claim(self):
        out = self.run_harness()
        connector = re.findall(r'connector\s+2880x1920@(\d+) clock (\d+)', out)
        self.assertEqual(connector, [('60', '355500'), ('120', '715201')])
        hbr2 = self.section(out, '== sink scenario: eDP 1.4, MAX_LINK_RATE 5.4 GHz')
        self.assertEqual(re.findall(r'link (\d+) kHz x(\d), pipe_bpp (\d+)', hbr2),
                         [('270000', '4', '24'), ('540000', '4', '24')])
        self.assertIn('DSC needed', self.section(out, '== sink scenario: eDP 1.4, MAX_LINK_RATE 2.7 GHz'))
        claim = self.section(out, '== T10')
        self.assertIn('timings+flags equal', claim)
        self.assertIn('-> full modeset (M/N)', claim)

    def test_vbt_through_intel_bios(self):
        # VBT 260, panel type 3, seamless DRRS, backlight VESA_EDP_AUX_INTERFACE on controller 1, VRR on
        with tempfile.NamedTemporaryFile(suffix='.dpcd') as dpcd:
            image = bytearray(0x800)
            image[0x000], image[0x001], image[0x002], image[0x700] = 0x14, 0x14, 0x84, 0x03
            image[0x701], image[0x702] = 0x01, 0x02     # TCON_BACKLIGHT_ADJUSTMENT_CAP, BRIGHTNESS_AUX_SET_CAP
            dpcd.write(bytes(image))
            dpcd.flush()
            out = self.run_harness('--synthetic-vbt', '260,3,2,5,1,1', '--dpcd', dpcd.name)
        vbt = self.section(out, '== VBT result')
        self.assertIn('panel_type 3', vbt)
        self.assertIn('port A child: device_type 0x78c6', vbt)
        self.assertIn('max lanes 4', vbt)
        self.assertIn('backlight: present 1 type 5 controller 1 pwm 1000 Hz', vbt)
        self.assertIn('drrs_type 2', vbt)
        # seamless DRRS sizes the 60 Hz link for the highest fixed mode, so the claim retrains
        self.assertIn('-> full modeset (link)', self.section(out, '== T10'))
        self.assertIn('-> VESA eDP AUX', self.section(out, '== backlight path'))

    def test_lrr_60_on_the_120_base(self):
        # #121 B1: the Surface's VBT (R0) and DPCD 0x000-0x00e / 0x700-0x703 (#108); 0x007 = 0xc0 sets
        # MSA_TIMING_PAR_IGNORED. Linux with E-DISP-LRR turns the bridge's 2980x4000 request into a state that differs
        # from the 120 Hz state only where the LRR fastset compare skips (vtotal, vblank_end).
        if not VBT.is_file():
            self.skipTest('private R0 VBT not present')
        with tempfile.NamedTemporaryFile(suffix='.dpcd') as dpcd:
            image = bytearray(0x800)
            image[0x000:0x00f] = bytes.fromhex('1414c441001001c00200000' '01f0b00')
            image[0x700:0x704] = bytes.fromhex('04b3ff00')
            dpcd.write(bytes(image))
            dpcd.flush()
            out = self.run_harness('--vbt', str(VBT), '--dpcd', dpcd.name)
        self.assertIn('vrr 1', self.section(out, '== VBT result'))
        lrr = self.section(out, '== LRR (#121 B1)')
        self.assertIn('intel_vrr_is_capable 1, monitor range 30-120 Hz', lrr)
        self.assertIn('base: request 715201 kHz 2980x2000 -> adjusted 715201 kHz htotal 2980 vtotal 2000', lrr)
        self.assertIn('vmin 2000 flipline 2001 vmax 8000 guardband 81', lrr)
        rows = re.findall(r'lrr 60 Hz: request 715201 kHz 2980x4000 -> adjusted (\d+) kHz htotal (\d+) vtotal (\d+) '
                          r'vblank_end (\d+) \(60 Hz\)\n    link (\d+) kHz x(\d), pipe_bpp 24, pixel_rate (\d+), '
                          r'CDCLK (\d+) kHz; vrr in_range 1 enable 0, update_lrr 1, vmin (\d+) flipline (\d+) '
                          r'vmax (\d+) guardband (\d+)', lrr)
        self.assertEqual(rows[0], ('715201', '2980', '4000', '4000', '540000', '4', '715201', '360000', '3999', '4000',
                                   '8000', '2080'))
        self.assertIn('timings differ in: crtc_vtotal crtc_vblank_end; link same, M/N same, pipe_bpp same, '
                      'pixel_rate same, CDCLK same', lrr)
        # the stock request for the same rate (today's 60 Hz) is the DTD: other clock and htotal
        self.assertIn('adjusted 355500 kHz htotal 3000 vtotal 1975', lrr)
        # without MSA_TIMING_PAR_IGNORED Linux is not VRR-capable and the same request is the 60 Hz DTD
        off = self.section(out, '== LRR (#121 B1)', after='== LRR without DPCD MSA_TIMING_PAR_IGNORED')
        self.assertIn('intel_vrr_is_capable 0', off)
        self.assertIn('lrr 60 Hz: request 715201 kHz 2980x4000 -> adjusted 355500 kHz htotal 3000 vtotal 1975', off)
        # #839 VRR7: vrr_enabled 1 on the 120 Hz timing. Linux's range is the macOS twin's (vmax 8000 = vtotal 2000 +
        # extension 6000); E-DISP-VRR-ADL gives upstream's vmin/flipline 2000 and guardband 80 (without vrr_enabled
        # the LRR section above keeps 2000/2001/81); F2's floor (BSXE_KMS_VRR_FLOOR_HZ, 54 Hz, #977) gives vmax 4444
        # and leaves the 60 Hz rate (vtotal 4000) its 60 Hz floor and so no range (bsxe_kms_vrr_f2_floor_hz); joined pipes (#968 E-DISP-VRR-JOINER) get the same state under vrr_enabled and nothing without it
        # (intel_vrr_compute_config returns before in_range).
        vrr = self.section(out, '== VRR (#839 VRR7)')
        row = r'%s: request 715201 kHz 2980x%d -> adjusted 715201 kHz htotal 2980 vtotal %d .*\n    .*vrr in_range %s'
        self.assertRegex(vrr, row % ('edid floor', 2000, 2000, '1 enable 1, update_lrr 1, vmin 2000 flipline 2000 '
                                                             'vmax 8000 guardband 80'))
        self.assertRegex(vrr, row % ('F2 floor', 2000, 2000, '1 enable 1, update_lrr 1, vmin 2000 flipline 2000 '
                                                           'vmax 4444 guardband 80'))
        self.assertRegex(vrr, row % ('F2 floor, lrr 60 Hz', 4000, 4000, '1 enable 0, update_lrr 1, vmin 0 '
                                                                       'flipline 0 vmax 0 guardband 0'))
        self.assertRegex(vrr, row % ('joined', 2000, 2000, '1 enable 1, update_lrr 1, vmin 2000 flipline 2000 '
                                                         'vmax 8000 guardband 80'))
        self.assertRegex(vrr, row % ('joined vrr_enabled 0', 2000, 2000, '0 enable 0, update_lrr 0, vmin 0 flipline 0 '
                                                                       'vmax 0 guardband 0'))


    def test_drrs_never_engages_on_the_panel(self):
        # #868: intel_dp_drrs_compute_config needs a fixed mode with the adjusted mode's timings at a lower clock and
        # rate. The panel's 120 Hz mode (2980x2000) has no such twin; its 60 Hz modes (3000x1975) differ by 1 kHz at
        # the same rate. So has_drrs stays 0 on every rate the bridge requests although the VBT says seamless; the
        # control (the 120 Hz timing at half clock added) shows the same code enables DRRS when the twin exists.
        if not VBT.is_file():
            self.skipTest('private R0 VBT not present')
        with tempfile.NamedTemporaryFile(suffix='.dpcd') as dpcd:
            image = bytearray(0x800)
            image[0x000:0x00f] = bytes.fromhex('1414c441001001c00200000' '01f0b00')
            image[0x700:0x704] = bytes.fromhex('04b3ff00')
            dpcd.write(bytes(image))
            dpcd.flush()
            out = self.run_harness('--vbt', str(VBT), '--dpcd', dpcd.name)
        drrs = self.section(out, '== DRRS (#868): VBT as parsed')
        self.assertIn('drrs_type 2', drrs)
        rows = re.findall(r'drrs (.+?): request (\d+) kHz (\d+)x(\d+) \((\d+) Hz\) -> downclock (\d+) kHz, has_drrs (\d)',
                          drrs)
        self.assertEqual([r[:5] for r in rows], [
            ('fixed mode', '355500', '3000', '1975', '60'), ('fixed mode', '715201', '2980', '2000', '120'),
            ('fixed mode', '355501', '3000', '1975', '60'), ('lrr 60 Hz', '715201', '2980', '4000', '60'),
            ('lrr 60 Hz', '715201', '2980', '4000', '60'), ('vrr_enabled', '715201', '2980', '2000', '120'),
            ('control (highest mode at half clock added)', '715201', '2980', '2000', '120')])
        self.assertEqual([r[5:] for r in rows[:-1]], [('0', '0')] * 6)
        self.assertEqual(rows[-1][5:], ('357600', '1'))


class XdrVrrPredict(unittest.TestCase):
    """#843 VRR11: --dp runs Linux's intel_vrr_is_capable and intel_vrr_compute_config (with the fork edits) on the
    XDR's captured EDID and DPCD, for every mode its EDID lists."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe, r = load_harness().build(cls.tmp.name)
        cls.build_error = r.stderr[-4000:] if r.returncode else None

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_dp(self):
        self.assertIsNone(self.build_error, self.build_error)
        edid, report = XDR_RUN / 'ah0.edid-slot1.bin', XDR_RUN / 'ah0.ext'
        if not edid.is_file() or not report.is_file():
            self.skipTest('private/lane-c/xdr fixtures not present')
        image = bytearray(0x2300)
        text = report.read_text()
        for key, offset in (('dpcd-000', 0), ('dpcd-2210', 0x2210)):
            data = bytes.fromhex(re.search(r'(?m)^%s ((?:[0-9a-f]{2} ?)+)$' % key, text).group(1).replace(' ', ''))
            image[offset:offset + len(data)] = data
        dpcd = Path(self.tmp.name) / 'xdr-dpcd.bin'
        dpcd.write_bytes(image)
        r = subprocess.run([str(self.exe), '--dp', '--edid', str(edid), '--dpcd', str(dpcd)], capture_output=True,
                           text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-4000:])
        self.assertNotIn('linux WARN', r.stdout)
        return r.stdout

    def row(self, out, mode, tag):
        m = re.search(r'(?m)^  %s %s: ok (\d) vtotal (\d+) vrr in_range (\d) enable (\d) vmin (\d+) flipline (\d+) '
                      r'vmax (\d+) guardband (\d+) vsync_start (\d+) vsync_end (\d+)$' % (re.escape(mode), tag), out)
        self.assertIsNotNone(m, (mode, tag))
        return tuple(int(v) for v in m.groups())

    def test_xdr_capable_with_its_range_and_as_sdp(self):
        # EDID 1.4, continuous frequency, range-limits-only 47-120 Hz; DPCD 0x007 = 0xc0, 0x2214 = 0x01
        out = self.run_dp()
        self.assertIn('intel_vrr_is_capable 1, monitor range 47-120 Hz, msa_timing_par_ignored 1, as_sdp_supported 1',
                      out)

    def test_xdr_non_joined_modes_run_vrr_as_the_macos_twins(self):
        out = self.run_dp()
        # 2560x1440@120 (483.29 MHz, htotal 2640, vtotal 1525): vmax 3894 = the twin's 1525 + 2369 (KmsHead), F2's
        # floor (54 Hz) 3390; the AS SDP sink gets vsync_start/end; on joined pipes (#968) the same under vrr_enabled,
        # nothing without it
        self.assertEqual(self.row(out, '2560x1440@120', 'edid floor'), (1, 1525, 1, 1, 1525, 1525, 3894, 85, 14, 6))
        self.assertEqual(self.row(out, '2560x1440@120', 'F2 floor'), (1, 1525, 1, 1, 1525, 1525, 3390, 85, 14, 6))
        self.assertEqual(self.row(out, '2560x1440@120', 'vrr_enabled 0')[3], 0)
        self.assertEqual(self.row(out, '2560x1440@120', 'joined'), self.row(out, '2560x1440@120', 'edid floor'))
        self.assertEqual(self.row(out, '2560x1440@120', 'joined vrr_enabled 0')[2:8], (0, 0, 0, 0, 0, 0))
        # 5K60 (924.14 MHz, htotal 5200, vtotal 2962): vmax 3781 = 2962 + 819; under F2 a 60 Hz rate keeps a 60 Hz floor: no range
        self.assertEqual(self.row(out, '5120x2880@60', 'edid floor')[:8], (1, 2962, 1, 1, 2962, 2962, 3781, 82))
        self.assertEqual(self.row(out, '5120x2880@60', 'F2 floor')[3:7], (0, 0, 0, 0))

    def test_xdr_joined_5k120_runs_vrr(self):
        # #968 VRR12: 5120x2880@120.042 (1 903 240 kHz, htotal 5200, vtotal 3049) needs pipes B+C with DSC, which
        # the harness's uncompressed link search does not fit (ok 0); its VRR step runs as intel_dp_compute_config
        # runs it after the link: vmin = flipline = vtotal 3049, vmax 7787 (47 Hz) or 6777 (F2's 54 Hz), guardband
        # 3049 - crtc_vblank_start 2880 = 169, AS SDP vsync_start/end 14/6; joined without vrr_enabled: nothing
        out = self.run_dp()
        self.assertEqual(self.row(out, '5120x2880@120', 'joined'), (0, 3049, 1, 1, 3049, 3049, 7787, 169, 14, 6))
        self.assertEqual(self.row(out, '5120x2880@120', 'joined F2 floor'),
                         (0, 3049, 1, 1, 3049, 3049, 6777, 169, 14, 6))
        self.assertEqual(self.row(out, '5120x2880@120', 'joined vrr_enabled 0')[2:], (0,) * 8)
        self.assertEqual(self.row(out, '5120x2880@120', 'edid floor')[2:], (0,) * 8)

    # Operation-count budgets of intel_vrr.c on the joined transcoder (display 20, AS SDP sink), per commit:
    # enable = the primary's set_transcoder_timings (VMIN, VMAX, CTL, FLIPLINE, EMP_AS_SDP_TL) + intel_vrr_enable
    # (PUSH_EN, VSYNC, CTL) + one push; flip = one TRANS_PUSH read per pipe's vblank evasion + one push; disable = the
    # primary's intel_vrr_disable (CTL, the VRR_EN_LIVE poll, PUSH 0, VSYNC 0) + set_transcoder_timings's CTL 0.
    BUDGETS = {'enable': (9, 0, 0), 'flip': (1, 2, 0), 'disable': (4, 0, 1)}   # writes, reads, polls

    def test_joined_transcoder_programming(self):
        out = PanelPredict.section(self.run_dp(), '== joined transcoder programming (#968 VRR12)')
        self.assertIn('mode 1903240 kHz htotal 5200 vtotal 3049 vblank_start 2880', out)
        self.assertIn('primary: secondary 0 vrr.enable 1 vmin 3049 vmax 7787 flipline 3049 guardband 169 '
                      'crtc_vblank_start 2880', out)
        self.assertIn('secondary: secondary 1 vrr.enable 1 uapi.vrr_enabled 0', out)
        # E-DISP-VRR-ADL through bsxe_vrr_requested: both pipes evade and timestamp at the same lines
        m = re.search(r'vblank_start primary vmin (\d+) vmax (\d+) secondary vmin (\d+) vmax (\d+)', out)
        self.assertEqual(m.groups(), ('2880', '7618', '2880', '7618'))
        calls = re.findall(r'(?m)^  call (\w+) (primary|secondary) (\w+): (\d+) ops$', out)
        ops = [(c, r, f, o, reg, int(v, 16)) for c, r, f, o, reg, v in
               re.findall(r'(?m)^  op (\w+) (primary|secondary) (\w+) ([wrp]) (\S+) 0x([0-9a-f]{8})$', out)]
        self.assertEqual([c[0] for c in calls], ['enable'] * 6 + ['flip'] * 4 + ['held'] * 2 + ['disable'] * 6)
        # the secondary's calls touch no register but its evasion's TRANS_PUSH read
        for c, r, f, n in calls:
            if r == 'secondary':
                self.assertEqual(int(n), 1 if f == 'evade' else 0, (c, f))
        # only transcoder B
        self.assertTrue(all(reg.endswith('(B)') for *_, reg, _ in ops), ops)
        # each timing register once per timing step, in the primary's call, with Linux's values
        timings = [o for o in ops if o[:3] == ('enable', 'primary', 'set_transcoder_timings') and o[3] == 'w']
        self.assertEqual({o[4]: o[5] for o in timings}, {'TRANS_VRR_VMIN(B)': 3048, 'TRANS_VRR_VMAX(B)': 7786,
                                                          'TRANS_VRR_CTL(B)': 0x200000a9,
                                                          'TRANS_VRR_FLIPLINE(B)': 3048, 'EMP_AS_SDP_TL(B)': 14})
        self.assertEqual(len(timings), 5)
        off = [o for o in ops if o[:3] == ('disable', 'primary', 'set_transcoder_timings')]
        self.assertEqual(off, [('disable', 'primary', 'set_transcoder_timings', 'w', 'TRANS_VRR_CTL(B)', 0)])
        for commit, (writes, reads, polls) in self.BUDGETS.items():
            mine = [o for o in ops if o[0] == commit]
            self.assertEqual(tuple(sum(o[3] == k for o in mine) for k in 'wrp'), (writes, reads, polls), commit)
            self.assertIn('commit %s: writes %d reads %d polls %d' % (commit, writes, reads, polls), out)
            sends = [i for i, o in enumerate(mine) if o[4] == 'TRANS_PUSH(B)' and o[3] == 'w' and o[5] & (1 << 30)]
            if commit == 'disable':
                self.assertEqual(sends, [])     # VRR off: no push
            else:   # one push, the primary's, the commit's last write after the secondary's turn
                self.assertEqual(sends, [max(i for i, o in enumerate(mine) if o[3] == 'w')])
                self.assertEqual(mine[sends[0]][:3], (commit, 'primary', 'send_push'))
        # E-DISP-VRR-PUSH: a flip whose push the bridge keeps for its requested latch time writes no register in
        # intel_vrr_send_push and is not counted as a push
        self.assertEqual([o for o in ops if o[0] == 'held'], [])
        self.assertIn('commit held: writes 0 reads 0 polls 0', out)
        self.assertEqual(re.findall(r'pushes (\d+)', out), ['1', '2', '2', '2'])   # E-DISP-VRR-PUSH's counter
        # the enable sets VRR_CTL_VRR_ENABLE on the timing step's CTL, the disable clears it again
        self.assertIn(('enable', 'primary', 'enable', 'w', 'TRANS_VRR_CTL(B)', 0xa00000a9), ops)
        self.assertIn(('disable', 'primary', 'disable', 'w', 'TRANS_VRR_CTL(B)', 0x200000a9), ops)


if __name__ == '__main__':
    unittest.main()
