#!/usr/bin/env python3
"""Replay a captured scene's render encoders together with its compute/tile kernels.

Render encoders are exported with portable_ca.export. Every compute/tile dispatch of
the scene runs on the CPU harness in submission order, and the textures it writes
replace native snapshots for later draws. Compares each kernel output that a later
encoder samples, every encoder output and the final frame with the native capture.
"""
import argparse
import hashlib
import json
import os
import runpy
import shutil
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
portable = runpy.run_path(str(HERE/'portable_ca.py'))
evaluate = runpy.run_path(str(HERE/'evaluate_ca.py'))
FORMATS = {80: 'bgra8unorm'}
# Core Animation encodes these tile passes with tileWidth/Height 0, the device
# default. Apple G13 uses 32x32 tiles; the kernel's 16x16 threads each own 2x2 pixels.
DEFAULT_TILE = 32


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def unorm8_to_half(bgra):
    """Implicit imageblock half4 view of a BGRA8Unorm attachment: RGBA order, k/255 rounded to half."""
    table = [struct.pack('<e', k/255) for k in range(256)]
    out = bytearray()
    for i in range(0, len(bgra), 4):
        b, g, r, a = bgra[i:i+4]
        out += table[r]+table[g]+table[b]+table[a]
    return bytes(out)


def work_items(state, scene):
    """Order render encoders and dispatches as they were submitted."""
    draws = [d for d in state['draws'] if d['scene'] == scene]
    encoders = list(dict.fromkeys(d['encoder_id'] for d in draws))
    dispatches = [d for d in state['compute_dispatches'] if d['scene'] == scene]
    items = []
    for encoder in encoders:
        items.append(('render', encoder))
        last = max(d['id'] for d in draws if d['encoder_id'] == encoder)
        for d in dispatches:
            if d['kind'] == 'tile' and d['encoder_id'] == encoder:
                if d['after_draw'] != last:
                    raise ValueError('tile dispatch between draws needs a split encoder replay')
                items.append(('kernel', d['id']))
        items += [('kernel', d['id']) for d in dispatches if d['kind'] == 'compute' and d['after_render_encoder'] == encoder]
    if sorted(i for k, i in items if k == 'kernel') != sorted(d['id'] for d in dispatches):
        raise ValueError('dispatch outside the scene encoder order')
    return items


def kernel_case(state, stages, dispatch, capture, output):
    pipeline = state['compute_pipelines'][dispatch['pipeline_id']]
    stage = stages[pipeline['id']]
    if dispatch.get('indirect'):
        raise ValueError('indirect dispatch replay unsupported')
    air = f"kernel-{pipeline['id']}.air"
    if not (output/air).exists():
        shutil.copyfile(stage['_source'], output/air)
    case = dict(id=f"dispatch-{dispatch['id']}", kind='compute', entry=stage['entry'], entry_air=air,
                entry_constants=stage['constants'], buffers=[], quad_layout='2x2', storage_images=[], textures=[])
    reflected = {(b['type'], b['index']): b for b in pipeline['bindings'] if b['used']}
    bindings = dispatch['bindings']
    if bindings['unrecorded_bindings'] or bindings['threadgroup_memory']:
        raise ValueError('dispatch binding kind not replayed')
    case['samplers'] = []
    for slot, b in bindings['samplers'].items():
        if (reflected.get((3, int(slot))) is None):
            continue
        # Same explicit-sampler contract as portable_ca.export.
        if (not b.get('normalized') or b['min_filter'] != b['mag_filter'] or b['min_filter'] not in (0, 1) or b['mip_filter']
                or b['compare'] or b['anisotropy'] != 1 or any(b[k] for k in ('s_address', 't_address', 'r_address'))):
            raise ValueError('dispatch sampler contract unsupported')
        case['samplers'].append(dict(slot=int(slot), filter={0: 'nearest', 1: 'linear'}[b['min_filter']], address='clamp-to-edge',
                                     normalized_coordinates=True))
    for slot, binding in bindings['buffers'].items():
        if 'file' not in binding:
            raise ValueError('dispatch buffer without snapshot')
        shutil.copyfile(capture/binding['file'], output/binding['file'])
        case['buffers'].append(dict(slot=int(slot), input=binding['file']))
    writes = []
    for slot, texture in bindings['textures'].items():
        reflection = reflected.get((2, int(slot)))
        if reflection is None:
            continue
        if texture['format'] not in FORMATS or texture['samples'] != 1 or texture['mips'] < 1 or texture['type'] != 2:
            raise ValueError('dispatch texture shape/format unsupported')
        entry = dict(slot=int(slot), format=FORMATS[texture['format']], width=texture['width'], height=texture['height'],
                     resource=texture['resource_id'])
        if texture['mips'] > 1:
            entry['levels'] = texture['mips']  # whole chain bound; the kernel selects levels by LOD
        if reflection['access'] == 0:  # read/sample
            case['textures'].append(dict(entry, type='2d'))
        else:
            if reflection['access'] == 1:
                entry['access'] = 'read_write'
            case['storage_images'].append(entry); writes.append(entry)
    if dispatch['kind'] == 'tile':
        threads = dispatch['threads_per_tile']
        if threads[2] != 1 or dispatch['tile_size'] not in ([0, 0], [DEFAULT_TILE, DEFAULT_TILE]):
            raise ValueError('tile geometry unsupported')
        used = {s['slot'] for s in case['storage_images']+case['textures']}
        slot = next(i for i in range(16) if i not in used)
        case['implicit_tile'] = dict(width=DEFAULT_TILE, height=DEFAULT_TILE, threads_per_tile=threads[:2],
                                     attachment=dict(slot=slot))
        case['group'] = threads[0]*threads[1]
    else:
        size = dispatch['threads_per_threadgroup']
        if 'threadgroups' in dispatch:
            groups = dispatch['threadgroups']
        elif all(t % g == 0 for t, g in zip(dispatch['threads'], size)):
            groups = [t//g for t, g in zip(dispatch['threads'], size)]  # dispatchThreads with whole groups
        else:
            raise ValueError('non-uniform dispatchThreads replay unsupported')
        case['grid'] = groups; case['group_size'] = size
        case['group'] = size[0]*size[1]*size[2]; case['threads'] = case['group']*groups[0]*groups[1]*groups[2]
        if bindings.get('imageblock'):
            case['imageblock'] = dict(width=bindings['imageblock'][0], height=bindings['imageblock'][1])
    return case, writes


def export(capture, corpus, matrix_path, output, scene):
    state = json.loads((capture/'capture/capture.json').read_text())
    matrix = json.loads(matrix_path.read_text())
    stages, gaps = evaluate['export_kernel_stages'](state, matrix)
    if gaps:
        raise ValueError(f'unresolved kernel stages: {gaps}')
    stages = {s['compute_pipeline']: dict(s, _source=corpus/s['file']) for s in stages}
    for s in stages.values():
        if sha(s['_source']) != s['air_sha256']:
            raise ValueError('kernel AIR integrity')
    output.mkdir(parents=True, exist_ok=False)
    produced, plan = set(), []
    for kind, identity in work_items(state, scene):
        if kind == 'render':
            name = f'encoder-{identity}'
            portable['export'](capture, corpus, matrix_path, output/name, scene, identity, produced)
            manifest = json.loads((output/name/'manifest.json').read_text())
            produced.add(manifest['primary_resource'])
            plan.append(dict(kind='render', bundle=name, encoder=identity, resource=manifest['primary_resource']))
            continue
        dispatch = state['compute_dispatches'][identity]
        case, writes = kernel_case(state, stages, dispatch, capture/'capture', output)
        if dispatch['kind'] == 'tile':
            encoder = next(d for d in state['draws'] if d['id'] == dispatch['after_draw'])
            primary = next(a for a in encoder['attachments'] if a['index'] == 0)['texture']
            if primary['format'] != 80:
                raise ValueError('tile attachment format unsupported')
            case['implicit_tile']['attachment'].update(width=primary['width'], height=primary['height'],
                                                       resource=primary['resource_id'])
            case['threads'] = case['group']*(primary['width']//DEFAULT_TILE)*(primary['height']//DEFAULT_TILE)
        for t in case['textures']:
            if t['resource'] not in produced:
                raise ValueError('kernel input texture not produced in this replay')
        for w in writes:
            # Initial contents: an earlier write in this replay, else zero (fully overwritten in observed scenes).
            if w['resource'] not in produced:
                names = []
                for width, height in level_extents(w):
                    names.append(f"zero-{width}x{height}.bgra"); (output/names[-1]).write_bytes(bytes(width*height*4))
                w['initial'] = names if 'levels' in w else names[0]
            produced.add(w['resource'])
        plan.append(dict(kind='kernel', dispatch=identity, case=case))
    # Native reference for a kernel-written texture: its snapshot as input of the first
    # later encoder, provided no kernel writes it again afterwards.
    snapshots = []
    written = {}
    for index, item in enumerate(plan):
        if item['kind'] == 'kernel':
            for w in item['case']['storage_images']:
                written[w['resource']] = index
    for resource, last in written.items():
        for item in plan[last+1:]:
            if item['kind'] != 'render':
                continue
            snap = next((r for r in state['texture_snapshots'] if r['resource_id'] == resource and r['encoder'] == item['encoder']
                         and r['input_equivalent']), None)
            if snap:
                snapshots.append(dict(resource=resource, before_encoder=item['encoder'], **native_levels(capture, snap, output)))
                break
    # Every kernel write epoch: the native input snapshot of the next encoder that reads it
    # before another kernel rewrites it, compared with that dispatch's own output.
    epochs = []
    for index, item in enumerate(plan):
        if item['kind'] != 'kernel':
            continue
        for w in item['case']['storage_images']:
            for later in plan[index+1:]:
                if later['kind'] == 'kernel' and any(x['resource'] == w['resource'] for x in later['case']['storage_images']):
                    break
                if later['kind'] != 'render':
                    continue
                snap = next((r for r in state['texture_snapshots'] if r['resource_id'] == w['resource'] and r['encoder'] == later['encoder']
                             and r['input_equivalent']), None)
                if snap:
                    epochs.append(dict(dispatch=item['dispatch'], resource=w['resource'], before_encoder=later['encoder'],
                                       **native_levels(capture, snap, output, w.get('levels', 1))))
                    break
    shutil.copyfile(capture/'capture'/(scene+'.bgra'), output/'expected.bgra')
    # A loaded render target that this scene does not write first holds the previous
    # frame: the collector renders scenes in order into one target and reads it back.
    seeds = []
    frames = [f['scene'] for f in state['frames']]
    for item in plan:
        if item['kind'] != 'render' or item['resource'] in {p['resource'] for p in plan[:plan.index(item)] if p['kind'] == 'render'}:
            continue
        case = json.loads((output/item['bundle']/'manifest.json').read_text())
        target = next(a for a in next(d for d in state['draws'] if d['encoder_id'] == item['encoder'])['attachments'] if a['index'] == 0)
        if case['primary_load'] == 1 and frames.index(scene) > 0 and target['texture']['width'] == 256 and target['texture']['height'] == 128:
            previous = frames[frames.index(scene)-1]
            name = f'previous-frame-{previous}.bgra'; shutil.copyfile(capture/'capture'/(previous+'.bgra'), output/name)
            seeds.append(dict(resource=item['resource'], input=name, origin='previous scene readback'))
    manifest = dict(schema=1, scope='captured encoder and kernel graph', scene=scene, plan=plan, seeds=seeds, kernel_epochs=epochs,
                    native_kernel_outputs=snapshots,
                    capture_report_sha256=sha(capture/'report.json'), expected='expected.bgra', n3_acceptance='incomplete')
    (output/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
    files = {str(p.relative_to(output)): sha(p) for p in output.rglob('*') if p.is_file()}
    (output/'files.json').write_text(json.dumps(files, indent=2)+'\n')


def level_extents(texture):
    return [(max(1, texture['width'] >> level), max(1, texture['height'] >> level)) for level in range(texture.get('levels', 1))]


def native_levels(capture, snap, output, levels=None):
    """Native snapshot of a texture, every level; level 0 is 'native', the rest 'native_mips'."""
    levels = levels or 1+max(p['level'] for p in snap['levels'] if p['slice'] == 0)
    parts = [next(p for p in snap['levels'] if p['slice'] == 0 and p['level'] == level) for level in range(levels)]
    for part in parts:
        shutil.copyfile(capture/'capture'/part['file'], output/part['file'])
    native = dict(native=parts[0]['file'])
    if levels > 1:
        native['native_mips'] = [p['file'] for p in parts[1:]]
    return native


def chain(value):
    """Level files of a replay resource: a mip chain is a list, a single level a path."""
    return value if isinstance(value, list) else [value]


def joined(bundle, native):
    return b''.join((bundle/name).read_bytes() for name in [native['native']]+native.get('native_mips', []))


def compare(actual, expected):
    if len(actual) != len(expected):
        return dict(extent_match=False)
    diff = [abs(a-b) for a, b in zip(actual, expected)]
    return dict(extent_match=True, different_bytes=sum(d != 0 for d in diff), maximum_absolute_error=max(diff, default=0),
                channels=portable['pixel_error_metrics'](actual, expected)['channels'])


def run(bundle, executable, output, sampling_profile, blend_profile, interpolation_profile, half_contraction='none', quad_layout='2x2'):
    for name, digest in json.loads((bundle/'files.json').read_text()).items():
        if Path(name).is_absolute() or '..' in Path(name).parts or sha(bundle/name) != digest:
            raise ValueError('bundle integrity')
    manifest = json.loads((bundle/'manifest.json').read_text())
    output.mkdir(parents=True, exist_ok=False)
    resources, steps, final, ok = {s['resource']: bundle/s['input'] for s in manifest['seeds']}, [], None, True
    for item in manifest['plan']:
        if item['kind'] == 'render':
            passed = portable['execute'](bundle/item['bundle'], executable, output/item['bundle'], resources,
                                         sampling_profile, blend_profile, interpolation_profile)
            report = json.loads((output/item['bundle']/'results.json').read_text())
            if not all(r['exit'] == 0 for r in report['runs']):
                ok = False; steps.append(dict(item, executed=False)); break
            case = json.loads((bundle/item['bundle']/'manifest.json').read_text())
            final = output/item['bundle']/(case['cases'][-1]['id']+'.bgra'); resources[item['resource']] = final
            steps.append(dict(kind='render', encoder=item['encoder'], native_snapshot_match=passed,
                              different_defined_bytes=report['different_defined_bytes']))
            continue
        case = json.loads(json.dumps(item['case'])); case['sampling_profile'] = sampling_profile; case['half_contraction'] = half_contraction; case['quad_layout'] = quad_layout
        for image in case['textures']+case['storage_images']:
            if image['resource'] in resources:
                levels = [os.path.relpath(level, bundle) for level in chain(resources[image['resource']])]
            else:
                levels = chain(image['initial'])
            if len(levels) != image.get('levels', 1):
                raise ValueError('kernel input level count')
            image['input'] = levels[0]
            if len(levels) > 1:
                image['mip_inputs'] = levels[1:]
        if 'implicit_tile' in case:
            attachment = case['implicit_tile']['attachment']
            half = output/f"{case['id']}-attachment.rgba16"; half.write_bytes(unorm8_to_half(resources[attachment['resource']].read_bytes()))
            attachment['input'] = os.path.relpath(half, bundle)
        spec = output/(case['id']+'.json'); spec.write_text(json.dumps(case, indent=2)+'\n')
        target = output/(case['id']+'.out')
        result = subprocess.run([str(executable), str(bundle), str(spec), str(target)], capture_output=True, timeout=120,
                                env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
        (output/(case['id']+'.stderr')).write_bytes(result.stderr)
        if result.returncode:
            ok = False; steps.append(dict(kind='kernel', dispatch=item['dispatch'], exit=result.returncode)); break
        data, offset = target.read_bytes(), 0
        for w in case['storage_images']:
            # Levels follow each other, level 0 first; the joined file is the epoch comparison.
            start, levels = offset, []
            for level, (width, height) in enumerate(level_extents(w)):
                size = width*height*4; path = output/f"{case['id']}-resource-{w['resource']}-l{level}.bgra"
                path.write_bytes(data[offset:offset+size]); offset += size; levels.append(path)
            joined_path = output/f"{case['id']}-resource-{w['resource']}.bgra"
            if len(levels) == 1:
                levels[0].rename(joined_path); resources[w['resource']] = joined_path
            else:
                joined_path.write_bytes(data[start:offset]); resources[w['resource']] = levels
        if offset != len(data):
            raise ValueError('kernel output extent')
        steps.append(dict(kind='kernel', dispatch=item['dispatch'], entry=case['entry'], exit=0))
    kernel_outputs = []
    for native in manifest['native_kernel_outputs']:
        produced = resources.get(native['resource'])
        if produced is None:
            continue
        kernel_outputs.append(dict(native, **compare(b''.join(p.read_bytes() for p in chain(produced)), joined(bundle, native))))
    epochs = []
    for epoch in manifest.get('kernel_epochs', []):
        produced = output/f"dispatch-{epoch['dispatch']}-resource-{epoch['resource']}.bgra"
        if produced.exists():
            epochs.append(dict(epoch, **compare(produced.read_bytes(), joined(bundle, epoch))))
    final_compare = compare(final.read_bytes(), (bundle/manifest['expected']).read_bytes()) if final and ok else dict(extent_match=False)
    report = dict(schema=1, scene=manifest['scene'], executed=ok, sampling_profile=sampling_profile, blend_profile=blend_profile,
                  interpolation_profile=interpolation_profile, kernel_half_contraction=half_contraction, kernel_quad_layout=quad_layout, executable_sha256=sha(executable), bundle_sha256=sha(bundle/'files.json'),
                  steps=steps, kernel_outputs=kernel_outputs, kernel_epochs=epochs, final=final_compare,
                  exact=ok and final_compare.get('different_bytes') == 0 and all(k['different_bytes'] == 0 for k in kernel_outputs),
                  n3_acceptance='incomplete')
    (output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(dict(scene=report['scene'], executed=ok, exact=report['exact'], final_different_bytes=final_compare.get('different_bytes'),
                          kernel_outputs=[(k['resource'], k.get('different_bytes'), k.get('maximum_absolute_error')) for k in kernel_outputs])))
    return report['exact']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    make = sub.add_parser('export')
    for key in ('capture', 'corpus', 'matrix', 'output'):
        make.add_argument('--'+key, type=Path, required=True)
    make.add_argument('--scene', required=True)
    go = sub.add_parser('run')
    for key in ('bundle', 'executable', 'output'):
        go.add_argument('--'+key, type=Path, required=True)
    go.add_argument('--sampling-profile', default='hardware')
    go.add_argument('--blend-profile', default='hardware')
    go.add_argument('--interpolation-profile', default='hardware')
    go.add_argument('--kernel-half-contraction', choices=('none', 'fma'), default='none')
    go.add_argument('--kernel-quad-layout', choices=('2x2', 'linear'), default='2x2', help='Apple 2D quadgroups are 2x2 blocks')
    args = parser.parse_args()
    if args.command == 'export':
        export(args.capture.resolve(), args.corpus.resolve(), args.matrix.resolve(), args.output.resolve(), args.scene)
        return 0
    return 0 if run(args.bundle.resolve(), args.executable.resolve(), args.output.resolve(), args.sampling_profile,
                    args.blend_profile, args.interpolation_profile, args.kernel_half_contraction, args.kernel_quad_layout) else 1


if __name__ == '__main__':
    raise SystemExit(main())
