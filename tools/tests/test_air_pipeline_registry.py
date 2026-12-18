"""Stable pipeline identity and explicit newly observed contract detection."""
import copy
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
spec=importlib.util.spec_from_file_location('pipeline_registry',ROOT/'userspace/SurfinAir/corpus/pipeline_registry.py')
r=importlib.util.module_from_spec(spec);spec.loader.exec_module(r)
EVIDENCE=os.environ.get('BIGSURF_PIPELINE_REGISTRY_EVIDENCE')


def fixture():
    pipeline={k:0 for k in r.FIELDS}
    pipeline.update(created=True,binding_reflection_observed=True,attachments=[{'index':0,'format':80,'blend':False}],
                    attributes=[{'index':0,'format':31,'buffer':1,'offset':0}],layouts=[{'index':1,'stride':16}],
                    bindings=[[],[]],samples=1,scene='solid',label='temporary')
    stages={name:dict(entry=name,air_sha256='a'*64,constants={'0':0},unset_indices=['1']) for name in ('vertex','fragment')}
    return pipeline,stages


def registry(contract):
    profile={'os':'build','device':'device','capability_profile':'native'}
    return dict(schema=1,pipelines={r.key(contract):{'contract':contract,'observations':[]}},
                profiles={r.key(profile):profile},gaps=[])


class Identity(unittest.TestCase):
    def test_ignores_ephemeral_identity_and_order(self):
        p,s=fixture();p['attachments'].append({'index':1,'format':115,'blend':False})
        before=r.canonical_pipeline(p,s);p.update(id=99,label='other',scene='animation');p['attachments'].reverse()
        self.assertEqual(r.key(before),r.key(r.canonical_pipeline(p,s)))

    def test_changes_in_all_contract_dimensions_are_new_keys(self):
        p,s=fixture();base=r.canonical_pipeline(p,s)
        changes=[('format',lambda p,s:p['attachments'][0].update(format=115)),
                 ('blend',lambda p,s:p['attachments'][0].update(blend=True)),
                 ('layout',lambda p,s:p['layouts'][0].update(stride=32)),
                 ('attribute',lambda p,s:p['attributes'][0].update(offset=8)),
                 ('sample',lambda p,s:p.update(samples=4)),
                 ('depth',lambda p,s:p.update(depth_format=252)),
                 ('binding',lambda p,s:p['bindings'][1].append({'type':2,'index':3,'name':'image','used':True})),
                 ('constant',lambda p,s:s['fragment']['constants'].update({'0':1})),
                 ('air',lambda p,s:s['vertex'].update(air_sha256='b'*64)),
                 ('entry',lambda p,s:s['fragment'].update(entry='other'))]
        for name,change in changes:
            with self.subTest(name=name):
                p1,s1=copy.deepcopy((p,s));change(p1,s1);contract=r.canonical_pipeline(p1,s1)
                verdict=r.compare(registry(base),registry(contract))
                self.assertFalse(verdict['registry_match']);self.assertEqual(len(verdict['new_pipeline_keys']),1)

    def test_missing_evidence_and_new_schema_refused(self):
        for field,value in [('created',False),('binding_reflection_observed',False),('new_feature',1)]:
            p,s=fixture();p[field]=value
            with self.assertRaises(ValueError):r.canonical_pipeline(p,s)
        p,s=fixture();p['attributes']*=2
        with self.assertRaises(ValueError):r.canonical_pipeline(p,s)
        p,s=fixture();del s['fragment']
        with self.assertRaises(ValueError):r.canonical_pipeline(p,s)

    def test_profiles_gaps_and_tampering_do_not_pass(self):
        p,s=fixture();base=registry(r.canonical_pipeline(p,s));observed=copy.deepcopy(base)
        profile={'os':'new','device':'device','capability_profile':'native'}
        observed['profiles']={r.key(profile):profile}
        self.assertFalse(r.compare(base,observed)['registry_match'])
        observed=copy.deepcopy(base);observed['gaps']=[{'reason':'unresolved AIR'}]
        self.assertFalse(r.compare(base,observed)['registry_match'])
        self.assertFalse(r.compare(observed,base)['registry_match'])
        observed=copy.deepcopy(base);next(iter(observed['pipelines'].values()))['contract']['samples']=8
        with self.assertRaisesRegex(ValueError,'integrity'):r.compare(base,observed)

    def test_artifact_integrity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);(root/'file').write_bytes(b'original');digest=r.sha(root/'file')
            self.assertEqual(r.checked_file(root,'file',digest),root/'file')
            (root/'file').write_bytes(b'changed')
            for name in ['file','../file','/file','missing']:
                with self.assertRaises(ValueError):r.checked_file(root,name,digest)


class Kernels(unittest.TestCase):
    """Compute/tile pipelines resolve through the real resolver and become required contracts."""
    def capture(self,root):
        (root/'k.air').write_bytes(b'air');digest=r.sha(root/'k.air')
        matrix={'functions':[dict(stage='kernel',name='tile_downsample_4',file='k.air',sha256=digest,function_constants=[])]}
        pipeline=dict(id=0,scene='blur-filter',kind='tile',label='',created=True,binding_reflection_observed=True,
                      bindings=[{'name':'tex','index':0,'type':2,'access':0,'used':True}],
                      details={'attachments':[{'index':1,'format':115},{'index':0,'format':80}],'samples':1,
                               'threadgroup_size_matches_tile_size':False,'max_total_threads_per_threadgroup':256},
                      function={'name':'tile_downsample_4','source_name':'tile_downsample_4','declared_constants':[],
                                'captured_constants':{},'specialization_observed':False})
        capture=dict(schema=8,uncaptured_pipeline_calls=[],compute_pipelines=[pipeline],
                     compute_dispatches=[{'id':0,'scene':'blur-filter','kind':'tile','pipeline_id':0}])
        return capture,matrix

    def collect(self,capture,matrix,root):
        pipelines,gaps={},[]
        r.collect_kernels(capture,matrix,root,'report','profile',pipelines,gaps)
        return pipelines,gaps

    def test_dispatches_become_observations_of_kind_specific_keys(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);capture,matrix=self.capture(root);pipelines,gaps=self.collect(capture,matrix,root)
            self.assertEqual(gaps,[]);(identity,entry),=pipelines.items()
            self.assertEqual(entry['contract']['stages']['kernel']['entry'],'tile_downsample_4')
            self.assertEqual([a['index'] for a in entry['contract']['details']['attachments']],[0,1])
            self.assertEqual(entry['observations'][0]['dispatches'],[{'id':0,'scene':'blur-filter'}])
            changed=copy.deepcopy(capture);changed['compute_pipelines'][0]['details']['samples']=4
            self.assertNotEqual(set(self.collect(changed,matrix,root)[0]),{identity})

    def test_unrecorded_work_is_a_gap(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);capture,matrix=self.capture(root)
            cases={'capture predates':lambda c:c.update(schema=7),
                   'uncaptured pipeline entry point':lambda c:c['uncaptured_pipeline_calls'].append({'scene':'s','selector':'newRenderPipelineStateWithMeshDescriptor:error:'}),
                   'unrecorded pipeline':lambda c:c['compute_dispatches'].append({'id':1,'scene':'s','kind':'compute','pipeline_id':None}),
                   'lookup missing':lambda c:c['compute_pipelines'][0]['function'].update(source_name='other'),
                   'fields changed':lambda c:c['compute_pipelines'][0].update(new_feature=1)}
            for reason,change in cases.items():
                with self.subTest(reason=reason):
                    c=copy.deepcopy(capture);change(c);gaps=self.collect(c,matrix,root)[1]
                    self.assertTrue(any(reason in g['reason'] for g in gaps),gaps)


@unittest.skipUnless(EVIDENCE,'set pipeline registry evidence root')
class CapturedEvidence(unittest.TestCase):
    def test_known_captures_and_new_pipeline_detection(self):
        root=Path(EVIDENCE)
        base=json.loads((root/'pipeline-registry-base/registry.json').read_text())
        observed=json.loads((root/'pipeline-registry-new/registry.json').read_text())
        combined=json.loads((root/'pipeline-registry-all/registry.json').read_text())
        self.assertEqual(len(base['pipelines']),9);self.assertEqual(len(combined['pipelines']),11)
        self.assertEqual(len(combined['profiles']),1);self.assertEqual(combined['gaps'],[])
        verdict=r.compare(base,observed);self.assertFalse(verdict['registry_match'])
        self.assertEqual(len(verdict['new_pipeline_keys']),2)
        self.assertTrue(r.compare(combined,observed)['registry_match'])
        variants={r.key(s) for p in combined['pipelines'].values() for s in p['contract']['stages'].values()}
        self.assertEqual(len(variants),13)
        self.assertEqual(sum(len(p['observations']) for p in combined['pipelines'].values()),31)


if __name__=='__main__':unittest.main()
