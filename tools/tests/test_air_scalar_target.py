"""R32Float third attachment writes, coherent reads, masks and perspective capture."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE=os.environ.get('BIGSURF_SCALAR_TARGET_EVIDENCE')


@unittest.skipUnless(EVIDENCE,'set scalar attachment evidence root')
class ScalarTarget(unittest.TestCase):
    def test_independent_attachment_oracles(self):
        root=Path(EVIDENCE);corpus=root/'native-scalar-target'
        cases={c['id']:c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for kind,draws,mask in [('write',1,1),('fetch',1,1),('fetch',3,1),('fetch',3,0)]:
            name=f'scalar-target-{kind}-{draws}-mask{mask}';case=cases[name]
            self.assertEqual(case['scalar_target']['format'],'r32float')
            raw=(corpus/case['scalar_target']['input']).read_bytes()
            initial=[v[0] for v in struct.iter_unpack('<f',raw)]
            primary=bytearray();auxiliary=bytearray();scalar=bytearray()
            for i,value in enumerate(initial):
                previous=value+(draws-1)*mask
                primary.extend((255,0,0,255) if kind=='write' else (int(previous),0,0,255))
                auxiliary.extend(struct.pack('<4e',.5 if kind=='write' else previous/8,1,2,4))
                scalar.extend(struct.pack('<f',(i%64)%17-8 if kind=='write' else value+draws*mask))
            expected=primary+auxiliary+scalar
            self.assertEqual((corpus/case['expected']).read_bytes(),expected)
            for output in [corpus/'outputs'/(name+'.bin'),root/'cpu-scalar-target'/(name+'.bin'),root/'intel-scalar-target'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(output.read_bytes(),expected)
            if not mask:self.assertEqual(scalar,raw)

    def test_corpus_and_prior_scenes(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',238),('intel',240)]:
            rows=json.loads((root/(backend+'-scalar-target')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/('scenes-scalar-'+backend)/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11);self.assertTrue(all(r['exit']==0 and r['pass'] for r in scenes))

    def test_generic_vertex_executed_but_precision_gap_retained(self):
        root=Path(EVIDENCE);state=json.loads((root/'ca-perspective/capture/capture.json').read_text())
        self.assertEqual(len(state['frames']),12)
        draws=[d for d in state['draws'] if d['scene']=='perspective']
        self.assertEqual(len(draws),2)
        pipeline=state['pipelines'][draws[-1]['pipeline_id']]
        self.assertEqual(pipeline['vertex']['source_name'],'fixed_vert_lph_gen')
        self.assertEqual([(a['index'],a['format']) for a in pipeline['attachments']],[(0,80),(1,115),(2,55)])
        native=json.loads((root/'perspective-native/results.json').read_text());self.assertTrue(native['pass'])
        expected=(root/'perspective-bundle-v2/expected.bgra').read_bytes()
        for name in ['perspective-cpu-v3','perspective-intel-v4']:
            report=json.loads((root/name/'results.json').read_text());self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'],2)
            leaf=report['passes'][0]['report'];self.assertTrue(all(r['exit']==0 for r in leaf['runs']))
            path=root/name/'encoder-17'/(leaf['runs'][-1]['id']+'.bgra');actual=path.read_bytes()
            differences=[(i//4%256,i//4//256,i%4,a,b) for i,(a,b) in enumerate(zip(expected,actual)) if a!=b]
            self.assertEqual(differences,[(82,26,2,120,119),(24,116,2,9,8)])

    def test_provenance(self):
        root=Path(EVIDENCE);stage=json.loads((root/'scalar-target-stage.json').read_text())
        for name,digest in stage['artifacts'].items():self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(),digest)


if __name__=='__main__':unittest.main()
