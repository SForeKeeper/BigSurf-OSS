"""Saved loop probes separate input rounding from divergent control flow."""
import os
import json
import hashlib
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_QUAD_PROFILE_EVIDENCE')

@unittest.skipUnless(EVIDENCE,'set quad profile evidence root')
class LoopRounding(unittest.TestCase):
    def pixels(self,case,backend):
        root=Path(EVIDENCE)/'quad-loop-controls'/case
        path=root/'native.rgba16' if backend=='native' else root/backend/'ca-perspective-38.rgba16'
        data=path.read_bytes()
        self.assertEqual(len(data),256*128*8)
        return list(struct.iter_unpack('<4e',data))

    def differences(self,case,backend):
        native=self.pixels(case,'native');actual=self.pixels(case,backend)
        return [sum(n[i]!=a[i] for n,a in zip(native,actual)) for i in range(4)]

    def test_native_loop_and_predication_agree(self):
        self.assertEqual(self.pixels('loop_value','native'),self.pixels('predicated_value','native'))
        self.assertEqual(self.pixels('loop','native'),self.pixels('predicated_derivative','native'))

    def test_value_error_is_in_widened_component(self):
        for case in ('loop_value','predicated_value'):
            self.assertEqual(self.differences(case,'intel'),[169,0,0,0])
            self.assertEqual(self.differences(case,'cpu'),[169,8,0,0])
            for native,actual in zip(self.pixels(case,'native'),self.pixels(case,'intel')):
                self.assertGreaterEqual(abs(native[0]),abs(actual[0]))

    def test_arithmetic_demand_preserves_loop_value_equivalence(self):
        self.assertEqual(self.pixels('loop_value','cpu-arithmetic-v1'),
                         self.pixels('predicated_value','cpu-arithmetic-v1'))
        for case in ('loop_value','predicated_value'):
            self.assertEqual(self.differences(case,'cpu-arithmetic-v1'),[3,8,0,0])
        for case,expected in [('loop',60),('predicated_derivative',26)]:
            native=self.pixels(case,'native');actual=self.pixels(case,'cpu-arithmetic-v1')
            self.assertEqual(sum(n!=a for n,a in zip(native,actual)),expected)

    def test_intel_arithmetic_demand_matches_all_native_controls(self):
        root=Path(EVIDENCE)
        report=json.loads((root/'quad-loop-controls/intel-arithmetic-v1-results.json').read_text())
        build=json.loads((root/'quad-intel-arithmetic-v1/build.json').read_text())
        self.assertEqual(report['executable_sha256'],build['executable_sha256'])
        self.assertEqual([r['id'] for r in report['runs']],
                         ['loop','loop_value','predicated_value','predicated_derivative'])
        for row in report['runs']:
            self.assertEqual(row['exit'],0)
            path=root/'quad-loop-controls'/row['id']/'intel-arithmetic-v1/ca-perspective-38.rgba16'
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(),row['actual_sha256'])
            self.assertEqual(self.pixels(row['id'],'native'),self.pixels(row['id'],'intel-arithmetic-v1'))

    def test_rejected_demand_propagation_regresses_loop_y(self):
        self.assertEqual(self.differences('predicated_value','cpu-demand-v1'),[3,8,0,0])
        self.assertEqual(self.differences('loop_value','cpu-demand-v1'),[3,398,0,0])
        root=Path(EVIDENCE)
        self.assertEqual((root/'quad-loop-demand-original.bin').read_bytes(),
                         (root/'quad-profile-cpu-clip-v2/output.bin').read_bytes())
        self.assertIn('nir_op_f2f32',(root/'quad-loop-demand-rejected.patch').read_text())

if __name__=='__main__':unittest.main()
