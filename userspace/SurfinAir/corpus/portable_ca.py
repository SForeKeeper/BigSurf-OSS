#!/usr/bin/env python3
"""Export verified solid-scene draw snapshots and execute portable replay as a pixel-state sequence."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
native = runpy.run_path(str(HERE/'replay_ca.py'))
export_stages = runpy.run_path(str(HERE/'evaluate_ca.py'))['export_stages']
registry = runpy.run_path(str(HERE/'pipeline_registry.py'))


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def pixel_error_metrics(actual, expected, allocation=None, render_area=None):
    """Describe BGRA8 errors without changing the exact comparison verdict."""
    if len(actual)!=len(expected) or len(expected)%4:
        return dict(extent_match=False,channels=None)
    width,height=allocation or (len(expected)//4,1)
    rw,rh=render_area or (width,height)
    if width*height*4!=len(expected) or not (0<=rw<=width and 0<=rh<=height):
        raise ValueError('pixel metric geometry')
    channels={name:dict(different_bytes=0,maximum_absolute_error=0,signed_error_histogram={}) for name in 'BGRA'}
    for y in range(rh):
        for x in range(rw):
            offset=(y*width+x)*4
            for c,name in enumerate('BGRA'):
                delta=actual[offset+c]-expected[offset+c]
                if not delta:continue
                record=channels[name];record['different_bytes']+=1
                record['maximum_absolute_error']=max(record['maximum_absolute_error'],abs(delta))
                histogram=record['signed_error_histogram'];key=str(delta);histogram[key]=histogram.get(key,0)+1
    return dict(extent_match=True,compared_pixels=rw*rh,channels=channels)


def export(capture, corpus, matrix_path, output, scene="solid", encoder=None, produced=None):
    if scene != 'solid' and encoder is None:
        return export_graph(capture, corpus, matrix_path, output, scene)
    produced = produced or set()
    native['inputs'](capture, corpus, scene)
    state = json.loads((capture/'capture/capture.json').read_text())
    validator=runpy.run_path(str(HERE/'capture_ca.py'))
    validator['validate_resources'](state);validator['validate_snapshots'](state,capture/'capture')
    matrix = json.loads(matrix_path.read_text())
    if matrix['corpus_files_sha256'] != sha(corpus/'files.json'):
        raise ValueError('matrix/corpus mismatch')
    stages, gaps = export_stages(state, matrix)
    stages = {(s['pipeline'], s['stage']): s for s in stages}
    scene_draws=[d for d in state['draws'] if d['scene']==scene]
    draws=[d for d in scene_draws if encoder is None or d['encoder_id']==encoder]
    if not draws:raise ValueError('selected encoder missing')
    if encoder is not None and any(d['encoder_id']!=encoder for d in draws):raise ValueError('encoder selection')
    primary=next(a for a in draws[0]['attachments'] if a['index']==0)
    width,height=primary['texture']['width'],primary['texture']['height']
    if any(d['attachments']!=draws[0]['attachments'] for d in draws):raise ValueError('portable exporter currently requires one encoder')
    output.mkdir(parents=True, exist_ok=False)
    cases = [];pipeline_contracts = {}
    for draw in draws:
        identity=draw['id'];pipeline_id=draw['pipeline_id'];pipeline=state['pipelines'][pipeline_id]
        if pipeline['samples']!=1 or pipeline['alpha_to_coverage'] or pipeline['depth_format'] or pipeline['stencil_format']:
            raise ValueError('unsupported captured sample/depth state')
        for a in pipeline['attachments']:
            if a['index']==0:
                if a['format']!=80 or a['write_mask']!=15: raise ValueError('unsupported primary attachment')
            elif a['write_mask'] and ((a['index'],a['format']) not in ((1,115),(2,55)) or a['blend']):
                raise ValueError('unsupported auxiliary attachment')
        if draw.get('cull',0)!=0 or 'viewport' not in draw or 'scissor' not in draw:
            raise ValueError('unsupported captured raster state')
        if any(draw.get(k) for k in ('depth_stencil','depth_clip','depth_bias','stencil_reference')):raise ValueError('captured depth state unsupported')
        args=draw['arguments']
        if args['primitive']!=3 or args.get('base_vertex',0) or args.get('vertex_start',0) or args['base_instance'] or args['instances']!=1:
            raise ValueError('unsupported captured draw arguments')
        case=dict(id=f'ca-{scene}-{identity}',kind='render',format='bgra8unorm',width=width,height=height,samples=1,
                  blend=False,cull='none',topology='triangle',vertex_count=args['count'],buffers=[],vertex_attributes=[])
        contract=registry['canonical_pipeline'](pipeline,{name:stages[(pipeline_id,name)] for name in ('vertex','fragment')})
        pipeline_key=registry['key'](contract);pipeline_contracts[pipeline_key]=contract
        case.update(pipeline_key=pipeline_key,captured_pipeline_id=pipeline_id,captured_draw_id=identity)
        case['viewport']=draw['viewport'];case['scissor']=draw['scissor']
        auxiliary=next((a for a in pipeline['attachments'] if a['index']==1 and a['format']==115),None)
        # Keep attachment one present when the encoder writes it in any draw.
        needs_aux=any(any(a['index']==1 and a['write_mask'] for a in state['pipelines'][d['pipeline_id']]['attachments']) for d in draws)
        if needs_aux:
            if auxiliary is None:raise ValueError('auxiliary pipeline descriptor missing')
            mask=auxiliary['write_mask'];mask=sum(1<<i for i in range(4) if mask&(8>>i))
            case['auxiliary_target']=dict(index=1,format='rgba16float',write_mask=mask)
        needs_scalar=any(any(a['index']==2 and a['write_mask'] for a in state['pipelines'][d['pipeline_id']]['attachments']) for d in draws)
        if needs_scalar:
            scalar=next((a for a in pipeline['attachments'] if a['index']==2 and a['format']==55),None)
            if scalar is None or not needs_aux:raise ValueError('scalar pipeline descriptor missing')
            case['scalar_target']=dict(index=2,format='r32float',write_mask=int(bool(scalar['write_mask']&8)))
        case['textures']=[];case['samplers']=[]
        if any(not b.get('unbound') for b in draw['textures'][0].values()):raise ValueError('vertex texture replay unsupported')
        for slot,t in draw['textures'][1].items():
            if t.get('unbound'):continue
            if t['samples']!=1 or t['mips']<1 or (t['mips']>1 and t['type']!=2) or t['depth']!=1 or t['type'] not in (2,7) or t['format'] not in (80,115):
                raise ValueError('captured texture shape/format unsupported')
            binding=dict(slot=int(slot),width=t['width'],height=t['height'],format={80:'bgra8unorm',115:'rgba16float'}[t['format']],type={2:'2d',7:'3d'}[t['type']],resource_id=t['resource_id'])
            if t['mips']>1:binding['levels']=t['mips']
            primary_attachment=next(a for a in draw['attachments'] if a['index']==0)['texture']
            if t['resource_id'] in {a['texture']['resource_id'] for a in draw['attachments']}:
                # Core Animation reads its own colour attachment (attachment_0) where framebuffer fetch is off: the input is the
                # target as the earlier draws left it, which is this case's initial target.
                if t['resource_id']!=primary_attachment['resource_id'] or t['mips']!=1 or t['format']!=80 or (t['width'],t['height'])!=(primary_attachment['width'],primary_attachment['height']):
                    raise ValueError('self-sampled attachment contract unsupported')
                binding['attachment_input']=True
            elif t['resource_id'] in produced:binding['producer_resource']=t['resource_id']
            else:
                snap=next(r for r in state['texture_snapshots'] if r['encoder']==draw['encoder_id'] and r['resource_id']==t['resource_id'])
                if not snap['input_equivalent']:raise ValueError('sampled texture input version unproven')
                parts=[next(p for p in snap['levels'] if p['slice']==0 and p['level']==level) for level in range(t['mips'])]
                for part in parts:shutil.copyfile(capture/'capture'/part['file'],output/part['file'])
                binding['input']=parts[0]['file']
                if t['mips']>1:binding['mip_inputs']=[part['file'] for part in parts[1:]]
            case['textures'].append(binding)
        if any(not b.get('unbound') for b in draw['samplers'][0].values()):raise ValueError('vertex sampler replay unsupported')
        # A bound sampler slot the fragment function does not reference (it may use constexpr samplers) is not replayed.
        referenced={b['index'] for b in pipeline['bindings'][1] if b['type']==3 and b['used']} if pipeline.get('binding_reflection_observed') else None
        for slot,b in draw['samplers'][1].items():
            if b.get('unbound') or (referenced is not None and int(slot) not in referenced):continue
            if not b['normalized'] or b['min_filter']!=b['mag_filter'] or b['min_filter'] not in (0,1) or b['mip_filter'] or b['compare'] or b['anisotropy']!=1 or any(b[k] for k in ('s_address','t_address','r_address')) or b['lod_min']!=0 or 'bound_lod_min' in b or 'bound_lod_max' in b:
                raise ValueError('captured sampler contract unsupported')
            case['samplers'].append(dict(slot=int(slot),filter={0:'nearest',1:'linear'}[b['min_filter']],address='clamp-to-edge',normalized_coordinates=True))
        attachment=next(a for a in pipeline['attachments'] if a['index']==0)
        case['blend']=attachment['blend']
        if case['blend']:
            factors={0:'zero',1:'one',2:'src_color',3:'one_minus_src_color',4:'src_alpha',5:'one_minus_src_alpha',6:'dst_color',7:'one_minus_dst_color',8:'dst_alpha',9:'one_minus_dst_alpha'}
            operations={0:'add',1:'subtract',2:'reverse_subtract',3:'min',4:'max'}
            case['blend_state']={k:factors[attachment[k]] for k in ('src_rgb','dst_rgb','src_alpha','dst_alpha')}
            case['blend_state'].update({k:operations[attachment[k]] for k in ('rgb_op','alpha_op')})
        layouts={v['index']:v for v in pipeline['layouts']}
        formats={31:'float4',29:'float2',27:'half4',9:'uchar4normalized'}   # 9: MTLVertexFormatUChar4Normalized (CA's colour on the Surface)
        for a in pipeline['attributes']:
            layout=layouts[a['buffer']]
            if layout['step_function']!=1 or layout['step_rate']!=1 or a['format'] not in formats:
                raise ValueError('unsupported captured vertex layout')
            case['vertex_attributes'].append(dict(index=a['index'],buffer=a['buffer'],offset=a['offset'],stride=layout['stride'],format=formats[a['format']]))
        for i,stage in enumerate(('vertex','fragment')):
            record=stages.get((pipeline_id,stage))
            if record is None: raise ValueError(f'missing captured specialization: {gaps}')
            source=corpus/record['file']
            if sha(source)!=record['air_sha256']: raise ValueError('AIR integrity')
            name=f'pipeline-{pipeline_id}-{stage}.air';shutil.copyfile(source,output/name)
            case[stage]=record['entry'];case[stage+'_air']=name;case[stage+'_constants']=record['constants'];case[stage+'_buffers']=[]
            for slot,binding in draw['buffers'][i].items():
                if binding.get('unbound'):continue
                if 'file' not in binding:raise ValueError('missing CPU-visible buffer snapshot')
                name=binding['file'];shutil.copyfile(capture/'capture'/name,output/name)
                case[stage+'_buffers'].append(dict(slot=int(slot),input=name,offset=0))
        if args.get('indexed'):
            binding=draw['index_buffer'];name=binding['file'];shutil.copyfile(capture/'capture'/name,output/name)
            case['index_buffer']=dict(input=name,size={0:2,1:4}[args['index_type']])
        cases.append(case)
    if encoder is None:
        expected=scene+'.bgra';initial=bytes([0,255,0,0])*(width*height);area=[width,height]
    else:
        snapshot=next(r for r in state['texture_snapshots'] if r['encoder']==encoder and r['resource_id']==primary['texture']['resource_id'])
        part=next(p for p in snapshot['levels'] if p['slice']==primary['slice'] and p['level']==primary['level'])
        expected=part['file'];area=draws[0]['render_target_size']
        if primary['load']==2:
            c=primary['clear'];initial=bytes(round(c[i]*255) for i in (2,1,0,3))*(width*height)
        elif primary['load']==1:initial=bytes([0,255,0,0])*(width*height)
        else:raise ValueError('primary load contract unsupported')
    shutil.copyfile(capture/'capture'/expected,output/'expected.bgra')
    (output/'initial.bgra').write_bytes(initial)
    manifest=dict(schema=2,scope=f'{scene}: selected encoder replay' if encoder is not None else 'captured scene replay',cases=cases,
                  scene=scene,encoder=encoder,pipeline_contracts=pipeline_contracts,excluded_draws=[d['id'] for d in scene_draws if d not in draws],render_area=area,allocation=[width,height],
                  capture_report_sha256=sha(capture/'report.json'),matrix_sha256=sha(matrix_path),expected='expected.bgra',
                  primary_resource=primary['texture']['resource_id'],primary_load=primary['load'],
                  limitations=['CPU-visible captured buffers only','auxiliary dont-care bytes initialized to zero','full N3 incomplete'])
    (output/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    (output/'files.json').write_text(json.dumps({p.name:sha(p) for p in output.iterdir() if p.is_file()},indent=2)+'\n')


def validate_pipeline_case(bundle, manifest, case):
    contracts=manifest.get('pipeline_contracts')
    if contracts is None:
        return  # Legacy replay stays usable but has no joined pipeline evidence.
    identity=case.get('pipeline_key');contract=contracts.get(identity)
    if contract is None or registry['key'](contract)!=identity:
        raise ValueError('replay pipeline key integrity')
    for name in ('vertex','fragment'):
        stage=contract['stages'][name]
        if case[name]!=stage['entry'] or case.get(name+'_constants',{})!=stage['constants'] or sha(bundle/case[name+'_air'])!=stage['air_sha256']:
            raise ValueError('replay pipeline stage differs from captured contract')


def execute(bundle, executable, output, resources=None, sampling_profile="hardware", blend_profile="hardware", interpolation_profile="hardware", quad_profile=None):
    for name,digest in json.loads((bundle/'files.json').read_text()).items():
        if Path(name).is_absolute() or '..' in Path(name).parts or sha(bundle/name)!=digest:raise ValueError('bundle integrity')
    manifest=json.loads((bundle/'manifest.json').read_text())
    if manifest.get('scope')=='captured encoder graph':return execute_graph(bundle,executable,output,manifest,sampling_profile,blend_profile,interpolation_profile,quad_profile)
    resources=resources or {}
    output.mkdir(parents=True,exist_ok=False)
    initial=resources.get(manifest.get('primary_resource'),bundle/'initial.bgra') if manifest.get('primary_load')==1 else bundle/'initial.bgra'
    runs=[];auxiliary=None;scalar=None
    for case in manifest['cases']:
        validate_pipeline_case(bundle,manifest,case)
        case=json.loads(json.dumps(case));case['initial_target']=os.path.relpath(initial,bundle)
        case['sampling_profile']=sampling_profile;case['blend_profile']=blend_profile;case['interpolation_profile']=interpolation_profile
        if quad_profile:case['quad_profile']=quad_profile
        texture_inputs=[]
        for t in case.get('textures',[]):
            if t.get('attachment_input'):
                if (case['width'],case['height'])!=tuple(manifest['allocation']):raise ValueError('self-sampled attachment extent')
                t['input']=os.path.relpath(initial,bundle)
            elif 'producer_resource' in t:
                if t['producer_resource'] not in resources:raise ValueError('missing generated texture resource')
                # A kernel-written mip chain is a list of level files, level 0 first.
                levels=resources[t['producer_resource']];levels=levels if isinstance(levels,list) else [levels]
                if len(levels)!=t.get('levels',1):raise ValueError('generated texture level count')
                t['input']=os.path.relpath(levels[0],bundle)
                if len(levels)>1:t['mip_inputs']=[os.path.relpath(level,bundle) for level in levels[1:]]
            texture_inputs.append(dict(resource=t['resource_id'],sha256=sha(bundle/t['input']),generated='producer_resource' in t or bool(t.get('attachment_input'))))
        if auxiliary is not None and 'auxiliary_target' in case:case['auxiliary_target']['input']=os.path.relpath(auxiliary,bundle)
        if scalar is not None and 'scalar_target' in case:case['scalar_target']['input']=os.path.relpath(scalar,bundle)
        spec=output/(case['id']+'.json');spec.write_text(json.dumps(case,indent=2)+'\n')
        target=output/(case['id']+'.bgra');argv=[str(executable),str(bundle),str(spec),str(target)]
        try:run=subprocess.run(argv,capture_output=True,timeout=120,env=dict(os.environ,AIR2IR3_NIR_VALIDATE='1'))
        except subprocess.TimeoutExpired as error:run=subprocess.CompletedProcess(argv,124,error.stdout or b'',(error.stderr or b'')+b'\nportable replay timeout\n')
        (output/(case['id']+'.stdout')).write_bytes(run.stdout);(output/(case['id']+'.stderr')).write_bytes(run.stderr)
        runs.append(dict(id=case['id'],pipeline_key=case.get('pipeline_key'),case_sha256=sha(spec),argv=argv,exit=run.returncode,input_sha256=sha(initial),output_sha256=sha(target) if target.exists() else None,texture_inputs=texture_inputs,auxiliary_input_sha256=sha(auxiliary) if auxiliary else None,scalar_input_sha256=sha(scalar) if scalar else None))
        if run.returncode:break
        if 'auxiliary_target' in case:
            data=target.read_bytes();extent=case['width']*case['height']
            if len(data)!=extent*(16 if 'scalar_target' in case else 12):raise ValueError('auxiliary replay output extent')
            auxiliary=output/(case['id']+'.rgba16');auxiliary.write_bytes(data[extent*4:extent*12]);target.write_bytes(data[:extent*4])
            if 'scalar_target' in case:
                scalar=output/(case['id']+'.r32');scalar.write_bytes(data[extent*12:]);runs[-1]['scalar_output_sha256']=sha(scalar)
            runs[-1]['packed_output_sha256']=runs[-1]['output_sha256'];runs[-1]['output_sha256']=sha(target);runs[-1]['auxiliary_output_sha256']=sha(auxiliary)
        initial=target
    expected=(bundle/manifest['expected']).read_bytes();actual=initial.read_bytes()
    different=sum(a!=b for a,b in zip(actual,expected)) if len(actual)==len(expected) else None
    defined=different
    if 'render_area' in manifest and len(actual)==len(expected):
        width,height=manifest['render_area'];stride=manifest['allocation'][0]*4
        defined=sum(actual[y*stride+x]!=expected[y*stride+x] for y in range(height) for x in range(width*4))
    passed=len(runs)==len(manifest['cases']) and all(r['exit']==0 for r in runs) and defined==0
    report=dict(schema=1,pass_=passed,runs=runs,sampling_profile=sampling_profile,blend_profile=blend_profile,interpolation_profile=interpolation_profile,executable_sha256=sha(executable),bundle_sha256=sha(bundle/'files.json'),
                n3_acceptance='incomplete',different_bytes=different,different_defined_bytes=defined,excluded_draws=manifest.get('excluded_draws',[]))
    report['defined_pixel_errors']=pixel_error_metrics(actual,expected,manifest.get('allocation'),manifest.get('render_area'))
    report['pass']=report.pop('pass_')
    (output/'results.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps({'pass':passed,'draws':len(runs),'different_bytes':report['different_bytes']}))
    return passed


def export_graph(capture,corpus,matrix,output,scene):
    native['inputs'](capture,corpus,scene)
    state=json.loads((capture/'capture/capture.json').read_text())
    draws=[d for d in state['draws'] if d['scene']==scene]
    encoders=list(dict.fromkeys(d['encoder_id'] for d in draws))
    output.mkdir(parents=True,exist_ok=False);produced=set();passes=[];seeds=[]
    frames=[f['scene'] for f in state['frames']]
    for encoder in encoders:
        name=f'encoder-{encoder}';export(capture,corpus,matrix,output/name,scene,encoder,produced)
        manifest=json.loads((output/name/'manifest.json').read_text())
        # A loaded renderer target this scene has not written holds the previous scene's
        # frame: the collector renders scenes in order into one target and reads it back.
        if manifest['primary_load']==1 and manifest['primary_resource'] not in produced and frames.index(scene)>0 and manifest['allocation']==[256,128]:
            previous=frames[frames.index(scene)-1];seed=f'previous-frame-{previous}.bgra'
            shutil.copyfile(capture/'capture'/(previous+'.bgra'),output/seed)
            seeds.append(dict(resource=manifest['primary_resource'],input=seed,origin='previous scene readback'))
        produced.add(manifest['primary_resource']);passes.append(name)
    shutil.copyfile(capture/'capture'/(scene+'.bgra'),output/'expected.bgra')
    manifest=dict(schema=3,scope='captured encoder graph',scene=scene,passes=passes,seeds=seeds,draw_ids=[d['id'] for d in draws],expected='expected.bgra',n3_acceptance='incomplete')
    (output/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    files={str(p.relative_to(output)):sha(p) for p in output.rglob('*') if p.is_file()}
    (output/'files.json').write_text(json.dumps(files,indent=2)+'\n')


def execute_graph(bundle,executable,output,manifest,sampling_profile,blend_profile,interpolation_profile,quad_profile=None):
    output.mkdir(parents=True,exist_ok=False);resources={s['resource']:bundle/s['input'] for s in manifest.get('seeds',[])};passes=[];final=None
    for name in manifest['passes']:
        case=json.loads((bundle/name/'manifest.json').read_text());passed=execute(bundle/name,executable,output/name,resources,sampling_profile,blend_profile,interpolation_profile,quad_profile)
        report=json.loads((output/name/'results.json').read_text());passes.append(dict(encoder=case['encoder'],pass_=passed,report=report))
        if not all(r['exit']==0 for r in report['runs']) or len(report['runs'])!=len(case['cases']):break
        final=output/name/(case['cases'][-1]['id']+'.bgra');resources[case['primary_resource']]=final
    expected=(bundle/manifest['expected']).read_bytes();actual=final.read_bytes() if final else b''
    different=sum(a!=b for a,b in zip(actual,expected)) if len(actual)==len(expected) else None
    passed=len(passes)==len(manifest['passes']) and all(p['pass_'] for p in passes) and different==0
    report=dict(schema=2,quad_profile=quad_profile,sampling_profile=sampling_profile,blend_profile=blend_profile,interpolation_profile=interpolation_profile,passes=passes,draw_ids=manifest['draw_ids'],different_bytes=different,n3_acceptance='incomplete',executable_sha256=sha(executable),bundle_sha256=sha(bundle/'files.json'))
    report['pixel_errors']=pixel_error_metrics(actual,expected)
    report['pass']=passed;(output/'results.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(passed=passed,encoders=len(passes),different_bytes=different)));return passed


def main():
    parser=argparse.ArgumentParser(description=__doc__);subs=parser.add_subparsers(dest='action',required=True)
    make=subs.add_parser('export')
    for key in ('capture','corpus','matrix','output'):make.add_argument('--'+key,type=Path,required=True)
    make.add_argument('--scene',default='solid');make.add_argument('--encoder',type=int)
    run=subs.add_parser('run')
    for key in ('bundle','executable','output'):run.add_argument('--'+key,type=Path,required=True)
    run.add_argument('--sampling-profile',choices=('hardware','apple-g13-2d-unorm4','apple-g13-linear','intel-gen-linear'),default='hardware')
    run.add_argument('--blend-profile',choices=('hardware','apple-g13-half-source-over'),default='hardware')
    run.add_argument('--interpolation-profile',choices=('hardware','apple-g13'),default='hardware')
    run.add_argument('--quad-profile',choices=('apple-g13-experimental',),help='opt-in Apple cross-primitive quad grouping')
    args=parser.parse_args()
    if args.action=='export':export(args.capture.resolve(),args.corpus.resolve(),args.matrix.resolve(),args.output.resolve(),args.scene,args.encoder)
    else:raise SystemExit(0 if execute(args.bundle.resolve(),args.executable.resolve(),args.output.resolve(),sampling_profile=args.sampling_profile,blend_profile=args.blend_profile,interpolation_profile=args.interpolation_profile,quad_profile=args.quad_profile) else 1)

if __name__=='__main__':main()
