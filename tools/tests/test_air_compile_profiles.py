"""Explicit specialization resources: identity, provenance and CLI admission."""
import copy
import contextlib
import hashlib
import io
import sys
from unittest import mock
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[2]
SWEEP=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/specialization_sweep.py'))

class ProfileManifest(unittest.TestCase):
    def setUp(self):
        self.function=dict(library='QuartzCore',file='shader.air',sha256='a'*64,name='tile',identity='QuartzCore/thin/tile',function_constants=[])
        self.matrix={'functions':[self.function]}
        self.record=dict(air_sha256='a'*64,entry='tile',basis='declared native fixture geometry; compile-only',resource_profile={'imageblock':{'width':16,'height':16}})

    def load(self,record):
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'profiles.json';path.write_text(json.dumps(dict(schema=1,profiles=record)))
            return SWEEP['load_profiles'](path,self.matrix)

    def test_resources_change_target_identity(self):
        plain,_=SWEEP['generate'](self.matrix)
        profiled,_=SWEEP['generate'](self.matrix,self.load([self.record]))
        changed=copy.deepcopy(self.record);changed['resource_profile']['imageblock']['width']=8
        other,_=SWEEP['generate'](self.matrix,self.load([changed]))
        self.assertEqual(len({plain[0]['key'],profiled[0]['key'],other[0]['key']}),3)
        self.assertNotIn('resource_profile',plain[0]);self.assertEqual(profiled[0]['profile_basis'],self.record['basis'])
        self.assertEqual(profiled[0]['resource_profile'],self.record['resource_profile'])

    def test_unknown_duplicate_and_unattributed_profiles_refuse(self):
        unknown=dict(self.record,air_sha256='b'*64)
        no_basis=dict(self.record,basis='')
        for records in [[unknown],[no_basis],[self.record,self.record]]:
            with self.assertRaises(ValueError):self.load(records)

    def test_sweep_forwards_profile_to_compiler(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);corpus=root/'corpus';corpus.mkdir();(corpus/'shader.air').write_bytes(b'controlled fixture')
            (corpus/'files.json').write_text('{}')
            function=dict(self.function,sha256=hashlib.sha256(b'controlled fixture').hexdigest())
            matrix=dict(functions=[function],corpus_files_sha256=hashlib.sha256(b'{}').hexdigest())
            matrix_path=root/'matrix.json';matrix_path.write_text(json.dumps(matrix))
            record=dict(self.record,air_sha256=function['sha256']);profiles=root/'profiles.json'
            profiles.write_text(json.dumps(dict(schema=1,profiles=[record])))
            compiler=root/'compiler';compiler.write_text('#!'+sys.executable+'\nimport json,sys\nassert len(sys.argv)==5\nassert json.loads(sys.argv[4])=='+repr(record['resource_profile'])+'\n')
            compiler.chmod(0o700);output=root/'output'
            argv=['sweep','--matrix',str(matrix_path),'--corpus',str(corpus),'--compiler',str(compiler),'--resource-profiles',str(profiles),'--output',str(output),'--jobs','1']
            with mock.patch.object(sys,'argv',argv),contextlib.redirect_stdout(io.StringIO()):SWEEP['main']()
            summary=json.loads((output/'summary.json').read_text());self.assertEqual(summary['counts'],{'compiled':1})
            manifest=json.loads((output/'targets.json').read_text())
            self.assertEqual(manifest['resource_profiles_sha256'],hashlib.sha256(profiles.read_bytes()).hexdigest())
            self.assertEqual(manifest['targets'][0]['profile_basis'],record['basis'])

    @unittest.skipUnless(os.environ.get('BIGSURF_COMPILE_PROFILE_RESULTS'),'set compile profile results.json')
    def test_real_compiler_profiles(self):
        report=json.loads(Path(os.environ['BIGSURF_COMPILE_PROFILE_RESULTS']).read_text())
        self.assertEqual(len(report['cases']),14)
        for row in report['cases']:self.assertEqual(row['exit'],row['expected_exit'],row['id']+': '+row['stderr'])
        successful={r['id'] for r in report['cases'] if r['exit']==0}
        self.assertEqual(successful,{'legacy','explicit','implicit','export','boolean-fetch'})

if __name__=='__main__':unittest.main()
