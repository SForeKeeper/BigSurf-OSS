#!/usr/bin/env python3
"""Join observed pipeline identities to verified portable compilation/pixel evidence."""
import argparse
import json
from pathlib import Path
import runpy

_registry=runpy.run_path(str(Path(__file__).with_name('pipeline_registry.py')))
sha,key,checked_file=(_registry[n] for n in ('sha','key','checked_file'))


def read_json(path):
    return json.loads(path.read_text())


def observed_draws(registry):
    """Keep repeated uses of a pipeline distinct by capture, scene and draw."""
    result={}
    for pipeline,record in registry['pipelines'].items():
        for observation in record['observations']:
            for draw in observation['draws']:
                identity=dict(capture_report_sha256=observation['capture_report_sha256'],
                              scene=draw['scene'],draw_id=draw['id'],pipeline_key=pipeline)
                result[key(identity)]=identity
    return result


def observed_dispatches(registry):
    """Compute/tile dispatches are required observations; no replay adapter executes them yet."""
    result={}
    for pipeline,record in registry['pipelines'].items():
        for observation in record['observations']:
            for dispatch in observation.get('dispatches',[]):
                identity=dict(capture_report_sha256=observation['capture_report_sha256'],
                              scene=dispatch['scene'],dispatch_id=dispatch['id'],pipeline_key=pipeline)
                result[key(identity)]=identity
    return result


def verify_bundle(bundle, registry):
    """Validate captured identities before running a replay or crediting coverage."""
    files=read_json(bundle/'files.json')
    if 'manifest.json' not in files:raise ValueError('unhashed manifest')
    for name,digest in files.items():checked_file(bundle,name,digest)
    manifest=read_json(bundle/'manifest.json')
    if not manifest.get('scene'):
        raise ValueError('legacy bundle lacks scene identity; re-export from its capture before coverage evaluation')
    draws=[];pipelines=[];observations=[]
    if manifest.get('scope')=='captured encoder graph':
        if not manifest.get('passes'):raise ValueError('missing captured encoder passes')
        for name in manifest['passes']:
            if Path(name).is_absolute() or '..' in Path(name).parts:raise ValueError('encoder bundle path')
            child=verify_bundle(bundle/name,registry)
            if child['scene']!=manifest['scene']:raise ValueError('encoder scene identity differs')
            draws.extend(child['draw_ids']);pipelines.extend(child['pipeline_keys'])
            observations.extend(child['observed_draws'])
        if draws!=manifest.get('draw_ids'):raise ValueError('captured scene draw coverage differs')
    else:
        if not manifest.get('cases'):raise ValueError('missing captured draw cases')
        for case in manifest['cases']:
            required=('captured_draw_id','captured_pipeline_id','pipeline_key')
            missing=[field for field in required if field not in case]
            if missing:raise ValueError('legacy draw lacks '+', '.join(missing)+'; re-export from its capture before coverage evaluation')
            identity=case['pipeline_key'];contract=manifest.get('pipeline_contracts',{}).get(identity)
            if contract is None or key(contract)!=identity or identity not in registry['pipelines']:
                raise ValueError('unknown or missing replay pipeline key')
            pipeline_observations=registry['pipelines'][identity]['observations']
            if not any(o['capture_report_sha256']==manifest.get('capture_report_sha256') and
                       o['pipeline_id']==case['captured_pipeline_id'] and
                       any(d['id']==case['captured_draw_id'] and d['scene']==manifest['scene'] for d in o['draws'])
                       for o in pipeline_observations):raise ValueError('draw absent from captured pipeline observations')
            for stage in ('vertex','fragment'):
                source=contract['stages'][stage]
                checked_file(bundle,case[stage+'_air'],source['air_sha256'])
                if source['entry']!=case[stage] or source['constants']!=case.get(stage+'_constants',{}):
                    raise ValueError('replay stage contract mismatch')
            draws.append(case['captured_draw_id']);pipelines.append(identity)
            observations.append(dict(capture_report_sha256=manifest['capture_report_sha256'],
                                     scene=manifest['scene'],draw_id=case['captured_draw_id'],pipeline_key=identity))
    if len(draws)!=len(set(draws)):raise ValueError('duplicate captured draw identity')
    return dict(scene=manifest['scene'],draw_ids=draws,pipeline_keys=pipelines,observed_draws=observations)


def preflight(index_path, registry_path):
    registry=read_json(registry_path);_registry['compare'](registry,registry)
    entries=read_json(index_path);rows=[]
    if not entries or len({e['scene'] for e in entries})!=len(entries):raise ValueError('empty or duplicate replay scenes')
    for entry in entries:
        try:
            bundle=index_path.parent/entry['bundle'];record=verify_bundle(bundle,registry)
            if record['scene']!=entry['scene']:raise ValueError('scene index identity mismatch')
            rows.append(dict(record,ready=True,bundle_sha256=sha(bundle/'files.json')))
        except (ValueError,KeyError,OSError) as error:
            rows.append(dict(scene=entry['scene'],ready=False,reason=str(error)))
    return dict(schema=1,scope='replay input identity only; no compiler or GPU execution',
                ready_for_execution=all(row['ready'] for row in rows),execution_verified=False,
                n3_acceptance='incomplete',registry_gaps=registry['gaps'],profiles=registry['profiles'],
                sources={str(p):sha(p) for p in (index_path,registry_path)},scenes=rows)


def verify_spec(original, actual):
    for field,value in original.items():
        if field in ('textures','auxiliary_target','scalar_target'):
            continue
        if actual.get(field)!=value:
            raise ValueError('executed case differs: '+field)
    textures=actual.get('textures',[])
    if len(textures)!=len(original.get('textures',[])):
        raise ValueError('executed texture count')
    for before,after in zip(original.get('textures',[]),textures):
        after=dict(after)
        if 'producer_resource' in before:
            after.pop('input',None)
        if before!=after:
            raise ValueError('executed texture descriptor differs')
    for target in ('auxiliary_target','scalar_target'):
        if target in original:
            after=dict(actual.get(target,{}))
            if 'input' not in original[target]:
                after.pop('input',None)
            if after!=original[target]:
                raise ValueError('executed attachment descriptor differs')



def accepted_bytes(actual,expected,width,accepted):
    """True when every byte that differs lies in a pixel an owner-accepted render difference names, no further
    from the reference than its bound (owner_decisions.accepted_render_differences)."""
    if not accepted or len(actual)!=len(expected):return False
    for i,(a,e) in enumerate(zip(actual,expected)):
        if a==e:continue
        pixel=[i//4%width,i//4//width]
        if not any(pixel in item['pixels'] and abs(a-e)<=item['maximum_absolute_error'] for item in accepted):return False
    return True


def verify_pass(bundle, output, manifest, report, registry, executable, accepted=()):
    if report['bundle_sha256']!=sha(bundle/'files.json') or report['executable_sha256']!=executable:
        raise ValueError('replay bundle/executable provenance mismatch')
    cases=manifest['cases'];runs=report['runs']
    if not cases or len(cases)!=len(runs):
        raise ValueError('missing draw executions')
    covered=[]
    for case,run in zip(cases,runs):
        identity=case.get('pipeline_key');contract=manifest.get('pipeline_contracts',{}).get(identity)
        if contract is None or key(contract)!=identity or identity not in registry['pipelines']:
            raise ValueError('unknown or missing replay pipeline key')
        if run['id']!=case['id'] or run.get('pipeline_key')!=identity or run['exit']!=0:
            raise ValueError('draw execution identity/failure')
        spec=read_json(checked_file(output,case['id']+'.json',run['case_sha256']))
        verify_spec(case,spec)
        if sha(bundle/spec['initial_target'])!=run['input_sha256']:
            raise ValueError('initial attachment provenance')
        if len(spec.get('textures',[]))!=len(run['texture_inputs']):
            raise ValueError('texture input provenance count')
        for texture,evidence in zip(spec.get('textures',[]),run['texture_inputs']):
            if texture['resource_id']!=evidence['resource'] or sha(bundle/texture['input'])!=evidence['sha256']:
                raise ValueError('texture input provenance')
        for target,evidence_key in [('auxiliary_target','auxiliary_input_sha256'),('scalar_target','scalar_input_sha256')]:
            if 'input' in spec.get(target,{}):
                if sha(bundle/spec[target]['input'])!=run.get(evidence_key):
                    raise ValueError('attachment input provenance')
        for stage in ('vertex','fragment'):
            source=contract['stages'][stage]
            checked_file(bundle,case[stage+'_air'],source['air_sha256'])
            if source['entry']!=case[stage] or source['constants']!=case.get(stage+'_constants',{}):
                raise ValueError('replay stage contract mismatch')
        checked_file(output,case['id']+'.bgra',run['output_sha256'])
        if run.get('auxiliary_output_sha256'):
            checked_file(output,case['id']+'.rgba16',run['auxiliary_output_sha256'])
        if run.get('scalar_output_sha256'):
            checked_file(output,case['id']+'.r32',run['scalar_output_sha256'])
        covered.append(identity)
    expected=(bundle/manifest['expected']).read_bytes();actual=(output/(cases[-1]['id']+'.bgra')).read_bytes()
    if len(expected)!=len(actual):
        raise ValueError('replay output extent')
    if 'render_area' in manifest:
        width,height=manifest['render_area'];allocation=manifest['allocation']
        if not 0<width<=allocation[0] or not 0<height<=allocation[1] or len(expected)!=allocation[0]*allocation[1]*4:
            raise ValueError('render area extent')
        stride=allocation[0]*4
        equal=all(actual[y*stride:y*stride+width*4]==expected[y*stride:y*stride+width*4] for y in range(height))
    else:
        equal=actual==expected
    if not (equal and report['pass']) and not accepted_bytes(actual,expected,manifest['allocation'][0] if 'allocation' in manifest else manifest['cases'][-1]['width'],accepted):
        raise ValueError('defined pass pixels differ')
    return covered,output/(cases[-1]['id']+'.bgra')


def verify_replay(bundle,output,registry,executable,accepted=()):
    files=read_json(bundle/'files.json')
    if 'manifest.json' not in files:
        raise ValueError('unhashed manifest')
    for name,digest in files.items():checked_file(bundle,name,digest)
    manifest=read_json(bundle/'manifest.json');report=read_json(output/'results.json')
    if report['bundle_sha256']!=sha(bundle/'files.json') or report['executable_sha256']!=executable:
        raise ValueError('replay provenance mismatch')
    if manifest.get('scope')!='captured encoder graph':
        return verify_pass(bundle,output,manifest,report,registry,executable,accepted)[0]
    if len(report['passes'])!=len(manifest['passes']) or not manifest['passes']:
        raise ValueError('missing encoder execution')
    covered=[];draw_ids=[];final=None
    for name,record in zip(manifest['passes'],report['passes']):
        submanifest=read_json(bundle/name/'manifest.json');subreport=read_json(output/name/'results.json')
        if record['encoder']!=submanifest['encoder'] or record['report']!=subreport:
            raise ValueError('encoder report linkage')
        draw_ids.extend(c['captured_draw_id'] for c in submanifest['cases'])
        ids,final=verify_pass(bundle/name,output/name,submanifest,subreport,registry,executable,accepted)
        covered.extend(ids)
    if draw_ids!=manifest['draw_ids'] or report['draw_ids']!=draw_ids:
        raise ValueError('scene draw coverage differs')
    expected=(bundle/manifest['expected']).read_bytes()
    if (final.read_bytes()!=expected or not report['pass']) and not accepted_bytes(final.read_bytes(),expected,submanifest['allocation'][0],accepted):
        raise ValueError('final scene pixels differ')
    return covered


# Issue #105 N3.5 scenarios and the declared capture scenes that exercise them.
# Physical display transitions have no Mac offscreen scene: their scenes are the Surface's display-transitions capture
# (display_transitions.py), replayed on CPU and Intel against the Surface's own frames (display_transition_replays).
SCENARIOS={'windows':['solid'],'transparency':['rounded-shadow','transformed'],'blur':['blur-filter','blur-background'],
           'text':['gradient-text','text-scale-1x','text-scale-2x'],'shadows':['rounded-shadow','gradient-text'],
           'transforms':['transformed','perspective'],'scrolling':['scroll-start','scroll-end'],
           'animation':['animation-start','animation-mid','animation-end'],'scaling':['text-scale-1x','text-scale-2x'],
           'color transitions':['color-srgb-start','color-display-p3','color-srgb-return'],'physical display transitions':['display-start','display-switched','display-return']}


DISPLAY_SCENES=SCENARIOS['physical display transitions']


def display_transition_replays(root):
    """Rows for the Surface display-transition scenes: the portable bundles exported from the Surface capture
    (root/cpu-bundle-<scene>) replayed by the CPU with the Intel sampling profile (root/cpu-<scene>-intel-gen-linear) and Intel (root/intel/intel-<scene>) executables.
    A backend passes a scene when every pass and the final frame equal the Surface's bytes."""
    rows=[]
    for scene in DISPLAY_SCENES:
        bundle=root/f'cpu-bundle-{scene}'
        for backend,output in (('cpu',root/f'cpu-{scene}-intel-gen-linear'),('intel',root/'intel'/f'intel-{scene}')):
            try:
                report=read_json(output/'results.json')
                if report['bundle_sha256']!=sha(bundle/'files.json'):raise ValueError('replay of another bundle')
                if backend=='cpu' and report['sampling_profile']!='intel-gen-linear':raise ValueError('CPU leg not run with the Intel sampling profile')
                row={'scene':scene,'backend':backend,'pass':bool(report['pass']) and report['different_bytes']==0,
                     'different_bytes':report['different_bytes'],'reference':'Surface frame','report_sha256':sha(output/'results.json')}
                passes=sum(p['report']['different_bytes'] or 0 for p in report.get('passes',[]))
                if not row['pass']:row['reason']=f"final frame {report['different_bytes']} bytes, encoder passes {passes} bytes differ from the Surface"
            except (ValueError,KeyError,OSError) as error:
                row={'scene':scene,'backend':backend,'pass':False,'reason':str(error)}
            rows.append(row)
    return rows


def gate(reasons,accepted=()):
    result={'status':'open' if reasons else 'met','reasons':reasons}
    if accepted:result['accepted']=list(accepted)
    return result


def owner_decisions(profile_freeze):
    """Evaluation decisions the owner made; they apply whether or not the declaration text is accepted yet."""
    return (profile_freeze or {}).get('owner_decisions',{})


def replay_quad_profiles(output):
    """Quad profiles a replay ran with: an encoder graph records one; a single pass records it per case spec."""
    report=read_json(output/'results.json')
    if 'passes' in report:return {report.get('quad_profile')}
    return {read_json(output/(run['id']+'.json')).get('quad_profile') for run in report['runs']}


def accepted_difference(scene,entry,epoch,accepted):
    """The accepted difference covering a differing kernel write epoch, if any: same scene and
    kernel entry, and no byte further from native than the accepted bound."""
    for item in accepted:
        if item['scene']==scene and item['entry']==entry and epoch['maximum_absolute_error']<=item['maximum_absolute_error']:
            return item
    return None


EXCLUSION_KINDS=('actual-constants','imageblock-target')


def read_exclusions(path):
    """The owner's accepted N3.2 exclusions (#168): each names a function the gate does not wait on while no
    joined input selects it."""
    data=read_json(path)
    for item in data['exclusions']:
        if item.get('kind') not in EXCLUSION_KINDS or not item.get('function'):raise ValueError(f'bad accepted exclusion {item}')
    if not data.get('reason') or not data.get('decided_by'):raise ValueError('accepted exclusions need a reason and a decision')
    return [dict(item,reason=data['reason']) for item in data['exclusions']]


def entry_name(function):
    return function.rsplit('/',1)[-1]


def selected_exclusions(exclusions,selected_entries):
    """Accepted exclusions whose function a capture or census selected: they go back in the gate."""
    return [item for item in exclusions or () if entry_name(item['function']) in selected_entries]


def derive_gates(result,specialization=None,profile_freeze=None,captured_entries=(),exclusions=None,selected_entries=()):
    """Derive N3.1-N3.6 from the joined evidence; a missing input keeps its gate open. An accepted exclusion
    moves its N3.2 item to the gate's accepted list unless selected_entries holds its function."""
    gates={}
    summary=result['operation_summary']
    reasons=[f"{summary['operations_without_explicit_semantic_case']} operation keys without a semantic case"] if summary['operations_without_explicit_semantic_case'] else []
    reasons+=[f'unclaimed operation {k}' for k in result['unclaimed_operations']]
    gates['N3.1']=gate(reasons)
    back=selected_exclusions(exclusions,selected_entries)
    active={(e['kind'],e['function']):e for e in exclusions or () if e not in back}
    accepted=[]
    if specialization is None:
        reasons=['no specialization sweep evidence joined']
    else:
        groups=specialization['summary']['groups']
        reasons=[]
        for g in specialization['targets']['missing_specializations']:
            # Captured pipelines supply actual constants for the functions they use.
            if entry_name(g['function']) in captured_entries:continue
            if ('actual-constants',g['function']) in active:accepted.append(active['actual-constants',g['function']])
            else:reasons.append(f"no actual constants for {g['function']}")
        names=specialization.get('imageblock_base_targets')
        for name,group in sorted(groups.items()):
            for kind,count in sorted(group.items()):
                if kind=='compiled':continue
                # Base targets of functions with constants are compiled through their specializations.
                if name=='base' and kind=='unset-constant':continue
                if name=='base' and kind=='imageblock' and names is not None and len(names)==count:
                    accepted+=[active['imageblock-target',n] for n in names if ('imageblock-target',n) in active]
                    count=sum(('imageblock-target',n) not in active for n in names)
                    if not count:continue
                reasons.append(f'{count} {name} targets: {kind}')
        if not specialization['summary'].get('evaluation_complete'):reasons.append('specialization sweep incomplete')
    gates['N3.2']=gate(reasons,accepted)
    if back:gates['N3.2']['excluded_but_selected']=back
    # Reference evidence attributes disagreements but never waives them (failure_waived is false).
    # The owner decided (2026-11-11) that attributed disagreements, whose backend outputs match
    # the documented oracle, do not block N3.3; the gate still lists them as accepted.
    findings=result.get('native_reference_diagnostics',{}).get('evidence',{}).get('findings',[])
    attributed={f['case']:f for f in findings} if owner_decisions(profile_freeze).get('attributed_disagreements_nonblocking') else {}
    pairs=[(backend,case) for backend,cases in sorted(result['native_reference_disagreements'].items()) for case in cases]
    gates['N3.3']=gate([f'{b}: native disagreement {c}' for b,c in pairs if c not in attributed],
                       [{'backend':b,'case':c,'attribution':attributed[c]['classification']} for b,c in pairs if c in attributed])
    reasons=[f"registry gap: {g.get('reason')}" for g in result['pipeline_registry_gaps']]
    if profile_freeze is None:reasons.append('no frozen OS/scenario/capability profile declaration joined')
    elif profile_freeze.get('status')!='accepted' or not profile_freeze.get('accepted_by'):
        reasons.append('profile freeze declaration is a draft awaiting owner acceptance')
    gates['N3.4']=gate(reasons)
    reasons=[f"{g['backend']}: {g['scene']}: {g['reason']}" for g in result['replay_gaps']]
    unused=set(result.get('unused_pipeline_keys',[]))
    reasons+=[f'{b}: {len(set(keys)-unused)} pipeline keys without replay' for b,keys in sorted(result['missing_pipeline_keys'].items()) if set(keys)-unused]
    reasons+=[f'{len(unused)} pipeline keys created without any draw or dispatch'] if unused else []
    reasons+=[f'{b}: {len(draws)} observed draws without replay' for b,draws in sorted(result['missing_observed_draws'].items()) if draws]
    reasons+=[f'{b}: {len(rows)} compute/tile dispatches without replay' for b,rows in sorted(result['missing_observed_dispatches'].items()) if rows]
    passing={}
    for row in result['replays']+result.get('display_transition_replays',[]):passing.setdefault(row['scene'],[]).append(row['pass'])
    reasons+=[f"{r['backend']}: {r['scene']}: {r['reason']}" for r in result.get('display_transition_replays',[]) if not r['pass']]
    backends=len(result['covered_pipeline_keys'])
    for scenario,scenes in SCENARIOS.items():
        present=[s for s in scenes if s in passing]
        if not present or not all(all(passing[s]) and len(passing[s])>=backends for s in present):
            reasons.append(f'scenario {scenario}: no passing replay on every backend')
    accepted=[dict(a,scene=r['scene'],backend=r['backend']) for r in result.get('kernel_replays',[])+result['replays'] for a in r.get('accepted_differences',[])]
    gates['N3.5']=gate(reasons,accepted)
    gates['N3.6']=gate([f'{name} open' for name,value in gates.items() if value['status']=='open'])
    return gates


def freeze_reasons(freeze,what):
    if freeze is None:return [f'no frozen {what} profile declaration joined']
    if freeze.get('status')!='accepted' or not freeze.get('accepted_by'):return [f'{what} profile freeze declaration is a draft awaiting owner acceptance']
    return []


def surface_gates(census,freeze,compare_dirs):
    """The Surface profile (#105 N3.6): N3.2 from the recipe census joined with a strict boot's route files
    (recipe_census.py --route-files), N3.4 from the Surface freeze, N3.5 from the route-against-route capture
    comparisons of that boot (compare.py capture output, ca-compare-*.txt in each directory given; run Z9's groups and
    display_transitions.py's). A missing input keeps its gate open."""
    gates={}
    selected=(census or {}).get('selected')
    if selected is None:reasons=['no Surface census joined with route files']
    else:
        reasons=[f"{r['entry']} ({r['stage']}, library {r['library_sha12']}): {r['status']}" for r in selected['not_compiled']]
        reasons+=[] if selected['functions'] else ['route files name no function']
        # Refused recipes of functions the boot did not select are other boots' and routes' records, each with its
        # named refusal in the census rows; only the selected functions' recipes gate (recipe_census.py).
        refused=census.get('refused_recipes_of_selected',census['refused'])
        reasons+=[f"{refused} recipes of selected functions refused"] if refused else []
    gates['N3.2-surface']=gate(reasons)
    gates['N3.4-surface']=gate(freeze_reasons(freeze,'Surface'))
    lines=[l.split(None,1) for d in compare_dirs or () for p in sorted(d.glob('ca-compare-*.txt')) for l in p.read_text().splitlines()]
    results={}
    for status,rest in (l for l in lines if len(l)==2 and ':' in l[1]):
        results.setdefault(rest.split(':',1)[0],[]).append(status)
    reasons=[] if compare_dirs else ['no Surface route comparison joined']
    # compare.py passes ok, ok-tol and ok-seq (differing draw sequences, identical pixels); NOTCMP, DIFF, FAIL fail.
    reasons+=[f'{scene}: {",".join(s)}' for scene,s in sorted(results.items()) if not all(x.startswith('ok') for x in s)]
    scenarios=(freeze or {}).get('issue_scenarios') or SCENARIOS
    for scenario,scenes in scenarios.items():
        present=[s for s in scenes if s in results]
        if not present or not all(x.startswith('ok') for s in present for x in results[s]):
            reasons.append(f'scenario {scenario}: no passing route comparison')
    gates['N3.5-surface']=gate(reasons)
    return gates


def credited_dispatches(kernel_index,registry,binaries,decisions=None):
    """Credit a dispatch only from an executed kernel-graph replay of the same capture whose
    kernel outputs all equal the native textures, run by the joined backend binary with the
    declared half contraction. A write epoch may differ only as an owner-accepted difference."""
    decisions=decisions or {};contraction=decisions.get('declared_profiles',{}).get('kernel_half_contraction')
    accepted=decisions.get('accepted_differences',[])
    by_capture={}
    for identity,record in observed_dispatches(registry).items():
        by_capture[(record['capture_report_sha256'],record['scene'],record['dispatch_id'])]=identity
    credited={b:set() for b in binaries};rows=[]
    for entry in read_json(kernel_index):
        bundle=kernel_index.parent/entry['bundle'];manifest=read_json(bundle/'manifest.json')
        files=read_json(bundle/'files.json')
        if sha(bundle/'manifest.json')!=files['manifest.json'] or manifest['scene']!=entry['scene']:
            raise ValueError('kernel bundle identity')
        for backend in binaries:
            report=read_json(kernel_index.parent/entry[backend]/'results.json')
            entries={i['dispatch']:i['case']['entry'] for i in manifest['plan'] if i['kind']=='kernel'}
            waived=[];strict=True
            for epoch in report.get('kernel_epochs',[]):
                if not epoch['different_bytes']:continue
                item=accepted_difference(entry['scene'],entries.get(epoch['dispatch']),epoch,accepted)
                if item is None:strict=False
                else:waived.append({'dispatch':epoch['dispatch'],'entry':item['entry'],'different_bytes':epoch['different_bytes'],
                                    'maximum_absolute_error':epoch['maximum_absolute_error'],'attribution':item['attribution']})
            ok=(report['executed'] and report['executable_sha256']==binaries[backend] and report['bundle_sha256']==sha(bundle/'files.json')
                and (contraction is None or report.get('kernel_half_contraction')==contraction)
                and report['kernel_outputs'] and all(k['different_bytes']==0 for k in report['kernel_outputs']) and strict)
            ids=[i['dispatch'] for i in manifest['plan'] if i['kind']=='kernel']
            keys=[by_capture.get((manifest['capture_report_sha256'],manifest['scene'],i)) for i in ids]
            if ok and all(keys):credited[backend].update(keys)
            rows.append(dict(scene=entry['scene'],backend=backend,pass_=bool(ok and all(keys)),dispatches=len(ids),
                             half_contraction=report.get('kernel_half_contraction'),kernel_outputs=[(k['resource'],k['different_bytes']) for k in report['kernel_outputs']],
                             accepted_differences=waived if ok else []))
    return credited,rows


def evaluate(index_path,registry_path,matrix_path,cpu_path,intel_path,intel_build,reference_evidence=None,specialization=None,profile_freeze=None,kernel_index=None,
             surface_census=None,surface_freeze=None,surface_compare=None,display_transitions=None,accepted_exclusions=None):
    freeze=read_json(profile_freeze) if profile_freeze is not None else None
    decisions=owner_decisions(freeze);quad=decisions.get('declared_profiles',{}).get('quad_profile')
    registry=read_json(registry_path);_registry['compare'](registry,registry)
    matrix=read_json(matrix_path);cpu=read_json(cpu_path);intel=read_json(intel_path);build=read_json(intel_build)
    if sha(intel_build)!=intel['build_sha256']:
        raise ValueError('Intel build provenance mismatch')
    corpus=matrix['corpus_files_sha256']
    if any(r['corpus_files_sha256']!=corpus for r in (registry,cpu,intel)):
        raise ValueError('joined corpus provenance mismatch')
    binaries={'cpu':cpu['cpu_sha256'],'intel':build['executable_sha256']}
    covered={b:set() for b in binaries};scenes=[];gaps=[]
    required_draws=observed_draws(registry);executed_draws={b:set() for b in binaries}
    entries=read_json(index_path)
    if not entries or len({e['bundle'] for e in entries})!=len(entries):
        raise ValueError('empty or duplicate replay bundles')
    for entry in entries:
        for backend in binaries:
            bundle=index_path.parent/entry['bundle'];output=index_path.parent/entry[backend]
            try:
                inputs=verify_bundle(bundle,registry)
                if inputs['scene']!=entry['scene']:
                    raise ValueError('scene index identity mismatch')
                if quad is not None and replay_quad_profiles(output)!={quad}:
                    raise ValueError(f'replay not run with the declared quad profile {quad}')
                accepted=[a for a in decisions.get('accepted_render_differences',[]) if a['scene']==entry['scene'] and a['backend']==backend]
                ids=verify_replay(bundle,output,registry,binaries[backend],accepted);covered[backend].update(ids)
                executed_draws[backend].update(key(draw) for draw in inputs['observed_draws'])
                result={'scene':entry['scene'],'backend':backend,'pass':True,'draws':len(ids),'pipeline_keys':sorted(set(ids)),
                        'bundle_sha256':sha(bundle/'files.json'),'report_sha256':sha(output/'results.json')}
                if accepted and not read_json(output/'results.json')['pass']:result['accepted_differences']=accepted
            except (ValueError,KeyError,OSError) as error:
                result={'scene':entry['scene'],'backend':backend,'pass':False,'reason':str(error)};gaps.append(result)
            scenes.append(result)
    missing={b:sorted(set(registry['pipelines'])-keys) for b,keys in covered.items()}
    missing_draws={b:[required_draws[k] for k in sorted(set(required_draws)-done)] for b,done in executed_draws.items()}
    required_dispatches=observed_dispatches(registry)
    done_dispatches,kernel_rows=credited_dispatches(kernel_index,registry,binaries,decisions) if kernel_index else ({b:set() for b in binaries},[])
    missing_dispatches={b:[required_dispatches[k] for k in sorted(set(required_dispatches)-done_dispatches[b])] for b in binaries}
    # A compute/tile key is covered when every observed dispatch of it is credited. A key whose
    # pipeline was created without any draw or dispatch has nothing to replay; it stays missing
    # and is also listed as unused, so the verdict names it.
    unused=sorted(k for k,v in registry['pipelines'].items() if not any(o['draws'] or o.get('dispatches') for o in v['observations']))
    for b in binaries:
        for k,v in registry['pipelines'].items():
            if 'kind' in v['contract'] and not any(required_dispatches[d]['pipeline_key']==k for d in set(required_dispatches)-done_dispatches[b]):
                covered[b].add(k)
    missing={b:sorted(set(registry['pipelines'])-covered[b]) for b in binaries}
    variants={b:sorted({key(s) for p in keys for s in registry['pipelines'][p]['contract']['stages'].values()}) for b,keys in covered.items()}
    result={'schema':1,'n3_acceptance':'incomplete','scope':'observed pipeline compilation and captured pass/final pixel join',
            'sources':{str(p):sha(p) for p in (index_path,registry_path,matrix_path,cpu_path,intel_path,intel_build)},
            'pipeline_registry_gaps':registry['gaps'],'replays':scenes,'replay_gaps':gaps,
            'covered_pipeline_keys':{b:sorted(keys) for b,keys in covered.items()},'missing_pipeline_keys':missing,
            'missing_observed_draws':missing_draws,
            'observed_draw_counts':{b:len(done) for b,done in executed_draws.items()},
            'required_observed_draw_count':len(required_draws),
            'missing_observed_dispatches':missing_dispatches,'unused_pipeline_keys':unused,'required_observed_dispatch_count':len(required_dispatches),
            'compiled_stage_variant_keys':variants,'operation_summary':matrix['summary'],
            'unclaimed_operations':[k for k,v in matrix['operations'].items() if not v['explicit_claims']],
            'native_reference_disagreements':{b:[r['id'] for r in source['cases'] if not r['matches_native']] for b,source in [('cpu',cpu),('intel',intel)]},
            'observed_pipeline_replay_complete':not (gaps or registry['gaps'] or any(missing.values()) or any(missing_draws.values()) or any(missing_dispatches.values()))}
    result['kernel_replays']=[dict(r,**{'pass':r.pop('pass_')}) for r in kernel_rows]
    if reference_evidence is not None:
        evidence=read_json(reference_evidence)
        if evidence['corpus_files_sha256']!=corpus or evidence['source_reports']!={'cpu':sha(cpu_path),'intel':sha(intel_path)}:
            raise ValueError('reference evidence source reports differ')
        if any(f.get('failure_waived') is not False for f in evidence['findings']):
            raise ValueError('reference evidence cannot waive comparison failures')
        for finding in evidence['findings']:
            if any(finding['case'] not in result['native_reference_disagreements'][b] for b in binaries):
                raise ValueError('reference evidence names a non-disagreement')
        result['native_reference_diagnostics']={'evidence_sha256':sha(reference_evidence),'evidence':evidence}
    sweep=None
    if specialization is not None:
        sweep={'summary':read_json(specialization/'summary.json'),'targets':read_json(specialization/'targets.json')}
        if sweep['summary']['targets_sha256']!=sha(specialization/'targets.json'):
            raise ValueError('specialization summary and targets differ')
        reclassified=specialization/'reclassified-summary.json'
        if reclassified.exists():
            # Same executions under the current diagnostic classifier.
            update=read_json(reclassified)
            if update['results_sha256']!=sweep['summary']['results_sha256']:raise ValueError('reclassified summary differs from results')
            base=dict(sweep['summary']['groups']['base']);base.pop('other-diagnostic',None)
            if 'imageblock' in update['counts']:base['imageblock']=update['counts']['imageblock']
            sweep['summary']=dict(sweep['summary'],groups=dict(sweep['summary']['groups'],base=base))
        result['sources'][str(specialization/'summary.json')]=sha(specialization/'summary.json')
        if not reclassified.exists():
            # Names of the base targets the sweep classified imageblock, for the accepted exclusions.
            names={t['key']:f"{t['library']}/{t['entry']}" for t in sweep['targets']['targets']}
            with open(specialization/'results.jsonl') as rows:
                sweep['imageblock_base_targets']=sorted(names[r['key']] for r in map(json.loads,rows)
                                                       if r['classification']=='imageblock' and 'base' in r['groups'])
    if profile_freeze is not None:result['sources'][str(profile_freeze)]=sha(profile_freeze)
    exclusions=None
    if accepted_exclusions is not None:
        exclusions=read_exclusions(accepted_exclusions);result['sources'][str(accepted_exclusions)]=sha(accepted_exclusions)
    entries={stage['entry'] for entry in registry['pipelines'].values() for stage in entry['contract']['stages'].values()}
    # Recipes the Surface recorded supply actual constants too, when every one of a function's recipes compiles.
    census=read_json(surface_census) if surface_census else {}
    selected=set(entries)|{f['entry'] for f in census.get('functions',[])}|set(census.get('plugin_log_function_names',{}))
    selected|={r['entry'] for r in census.get('selected',{}).get('rows',[])}|{entry_name(e['function']) for e in census.get('excluded_but_selected',[])}
    entries|={f['entry'] for f in census.get('functions',[]) if f['compiled'] and not f['refused']}
    if display_transitions is not None:result['display_transition_replays']=display_transition_replays(display_transitions)
    result['gates']=derive_gates(result,sweep,freeze,entries,exclusions,selected)
    result['excluded_but_selected']=result['gates']['N3.2'].get('excluded_but_selected',[])
    if surface_census is not None or surface_freeze is not None or surface_compare is not None:
        for path in (surface_census,surface_freeze):
            if path is not None:result['sources'][str(path)]=sha(path)
        result['gates'].update(surface_gates(census or None,
                                             read_json(surface_freeze) if surface_freeze else None,surface_compare))
        result['gates']['N3.6']=gate([f'{n} open' for n,v in result['gates'].items() if n!='N3.6' and v['status']=='open'])
    result['reading']={'owner_decisions':decisions}
    result['remaining_gates']=[name for name,value in result['gates'].items() if value['status']=='open']
    result['n3_acceptance']='complete' if result['gates']['N3.6']['status']=='met' else 'incomplete'
    return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ['index','registry','output']:
        parser.add_argument('--'+name,type=Path,required=True)
    for name in ['matrix','cpu-results','intel-results','intel-build','reference-evidence','specialization','profile-freeze','kernel-replays',
                 'surface-census','surface-freeze','display-transitions']:
        parser.add_argument('--'+name,type=Path)
    parser.add_argument('--accepted-exclusions',type=Path,default=Path(__file__).with_name('accepted_exclusions.json'),
                        help="the owner's accepted N3.2 exclusions (#168)")
    parser.add_argument('--surface-compare',type=Path,nargs='+',help='directories holding compare.py capture output (ca-compare-*.txt)')
    parser.add_argument('--preflight',action='store_true',help='verify inputs without executing or crediting shader coverage')
    args=parser.parse_args()
    if args.preflight:
        result=preflight(args.index,args.registry)
    else:
        if any(getattr(args,name) is None for name in ['matrix','cpu_results','intel_results','intel_build']):
            parser.error('coverage join requires --matrix, --cpu-results, --intel-results and --intel-build')
        result=evaluate(args.index,args.registry,args.matrix,args.cpu_results,args.intel_results,args.intel_build,args.reference_evidence,args.specialization,args.profile_freeze,args.kernel_replays,
                          args.surface_census,args.surface_freeze,args.surface_compare,args.display_transitions,args.accepted_exclusions)
    args.output.mkdir(parents=True,exist_ok=False)
    (args.output/'results.json').write_text(json.dumps(result,indent=2,sort_keys=True)+'\n')
    if args.preflight:
        print(json.dumps({'ready_for_execution':result['ready_for_execution'],'scenes':len(result['scenes']),'execution_verified':False}))
        return 0 if result['ready_for_execution'] else 1
    print(json.dumps({'covered':{b:len(v) for b,v in result['covered_pipeline_keys'].items()},'variants':{b:len(v) for b,v in result['compiled_stage_variant_keys'].items()},'replay_gaps':result['replay_gaps'],'missing':result['missing_pipeline_keys'],
                      'excluded_but_selected':[e['function'] for e in result['excluded_but_selected']]}))
    return 0 if result['observed_pipeline_replay_complete'] else 1



if __name__=='__main__':raise SystemExit(main())
