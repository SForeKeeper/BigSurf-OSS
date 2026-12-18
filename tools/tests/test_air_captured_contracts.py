"""Captured compilation contracts are bound to exact inputs and backend basis."""
import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import unittest
ROOT=Path(__file__).resolve().parents[2]
APPLY=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/evaluate_ca.py'))['apply_backend_contract']

class CapturedContracts(unittest.TestCase):
    def setUp(self):
        self.stages=[dict(pipeline=0,stage='vertex',entry='v',air_sha256='a'*64,constants={}),dict(pipeline=0,stage='fragment',entry='f',air_sha256='b'*64,constants={'0':1})]
        self.record=dict(pipeline=0,stage='fragment',air_sha256='b'*64,resource_profile={'coherent_framebuffer_fetch':True},basis='backend test evidence')
        self.contract=dict(schema=1,capture_sha256='c'*64,stages=[self.record])

    def test_changes_only_selected_stage_identity(self):
        original=copy.deepcopy(self.stages)
        plain=APPLY(self.stages,None,'c'*64)
        profiled=APPLY(self.stages,self.contract,'c'*64)
        self.assertEqual(self.stages,original)
        self.assertEqual(plain[0],profiled[0]);self.assertNotEqual(plain[1]['compile_key'],profiled[1]['compile_key'])
        self.assertEqual(profiled[1]['constants'],original[1]['constants'])
        self.assertEqual(profiled[1]['profile_basis'],self.record['basis'])

    def test_stale_unknown_duplicate_and_unattributed_refuse(self):
        bad=[dict(self.contract,capture_sha256='d'*64),dict(self.contract,schema=2)]
        for fields in [dict(air_sha256='e'*64),dict(pipeline=1),dict(stage='compute'),dict(basis=''),dict(resource_profile=None)]:
            bad.append(dict(self.contract,stages=[dict(self.record,**fields)]))
        bad.append(dict(self.contract,stages=[self.record,self.record]))
        for contract in bad:
            with self.assertRaises(ValueError):APPLY(self.stages,contract,'c'*64)

    @unittest.skipUnless(os.environ.get('BIGSURF_CAPTURED_CONTRACT_ROOT'),'set captured contract evidence root')
    def test_real_capture_all_stages_compile(self):
        root=Path(os.environ['BIGSURF_CAPTURED_CONTRACT_ROOT'])
        original=json.loads((root/'captured-current-unprofiled/results.json').read_text())
        result=json.loads((root/'captured-current-profiled/results.json').read_text())
        contract_path=root/'captured-current-backend-contract.json';contract=json.loads(contract_path.read_text())
        self.assertEqual(result['capture_sha256'],hashlib.sha256((root/'ca-perspective/report.json').read_bytes()).hexdigest())
        self.assertEqual(result['backend_contract_sha256'],hashlib.sha256(contract_path.read_bytes()).hexdigest())
        self.assertEqual(result['compiler_sha256'],original['compiler_sha256'])
        self.assertEqual(result['stages'],APPLY(original['stages'],contract,result['capture_sha256']))
        self.assertEqual((len(result['stages']),result['compiled'],result['capture_gaps']),(22,22,[]))
        self.assertTrue(all(r['compiled'] and r['exit']==0 for r in result['results']))
        missing={(r['pipeline'],r['stage']) for r in original['results'] if not r['compiled']}
        self.assertEqual(missing,{(2,'fragment'),(10,'fragment')})
        declared={(r['pipeline'],r['stage']) for r in result['stages'] if 'resource_profile' in r}
        self.assertEqual(declared,missing)

if __name__=='__main__':unittest.main()
