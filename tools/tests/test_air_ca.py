"""Captured specialization decoding and missing-evidence checks."""
import importlib.util
import hashlib
import json
import os
import copy
from pathlib import Path
import struct
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('evaluate_ca', Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus/evaluate_ca.py')
ca = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ca)

spec_capture = importlib.util.spec_from_file_location('capture_ca', Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus/capture_ca.py')
collector = importlib.util.module_from_spec(spec_capture)
spec_capture.loader.exec_module(collector)

spec_replay = importlib.util.spec_from_file_location('replay_ca', Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus/replay_ca.py')
replay = importlib.util.module_from_spec(spec_replay)
spec_replay.loader.exec_module(replay)

class CaptureTests(unittest.TestCase):
    def record(self, kind, fmt, *values):
        return {'type': kind, 'byte_order': 'little', 'bytes_hex': struct.pack('<'+fmt, *values).hex()}

    def test_typed_scalars_and_vectors(self):
        self.assertEqual(ca.decode_constant(self.record(53, '?', True), 'bool'), 1)
        self.assertEqual(ca.decode_constant(self.record(33, 'I', 4294967295), 'uint'), 4294967295)
        self.assertEqual(ca.decode_constant(self.record(17, 'ee', 0.5, -2), 'half2'), [0.5, -2])

    def test_rejects_type_size_endian_and_nonfinite(self):
        records = [self.record(29, 'i', 1), self.record(33, 'H', 1),
                   dict(self.record(33, 'I', 1), byte_order='big')]
        for record in records:
            with self.subTest(record=record), self.assertRaises(ValueError):
                ca.decode_constant(record, 'uint')
        with self.assertRaises(ValueError):
            ca.decode_constant(self.record(3, 'f', float('nan')), 'float')

    def test_missing_creation_and_conflicting_assignments_are_gaps(self):
        function = {'stage': 'fragment', 'name': 'f', 'file': 'f.air', 'sha256': 'hash',
                    'function_constants': [{'name': 'enabled', 'index': 4, 'type': 'bool'}]}
        record = {'source_name': 'f', 'specialization_observed': False, 'captured_constants': {}}
        capture = {'pipelines': [{'vertex': None, 'fragment': record}]}
        stages, gaps = ca.export_stages(capture, {'functions': [function]})
        self.assertEqual(len(gaps), 1); self.assertFalse(stages)
        record['specialization_observed'] = True
        stages, gaps = ca.export_stages(capture, {'functions': [function]})
        self.assertFalse(gaps); self.assertEqual(stages[0]['unset_indices'], ['4'])
        record['captured_constants'] = {'name:enabled': self.record(53, '?', True), 'index:4': self.record(53, '?', False)}
        stages, gaps = ca.export_stages(capture, {'functions': [function]})
        self.assertFalse(stages); self.assertIn('conflicting', gaps[0]['reason'])

    def test_draw_snapshots_require_links_extents_and_explicit_gaps(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);(root/'buffer.bin').write_bytes(bytes(16))
            binding={'file':'buffer.bin','bytes':16}
            draw={'id':0,'pipeline_id':0,'replay_complete':False,'buffers':[{'1':binding},{}]}
            capture={'pipelines':[{'id':0}],'draws':[draw]}
            self.assertEqual(collector.validate_draws(capture,root)['buffer_snapshots'],1)
            binding['bytes']=15
            with self.assertRaisesRegex(ValueError,'extent'): collector.validate_draws(capture,root)
            binding['bytes']=16;draw['pipeline_id']=9
            with self.assertRaisesRegex(ValueError,'link'): collector.validate_draws(capture,root)
            draw['pipeline_id']=0;draw['buffers'][0]['1']={}
            with self.assertRaisesRegex(ValueError,'gap'): collector.validate_draws(capture,root)
            draw['buffers'][0]['1']={'capture_gap':'private buffer'}
            self.assertEqual(collector.validate_draws(capture,root)['buffer_snapshots'],0)
            draw['replay_complete']=True
            with self.assertRaisesRegex(ValueError,'completion'): collector.validate_draws(capture,root)

    def test_resource_links_and_incomplete_descriptors(self):
        state={'textures':[{'id':0},{'id':1,'parent_id':0}], 'draws':[
            {'id':0,'textures':[{},{}],'samplers':[{},{}],'attachments':[{'texture':{'resource_id':0}}]},
            {'id':1,'textures':[{}, {'3':{'resource_id':1}}],'samplers':[{},{}],'attachments':[]}]}
        result=collector.validate_resources(state)
        self.assertEqual(result['observed_prior_color_writers'],[{'draw':1,'texture':1,'slot':'3','prior_color_writer':0}])
        self.assertFalse(result['texture_contents_complete'])
        state['textures'][0]['parent_id']=1
        with self.assertRaisesRegex(ValueError,'cycle'): collector.validate_resources(state)
        state['textures'][0].pop('parent_id')
        state['draws'][1]['textures'][1]['3']['resource_id']=2
        with self.assertRaisesRegex(ValueError,'identity'): collector.validate_resources(state)
        state['draws'][1]['textures'][1]['3']['resource_id']=1
        state['draws'][1]['samplers'][1]['0']={'min_filter':1}
        with self.assertRaisesRegex(ValueError,'sampler descriptor'): collector.validate_resources(state)

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_RESOURCE_CAPTURE'),'set resource capture evidence')
    def test_native_resource_probe_and_unchanged_frames(self):
        root=Path(os.environ['BIGSURF_CA_RESOURCE_CAPTURE'])
        state=json.loads((root/'capture/capture.json').read_text());report=json.loads((root/'report.json').read_text())
        self.assertTrue(report['capture_pass']);self.assertTrue(state['resource_hook_probe']['pass'])
        self.assertEqual(collector.validate_resources(state),report['resources'])
        self.assertEqual(report['resources']['texture_identities'],13)
        self.assertEqual(report['resources']['sampler_bindings'],10)
        self.assertEqual(len(report['resources']['observed_prior_color_writers']),4)
        self.assertEqual(report['resources']['no_observed_prior_color_writer'],[7,8,9,10,11,12])
        for name,digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/'capture'/name).read_bytes()).hexdigest(),digest)
        baseline=Path(os.environ['BIGSURF_CA_BASELINE'])/'capture'
        for scene in ('solid','rounded-shadow','gradient-text'):
            self.assertEqual((root/'capture'/(scene+'.bgra')).read_bytes(),(baseline/(scene+'.bgra')).read_bytes())

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_BUFFER_CAPTURE'),'set backing buffer capture evidence')
    def test_buffer_identity_geometry_and_unresolved_aliases(self):
        root=Path(os.environ['BIGSURF_CA_BUFFER_CAPTURE'])/'capture'
        state=json.loads((root/'capture.json').read_text())
        self.assertEqual(collector.validate_buffer_identities(state),dict(buffer_identities=6,buffer_backed_textures=2,identified_buffer_bindings=104))
        textures=[t for t in state['textures'] if 'buffer_id' in t]
        self.assertEqual({t['id'] for t in textures},{11,12})
        self.assertEqual(len({t['buffer_id'] for t in textures}),2)
        for texture in textures:
            self.assertIn('buffer_backing_gap',texture)
            self.assertFalse(state['buffers'][texture['buffer_id']]['heap_backed'])
        for mode in ('unknown','short','pitch','binding','missing','duplicate'):
            with self.subTest(mode=mode):
                changed=copy.deepcopy(state);texture=changed['textures'][12]
                binding=next(b for d in changed['draws'] for stage in d['buffers'] for b in stage.values() if 'buffer_id' in b)
                if mode=='unknown':texture['buffer_id']=999
                elif mode=='short':changed['buffers'][texture['buffer_id']]['length']=texture['buffer_offset']+1
                elif mode=='pitch':texture['buffer_bytes_per_row']=1
                elif mode=='binding':binding['original_offset']+=1
                elif mode=='missing':del binding['buffer_id']
                else:changed['buffers'].append(changed['buffers'][0])
                with self.assertRaises(ValueError):collector.validate_buffer_identities(changed)

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_ALIAS_CAPTURE'),'set alias-access capture evidence')
    def test_alias_access_proof_rejects_writes_and_unknown_scope(self):
        root=Path(os.environ['BIGSURF_CA_ALIAS_CAPTURE'])/'capture';state=json.loads((root/'capture.json').read_text())
        self.assertEqual(collector.validate_snapshots(state,root)['read_only_input_records'],12)
        for identity in (11,12):
            self.assertTrue(next(r for r in state['texture_snapshots'] if r['resource_id']==identity)['input_equivalent'])
        for mode in ('buffer-write','texture-write','attachment','heap','unknown-buffer','missing-reflection'):
            with self.subTest(mode=mode):
                changed=copy.deepcopy(state);texture=changed['textures'][12]
                draw=next(d for d in changed['draws'] if any(t.get('resource_id')==12 for t in d['textures'][1].values()))
                pipeline=changed['pipelines'][draw['pipeline_id']]
                if mode=='buffer-write':
                    draw['buffers'][1]['30']={'buffer_id':texture['buffer_id'],'capture_gap':'test private alias'}
                    pipeline['bindings'][1].append(dict(type=0,index=30,array_length=1,used=True,access=2))
                elif mode=='texture-write':
                    alias=dict(texture,id=len(changed['textures']));changed['textures'].append(alias)
                    draw['textures'][1]['30']={'resource_id':alias['id']}
                    pipeline['bindings'][1].append(dict(type=2,index=30,array_length=1,used=True,access=2))
                elif mode=='attachment':draw['attachments'].append({'texture':{'resource_id':12}})
                elif mode=='heap':changed['buffers'][texture['buffer_id']]['heap_backed']=True
                elif mode=='unknown-buffer':draw['buffers'][1]['30']={'capture_gap':'unobserved binding'}
                else:pipeline['binding_reflection_observed']=False
                with self.assertRaisesRegex(ValueError,'proof|equivalence'):collector.validate_snapshots(changed,root)
                if mode=='buffer-write':
                    pipeline['bindings'][1][-1]['access']=0
                    self.assertEqual(collector.validate_snapshots(changed,root)['read_only_input_records'],12)

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_GPU_CAPTURE'),'set GPU snapshot capture evidence')
    def test_gpu_snapshot_evidence_and_false_completion_rejection(self):
        root=Path(os.environ['BIGSURF_CA_GPU_CAPTURE'])/'capture'
        state=json.loads((root/'capture.json').read_text())
        report=collector.validate_snapshots(state,root)
        self.assertEqual(report,{'records':29,'complete_planes':19,'read_only_input_records':10,
                                'explicit_snapshot_gaps':10,'final_attachment_matches':['solid','rounded-shadow','gradient-text']})
        for mode,message in [('missing','missing encoder'),('duplicate','collision'),('unsafe','equivalence'),('incomplete','completion'),('plane','subresource')]:
            with self.subTest(mode=mode):
                altered=copy.deepcopy(state);records=altered['texture_snapshots']
                if mode=='missing': records.pop()
                elif mode=='duplicate': records.append(records[0])
                elif mode=='unsafe': next(r for r in records if r.get('input_gap'))['input_equivalent']=True
                elif mode=='incomplete': next(r for r in records if r.get('levels'))['levels'][0]['complete']=False
                else: next(r for r in records if r.get('levels'))['levels'].pop()
                with self.assertRaisesRegex(ValueError,message):collector.validate_snapshots(altered,root)
        baseline=Path(os.environ['BIGSURF_CA_BASELINE'])/'capture'
        for scene in ('solid','rounded-shadow','gradient-text'):
            self.assertEqual((root/(scene+'.bgra')).read_bytes(),(baseline/(scene+'.bgra')).read_bytes())

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_REFLECTION_CAPTURE'),'set binding reflection evidence')
    def test_reflection_proves_shadow_reads_and_rejects_buffer_aliases(self):
        root=Path(os.environ['BIGSURF_CA_REFLECTION_CAPTURE'])/'capture'
        state=json.loads((root/'capture.json').read_text())
        self.assertTrue(all(p['binding_reflection_observed'] for p in state['pipelines']))
        self.assertEqual(collector.validate_snapshots(state,root)['read_only_input_records'],10)
        shadow=[r for r in state['texture_snapshots'] if r['sampled'] and r['resource_id']==7]
        self.assertEqual(len(shadow),2);self.assertTrue(all(r['input_equivalent'] and r['read_only_binding_proof'] for r in shadow))
        aliases=[r for r in state['texture_snapshots'] if r['sampled'] and r['resource_id'] in (11,12)]
        self.assertEqual(len(aliases),2);self.assertTrue(all(not r['input_equivalent'] for r in aliases))
        for mode in ('write','missing','buffer_alias'):
            with self.subTest(mode=mode):
                changed=copy.deepcopy(state)
                if mode=='buffer_alias':next(r for r in changed['texture_snapshots'] if r['resource_id']==11)['input_equivalent']=True
                else:
                    draw=changed['draws'][shadow[0]['draw_ids'][0]];pipeline=changed['pipelines'][draw['pipeline_id']]
                    if mode=='missing':pipeline['binding_reflection_observed']=False
                    else:next(b for b in pipeline['bindings'][1] if b['type']==2 and b['index']==3)['access']=2
                with self.assertRaisesRegex(ValueError,'proof|equivalence'):collector.validate_snapshots(changed,root)
        baseline=Path(os.environ['BIGSURF_CA_BASELINE'])/'capture'
        for scene in ('solid','rounded-shadow','gradient-text'):
            self.assertEqual((root/(scene+'.bgra')).read_bytes(),(baseline/(scene+'.bgra')).read_bytes())

    @unittest.skipUnless(os.environ.get('BIGSURF_CA_MULTIPASS_RUN'),'set multipass replay evidence')
    def test_shadow_multipass_pixels_and_render_area_boundary(self):
        run=Path(os.environ['BIGSURF_CA_MULTIPASS_RUN']);capture=Path(os.environ['BIGSURF_CA_MULTIPASS_CAPTURE'])
        state=json.loads((capture/'capture/capture.json').read_text());draws=[d for d in state['draws'] if d['scene']=='rounded-shadow']
        report=json.loads((run/'results.json').read_text())
        self.assertTrue(report['pass']);self.assertEqual(report['draws'],6)
        self.assertEqual(len(report['runs']),2)
        for result in report['runs']:
            target=run/f"initial-{result['initial']}.bgra"
            self.assertEqual(replay.compare_passes(capture,state,draws,target),result['passes'])
            self.assertEqual([p['render_area'] for p in result['passes']],[[298,218],[218,128],[256,128]])
            self.assertTrue(all(p['different_defined_bytes']==0 for p in result['passes']))
            self.assertEqual(target.read_bytes(),(capture/'capture/rounded-shadow.bgra').read_bytes())
        with tempfile.TemporaryDirectory() as tmp:
            target=Path(tmp)/'frame.bgra'
            for encoder in (3,4,5):
                Path(str(target)+f'.encoder-{encoder}.bgra').write_bytes((run/f'initial-1.bgra.encoder-{encoder}.bgra').read_bytes())
            path=Path(str(target)+'.encoder-3.bgra');original=path.read_bytes();changed=bytearray(original)
            changed[298*4]^=1;path.write_bytes(changed)
            result=replay.compare_passes(capture,state,draws,target)[0]
            self.assertTrue(result['pass']);self.assertEqual(result['different_outside_render_area'],1)
            changed=bytearray(original);changed[0]^=1;path.write_bytes(changed)
            result=replay.compare_passes(capture,state,draws,target)[0]
            self.assertFalse(result['pass']);self.assertEqual(result['different_defined_bytes'],1)

    def test_native_replay_rejects_tampered_inputs_and_ambiguous_library(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp);capture=root/'capture';corpus=root/'corpus'
            (capture/'capture').mkdir(parents=True);corpus.mkdir()
            state={'draws':[{'scene':'solid','pipeline_id':0}]*2,
                   'pipelines':[{'vertex':{'source_name':'v'},'fragment':{'source_name':'f'}}]}
            path=capture/'capture/capture.json';path.write_text(json.dumps(state))
            report={'capture_pass':True,'artifacts':{'capture.json':hashlib.sha256(path.read_bytes()).hexdigest()}}
            (capture/'report.json').write_text(json.dumps(report))
            library=corpus/'shader.metallib';library.write_bytes(b'original')
            (corpus/'files.json').write_text(json.dumps({'shader.metallib':hashlib.sha256(library.read_bytes()).hexdigest()}))
            inventory=[{'slices':[{'file':'shader.metallib','functions':[{'name':'v'},{'name':'f'}]}]}]
            (corpus/'inventory.json').write_text(json.dumps(inventory))
            self.assertEqual(replay.inputs(capture,corpus),library)
            library.write_bytes(b'tampered')
            with self.assertRaisesRegex(ValueError,'library integrity'): replay.inputs(capture,corpus)
            library.write_bytes(b'original')
            (corpus/'inventory.json').write_text(json.dumps(inventory*2))
            with self.assertRaisesRegex(ValueError,'ambiguous'): replay.inputs(capture,corpus)
            (corpus/'inventory.json').write_text(json.dumps(inventory));path.write_text('{}')
            with self.assertRaisesRegex(ValueError,'capture integrity'): replay.inputs(capture,corpus)

if __name__ == '__main__':
    unittest.main()
