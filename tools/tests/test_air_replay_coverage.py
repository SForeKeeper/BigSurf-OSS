"""Pipeline replay joins must verify execution, identity and actual pixel bytes."""
import copy
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus'
join=runpy.run_path(str(ROOT/'replay_coverage.py'))
portable=runpy.run_path(str(ROOT/'portable_ca.py'))
EVIDENCE=os.environ.get('BIGSURF_REPLAY_COVERAGE_EVIDENCE')


class CaseContract(unittest.TestCase):
    def test_executed_descriptors_and_dynamic_resources(self):
        original={'blend':False,'textures':[{'producer_resource':7,'resource_id':7}],
                  'auxiliary_target':{'format':'rgba16float'}}
        actual=copy.deepcopy(original);actual['textures'][0]['input']='generated.bin'
        actual['auxiliary_target']['input']='prior.bin'
        join['verify_spec'](original,actual)
        actual['blend']=True
        with self.assertRaisesRegex(ValueError,'differs'):join['verify_spec'](original,actual)
        actual['blend']=False;actual['textures'][0]['resource_id']=8
        with self.assertRaisesRegex(ValueError,'texture'):join['verify_spec'](original,actual)


class AcceptedRenderDifferences(unittest.TestCase):
    def test_only_named_pixels_within_the_bound_pass(self):
        expected=bytes(4*4*2);accepted=[{'pixels':[[1,1]],'maximum_absolute_error':1}]
        actual=bytearray(expected);actual[(1*4+1)*4+2]=1
        self.assertTrue(join['accepted_bytes'](bytes(actual),expected,4,accepted))
        self.assertFalse(join['accepted_bytes'](bytes(actual),expected,4,[]))
        actual[(1*4+1)*4+2]=2
        self.assertFalse(join['accepted_bytes'](bytes(actual),expected,4,accepted))
        actual[(1*4+1)*4+2]=1;actual[0]=1
        self.assertFalse(join['accepted_bytes'](bytes(actual),expected,4,accepted))


class Gates(unittest.TestCase):
    """N3 gates follow from the joined evidence; every missing input keeps a gate open."""
    def complete(self):
        scenes=sorted({s for scenes in join['SCENARIOS'].values() for s in scenes}-set(join['DISPLAY_SCENES']))
        result={'operation_summary':{'operations_without_explicit_semantic_case':0},'unclaimed_operations':[],
                'native_reference_disagreements':{'cpu':[],'intel':[]},'pipeline_registry_gaps':[],'replay_gaps':[],
                'missing_pipeline_keys':{'cpu':[],'intel':[]},'missing_observed_draws':{'cpu':[],'intel':[]},
                'missing_observed_dispatches':{'cpu':[],'intel':[]},'covered_pipeline_keys':{'cpu':['k'],'intel':['k']},
                'replays':[{'scene':s,'backend':b,'pass':True} for s in scenes for b in ('cpu','intel')]}
        sweep={'summary':{'evaluation_complete':True,'counts':{},'groups':{'base':{'compiled':2,'unset-constant':1},'stress':{'compiled':4}}},
               'targets':{'missing_specializations':[]}}
        return result,sweep

    def test_only_physical_display_transitions_remain_when_all_else_is_met(self):
        result,sweep=self.complete();gates=join['derive_gates'](result,sweep,{'os':'frozen','status':'accepted','accepted_by':'owner'})
        self.assertEqual([n for n,g in gates.items() if g['status']=='open'],['N3.5','N3.6'])
        self.assertEqual(gates['N3.5']['reasons'],['scenario physical display transitions: no passing replay on every backend'])

    def test_surface_display_transition_replays_close_their_scenario(self):
        result,sweep=self.complete();freeze={'os':'frozen','status':'accepted','accepted_by':'owner'}
        result['display_transition_replays']=[{'scene':s,'backend':b,'pass':True} for s in join['DISPLAY_SCENES'] for b in ('cpu','intel')]
        self.assertEqual([n for n,g in join['derive_gates'](result,sweep,freeze).items() if g['status']=='open'],[])
        result['display_transition_replays'][0].update({'pass':False,'reason':'final frame 4 bytes'})
        gates=join['derive_gates'](result,sweep,freeze)
        self.assertEqual(gates['N3.5']['reasons'],['cpu: display-start: final frame 4 bytes','scenario physical display transitions: no passing replay on every backend'])

    def test_accepted_exclusion_holds_only_while_unselected(self):
        result,sweep=self.complete();freeze={'os':'frozen','status':'accepted','accepted_by':'owner'}
        sweep['summary']['groups']['base']['imageblock']=2;sweep['imageblock_base_targets']=['QC/tile_a','QC/tile_b']
        sweep['targets']['missing_specializations']=[{'function':'QC/air64-13/frag_lpf'},{'function':'QC/air64-13/frag_lph'}]
        why='not selected on the Mac or the Surface profile'
        exclusions=[{'kind':'actual-constants','function':'QC/air64-13/frag_lpf','reason':why},
                    {'kind':'imageblock-target','function':'QC/tile_a','reason':why},
                    {'kind':'imageblock-target','function':'QC/tile_b','reason':why}]
        gate=join['derive_gates'](result,sweep,freeze,(),exclusions,{'frag_lph','other'})['N3.2']
        # Not selected: the gate waits only on the function without an exclusion.
        self.assertEqual(gate['reasons'],['no actual constants for QC/air64-13/frag_lph'])
        self.assertEqual(len(gate['accepted']),3);self.assertNotIn('excluded_but_selected',gate)
        gate=join['derive_gates'](result,sweep,freeze,('frag_lph',),exclusions,{'frag_lph'})['N3.2']
        self.assertEqual(gate['status'],'met')
        # Selected (Mac capture or Surface census): reported, and the gate fails on it again.
        gate=join['derive_gates'](result,sweep,freeze,('frag_lph',),exclusions,{'frag_lph','frag_lpf','tile_b'})['N3.2']
        self.assertEqual(gate['status'],'open')
        self.assertEqual(gate['reasons'],['no actual constants for QC/air64-13/frag_lpf','1 base targets: imageblock'])
        self.assertEqual([e['function'] for e in gate['excluded_but_selected']],['QC/air64-13/frag_lpf','QC/tile_b'])
        self.assertEqual([e['function'] for e in gate['accepted']],['QC/tile_a'])
        # A selected function whose constants a capture supplies meets the gate on its own.
        gate=join['derive_gates'](result,sweep,freeze,('frag_lph','frag_lpf'),exclusions,{'frag_lph','frag_lpf','tile_b'})['N3.2']
        self.assertEqual(gate['reasons'],['1 base targets: imageblock'])

    def test_each_evidence_gap_opens_its_gate(self):
        cases=[('N3.1',lambda r,s:r['unclaimed_operations'].append('air:x')),
               ('N3.2',lambda r,s:s['targets']['missing_specializations'].append({'function':'f'})),
               ('N3.2',lambda r,s:s['summary']['groups']['stress'].update(imageblock=1)),
               ('N3.2',lambda r,s:s['summary']['groups']['base'].update({'framebuffer-fetch':1})),
               ('N3.3',lambda r,s:r['native_reference_disagreements']['cpu'].append('sign')),
               ('N3.4',lambda r,s:r['pipeline_registry_gaps'].append({'reason':'capture predates compute/tile pipeline capture'})),
               ('N3.5',lambda r,s:r['missing_observed_dispatches']['intel'].append({})),
               ('N3.5',lambda r,s:r['replays'].__setitem__(0,dict(r['replays'][0],**{'pass':False}))),
               ('N3.5',lambda r,s:r.__setitem__('replays',[x for x in r['replays'] if not x['scene'].startswith('blur')]))]
        for name,change in cases:
            with self.subTest(gate=name):
                result,sweep=self.complete();change(result,sweep)
                gates=join['derive_gates'](result,sweep,{'os':'frozen','status':'accepted','accepted_by':'owner'})
                self.assertEqual(gates[name]['status'],'open');self.assertIn(name+' open',gates['N3.6']['reasons'])
        result,sweep=self.complete()
        self.assertEqual(join['derive_gates'](result,None,{'os':'frozen','status':'accepted','accepted_by':'owner'})['N3.2']['status'],'open')
        self.assertEqual(join['derive_gates'](result,sweep,None)['N3.4']['status'],'open')
        self.assertEqual(join['derive_gates'](result,sweep,{'os':'frozen','status':'draft','accepted_by':None})['N3.4']['status'],'open')

    def test_attributed_disagreements_stop_blocking_only_by_owner_decision(self):
        result,sweep=self.complete()
        result['native_reference_disagreements']={'cpu':['sign','other'],'intel':['sign']}
        result['native_reference_diagnostics']={'evidence':{'findings':[{'case':'sign','classification':'signed zero'}]}}
        freeze={'os':'frozen','status':'accepted','accepted_by':'owner'}
        self.assertEqual(len(join['derive_gates'](result,sweep,freeze)['N3.3']['reasons']),3)
        gate=join['derive_gates'](result,sweep,dict(freeze,owner_decisions={'attributed_disagreements_nonblocking':True}))['N3.3']
        self.assertEqual(gate['reasons'],['cpu: native disagreement other'])
        self.assertEqual([(a['backend'],a['case']) for a in gate['accepted']],[('cpu','sign'),('intel','sign')])

    def test_accepted_kernel_difference_is_bounded_to_its_entry_and_scene(self):
        accepted=[{'scene':'blur-radii','entry':'narrow_blur_23_compute','maximum_absolute_error':1,'attribution':'reassoc'}]
        epoch={'maximum_absolute_error':1,'different_bytes':36}
        self.assertIsNotNone(join['accepted_difference']('blur-radii','narrow_blur_23_compute',epoch,accepted))
        self.assertIsNone(join['accepted_difference']('blur-radii','narrow_blur_23_compute',dict(epoch,maximum_absolute_error=2),accepted))
        self.assertIsNone(join['accepted_difference']('blur-radii','narrow_blur_19_compute',epoch,accepted))
        self.assertIsNone(join['accepted_difference']('backdrop','narrow_blur_23_compute',epoch,accepted))


@unittest.skipUnless(EVIDENCE,'set joined replay evidence root')
class CapturedReplay(unittest.TestCase):
    def setUp(self):
        self.root=Path(EVIDENCE)
        self.bundle=self.root/'joined-solid-bundle';self.output=self.root/'joined-cpu/solid'
        self.registry=json.loads((self.root/'pipeline-registry-joined/registry.json').read_text())
        self.manifest=json.loads((self.bundle/'manifest.json').read_text())
        self.report=json.loads((self.output/'results.json').read_text())
        self.executable=self.report['executable_sha256']

    def test_bundle_verification_preserves_registry_and_draw_identity(self):
        before=copy.deepcopy(self.registry)
        record=join['verify_bundle'](self.bundle,self.registry)
        self.assertEqual(self.registry,before)
        expected=join['observed_draws'](self.registry)
        self.assertEqual(len(record['observed_draws']),len(self.manifest['cases']))
        self.assertTrue(all(join['key'](d) in expected for d in record['observed_draws']))

    def test_preflight_needs_no_execution_and_credits_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            index=Path(tmp)/'index.json'
            index.write_text(json.dumps([{'scene':self.manifest['scene'],'bundle':str(self.bundle)}]))
            report=join['preflight'](index,self.root/'pipeline-registry-joined/registry.json')
            self.assertTrue(report['ready_for_execution'])
            self.assertFalse(report['execution_verified'])
            self.assertEqual(report['n3_acceptance'],'incomplete')
            self.assertNotIn('covered_pipeline_keys',report)

    def test_preflight_rejects_legacy_and_forged_identity(self):
        mutations=[
            ('scene',lambda m:m.pop('scene')),
            ('captured_draw_id',lambda m:m['cases'][0].pop('captured_draw_id')),
            ('observations',lambda m:m.update(capture_report_sha256='0'*64)),
            ('observations',lambda m:m['cases'][0].update(captured_draw_id=-1)),
            ('pipeline key',lambda m:m['cases'][0].update(pipeline_key='0'*64)),
        ]
        for reason,mutate in mutations:
            with self.subTest(reason=reason),tempfile.TemporaryDirectory() as tmp:
                bundle=Path(tmp)/'bundle';shutil.copytree(self.bundle,bundle)
                manifest=copy.deepcopy(self.manifest);mutate(manifest)
                (bundle/'manifest.json').write_text(json.dumps(manifest))
                files=json.loads((bundle/'files.json').read_text())
                files['manifest.json']=join['sha'](bundle/'manifest.json')
                (bundle/'files.json').write_text(json.dumps(files))
                index=Path(tmp)/'index.json'
                index.write_text(json.dumps([{'scene':self.manifest['scene'],'bundle':'bundle'}]))
                report=join['preflight'](index,self.root/'pipeline-registry-joined/registry.json')
                self.assertFalse(report['ready_for_execution'])
                self.assertIn(reason,report['scenes'][0]['reason'])
                self.assertFalse(report['execution_verified'])

    def test_full_join_retains_undrawn_pipeline(self):
        root=self.root
        report=join['evaluate'](root/'joined-replay-index.json',root/'pipeline-registry-joined/registry.json',
                                root/'matrix-uint-texture/matrix.json',root/'cpu-uint-texture/results.json',
                                root/'intel-uint-texture/results.json',root/'intel-joined-build.json')
        self.assertEqual(report['replay_gaps'],[]);self.assertEqual(len(report['replays']),22)
        self.assertFalse(report['observed_pipeline_replay_complete'])
        for backend in ('cpu','intel'):
            self.assertEqual(len(report['covered_pipeline_keys'][backend]),10)
            self.assertEqual(len(report['compiled_stage_variant_keys'][backend]),12)
            self.assertEqual(len(report['missing_pipeline_keys'][backend]),1)
            missing=report['missing_pipeline_keys'][backend][0]
            self.assertTrue(all(not o['draws'] for o in self.registry['pipelines'][missing]['observations']))
            self.assertEqual(report['native_reference_disagreements'][backend],['float-strict-sign','half-strict-sign'])
        self.assertEqual(report['n3_acceptance'],'incomplete')

    def test_unreplayed_scene_reusing_pipeline_keeps_gate_open(self):
        registry=copy.deepcopy(self.registry)
        registry['pipelines']={k:v for k,v in registry['pipelines'].items()
                               if any(o['draws'] for o in v['observations'])}
        observation=next(o for p in registry['pipelines'].values() for o in p['observations'] if o['draws'])
        observation['draws'].append({'id':999999,'scene':'omitted-color-transition'})
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'registry.json';path.write_text(json.dumps(registry))
            root=self.root
            report=join['evaluate'](root/'joined-replay-index.json',path,
                                    root/'matrix-uint-texture/matrix.json',root/'cpu-uint-texture/results.json',
                                    root/'intel-uint-texture/results.json',root/'intel-joined-build.json')
        self.assertEqual(report['replay_gaps'],[])
        for backend in ('cpu','intel'):
            self.assertEqual(report['missing_pipeline_keys'][backend],[])
            missing=report['missing_observed_draws'][backend]
            self.assertTrue(any(d['scene']=='omitted-color-transition' and d['draw_id']==999999 for d in missing))
        self.assertFalse(report['observed_pipeline_replay_complete'])

    def test_canonical_join_retains_only_perspective_pixel_gap(self):
        root=self.root
        report=join['evaluate'](root/'checkpoint-arithmetic-index.json',
                                root/'pipeline-registry-checkpoint-20261109/registry.json',
                                root/'matrix-defined-ir/matrix.json',root/'cpu-quad-arithmetic-v1/results.json',
                                root/'intel-quad-arithmetic-v1/results.json',root/'quad-intel-arithmetic-v1/build.json')
        self.assertEqual(len(report['replays']),24)
        self.assertEqual([(r['scene'],r['backend'],r['reason']) for r in report['replay_gaps']],
                         [('perspective','cpu','defined pass pixels differ'),
                          ('perspective','intel','defined pass pixels differ')])
        self.assertEqual(report['required_observed_draw_count'],39)
        for backend in ('cpu','intel'):
            self.assertEqual(report['observed_draw_counts'][backend],37)
            self.assertEqual(len(report['covered_pipeline_keys'][backend]),10)
            self.assertEqual(len(report['missing_observed_draws'][backend]),2)
            self.assertEqual({d['scene'] for d in report['missing_observed_draws'][backend]},{'perspective'})
        self.assertFalse(report['observed_pipeline_replay_complete'])

    def test_unknown_pipeline_and_missing_execution_refused(self):
        registry=copy.deepcopy(self.registry);del registry['pipelines'][self.manifest['cases'][0]['pipeline_key']]
        with self.assertRaisesRegex(ValueError,'pipeline key'):
            join['verify_replay'](self.bundle,self.output,registry,self.executable)
        report=copy.deepcopy(self.report);report['runs'].pop()
        with self.assertRaisesRegex(ValueError,'missing draw'):
            join['verify_pass'](self.bundle,self.output,self.manifest,report,self.registry,self.executable)
        with self.assertRaisesRegex(ValueError,'provenance'):
            join['verify_replay'](self.bundle,self.output,self.registry,'0'*64)

    def test_stage_constant_changes_refused(self):
        case=copy.deepcopy(self.manifest['cases'][0]);case['vertex_constants']['0']=123
        with self.assertRaisesRegex(ValueError,'stage differs'):
            portable['validate_pipeline_case'](self.bundle,self.manifest,case)

    def test_pixel_bytes_checked_even_when_report_says_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            output=Path(tmp)/'output';shutil.copytree(self.output,output)
            report=copy.deepcopy(self.report);run=report['runs'][-1]
            target=output/(run['id']+'.bgra');data=bytearray(target.read_bytes());data[0]^=1;target.write_bytes(data)
            with self.assertRaisesRegex(ValueError,'integrity'):
                join['verify_pass'](self.bundle,output,self.manifest,report,self.registry,self.executable)
            run['output_sha256']=join['sha'](target)
            with self.assertRaisesRegex(ValueError,'pixels differ'):
                join['verify_pass'](self.bundle,output,self.manifest,report,self.registry,self.executable)


if __name__=='__main__':unittest.main()
