#!/usr/bin/env python3
"""Build/run the isolated CARenderer collector and verify its native output artifacts."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def validate_draws(captured, root):
    draws = captured.get('draws', [])
    if not draws:
        raise ValueError('no draw calls observed')
    ids = {p['id'] for p in captured['pipelines']}
    snapshot_count = 0
    for expected_id, draw in enumerate(draws):
        if draw['id'] != expected_id or draw['pipeline_id'] not in ids:
            raise ValueError('draw identity/pipeline link missing')
        if draw.get('replay_complete') is not False:
            raise ValueError('collector cannot declare replay completion')
        resources = [v for stage in draw['buffers'] for v in stage.values()]
        if 'index_buffer' in draw:
            resources.append(draw['index_buffer'])
        for binding in resources:
            if 'file' in binding:
                name = binding['file']
                if Path(name).name != name or (root/name).stat().st_size != binding['bytes']:
                    raise ValueError('draw snapshot path/extent mismatch')
                snapshot_count += 1
            elif not ('capture_gap' in binding or binding.get('unbound')):
                raise ValueError('resource has neither snapshot nor explicit gap')
    return {'draws': len(draws), 'buffer_snapshots': snapshot_count,
            'replay_complete': False}


def validate_buffer_identities(captured):
    buffers={b['id']:b for b in captured.get('buffers',[])}
    if len(buffers)!=len(captured.get('buffers',[])) or set(buffers)!=set(range(len(buffers))):
        raise ValueError('buffer identity catalog')
    textures=0;bindings=0
    for texture in captured['textures']:
        if 'buffer_id' not in texture:continue
        if texture['buffer_id'] not in buffers:raise ValueError('texture backing buffer identity')
        buffer=buffers[texture['buffer_id']];offset=texture['buffer_offset'];pitch=texture['buffer_bytes_per_row']
        if offset<0 or offset>buffer['length'] or pitch<=0:raise ValueError('texture backing buffer geometry')
        bpp={80:4,115:8}.get(texture['format'])
        if bpp and texture['depth']==1 and texture['array_length']==1 and texture['mips']==1:
            row=texture['width']*bpp
            if pitch<row or offset+(texture['height']-1)*pitch+row>buffer['length']:
                raise ValueError('texture backing buffer extent')
        textures+=1
    for draw in captured['draws']:
        resources=[b for stage in draw.get('buffers',[]) for b in stage.values()]
        if 'index_buffer' in draw:resources.append(draw['index_buffer'])
        for binding in resources:
            if 'buffer_id' not in binding:
                if captured.get('schema',0)>=6 and binding.get('origin')=='CPU-visible buffer at encoding time':
                    raise ValueError('missing draw buffer identity')
                continue
            if binding['buffer_id'] not in buffers:raise ValueError('draw buffer identity')
            if 'file' in binding:
                offset=binding['original_offset']
                if offset<0 or offset+binding['bytes']!=buffers[binding['buffer_id']]['length']:
                    raise ValueError('draw buffer snapshot extent')
            bindings+=1
    return dict(buffer_identities=len(buffers),buffer_backed_textures=textures,identified_buffer_bindings=bindings)


def validate_resources(captured):
    buffer_inventory=validate_buffer_identities(captured)
    records = captured['textures']
    catalog = {t['id']: t for t in records}
    if set(catalog) != set(range(len(records))):
        raise ValueError('texture identity catalog')
    def root(identity):
        seen = set()
        while True:
            if identity in seen or identity not in catalog:
                raise ValueError('texture parent identity/cycle')
            seen.add(identity)
            if 'parent_id' not in catalog[identity]:
                if captured.get('schema',0)>=7:return alias_key(catalog,identity)
                return identity
            identity = catalog[identity]['parent_id']
    for identity in catalog:
        root(identity)
    prior_writes = {}; links = []; external = set(); sampler_count = 0
    required = {'min_filter', 'mag_filter', 'mip_filter', 's_address', 't_address',
                'r_address', 'normalized', 'lod_min', 'lod_max', 'anisotropy', 'compare', 'border'}
    for draw in captured['draws']:
        for stage in draw['textures']:
            for slot, texture in stage.items():
                if texture.get('unbound'):
                    continue
                identity = texture['resource_id']; backing = root(identity)
                if backing in prior_writes:
                    links.append({'draw': draw['id'], 'texture': identity, 'slot': slot,
                                  'prior_color_writer': prior_writes[backing]})
                else:
                    external.add(identity)
        for stage in draw['samplers']:
            for sampler in stage.values():
                if sampler.get('unbound') or 'capture_gap' in sampler:
                    continue
                if not required <= sampler.keys():
                    raise ValueError('incomplete sampler descriptor')
                if ('bound_lod_min' in sampler) != ('bound_lod_max' in sampler):
                    raise ValueError('incomplete sampler LOD binding')
                sampler_count += 1
        for attachment in draw['attachments']:
            prior_writes[root(attachment['texture']['resource_id'])] = draw['id']
    return {**buffer_inventory, 'texture_identities': len(catalog), 'sampler_bindings': sampler_count,
            'observed_prior_color_writers': links, 'no_observed_prior_color_writer': sorted(external),
            'texture_contents_complete': False}


def texture_root(catalog,identity):
    seen=set()
    while True:
        if identity in seen or identity not in catalog:raise ValueError('texture parent identity/cycle')
        seen.add(identity);record=catalog[identity]
        if 'parent_id' not in record:return record
        identity=record['parent_id']


def alias_key(catalog,identity):
    record=texture_root(catalog,identity)
    return ('buffer',record['buffer_id']) if 'buffer_id' in record else ('texture',record['id'])


def read_only_aliases(captured,linked,identity):
    catalog={t['id']:t for t in captured['textures']};root=texture_root(catalog,identity)
    key=alias_key(catalog,identity);buffer_id=root.get('buffer_id');seen=False
    if root.get('heap_backed') or (buffer_id is not None and captured['buffers'][buffer_id]['heap_backed']):return False
    def reflected(pipeline,stage,slot,kind):
        bindings=pipeline.get('bindings',[[],[]])[stage]
        matches=[b for b in bindings if b['type']==kind and b['index']<=int(slot)<b['index']+max(1,b.get('array_length',1))]
        return pipeline.get('binding_reflection_observed',False) and bool(matches) and all(not b['used'] or b['access']==0 for b in matches)
    for draw in linked:
        pipeline=captured['pipelines'][draw['pipeline_id']]
        for stage,bindings in enumerate(draw['textures']):
            for slot,bound in bindings.items():
                if bound.get('unbound') or alias_key(catalog,bound['resource_id'])!=key:continue
                seen=True
                if (buffer_id is not None or catalog[bound['resource_id']]['usage']&2) and not reflected(pipeline,stage,slot,2):return False
        if buffer_id is not None:
            for stage,bindings in enumerate(draw['buffers']):
                for slot,bound in bindings.items():
                    if 'capture_gap' in bound and 'buffer_id' not in bound:return False
                    if bound.get('buffer_id')==buffer_id and not reflected(pipeline,stage,slot,0):return False
    return seen


def validate_snapshots(captured, root):
    validate_buffer_identities(captured)
    catalog = {t['id']: t for t in captured['textures']}
    draws = {d['id']: d for d in captured['draws']}
    def backing(identity):
        if captured.get('schema',0)>=7:return alias_key(catalog,identity)
        return texture_root(catalog,identity)['id']
    snapshots = {}; planes = 0; input_records = 0; explicit_gaps = 0
    for record in captured['texture_snapshots']:
        key = (record['encoder'], record['resource_id'])
        if key in snapshots or record['resource_id'] not in catalog:
            raise ValueError('snapshot identity collision/missing texture')
        snapshots[key] = record
        linked = [d for d in draws.values() if d['encoder_id'] == record['encoder']]
        if not linked or record['draw_ids'] != [d['id'] for d in linked]:
            raise ValueError('snapshot draw/encoder links')
        written = {backing(a['texture']['resource_id']) for d in linked for a in d['attachments']}
        sampled = {t['resource_id'] for d in linked for stage in d['textures'] for t in stage.values() if not t.get('unbound')}
        texture = catalog[record['resource_id']]
        read_only = not (texture['usage'] & 2)
        if captured.get('schema',0)>=7:
            read_only=read_only_aliases(captured,linked,record['resource_id'])
            if record['read_only_binding_proof']!=read_only:raise ValueError('snapshot alias proof contradicts reflection')
        elif 'read_only_binding_proof' in record:
            seen = False; proof = 'buffer_backing_gap' not in texture
            for draw in linked:
                pipeline = captured['pipelines'][draw['pipeline_id']]
                for stage_index, stage in enumerate(draw['textures']):
                    for slot, bound in stage.items():
                        if bound.get('unbound') or backing(bound['resource_id']) != backing(record['resource_id']):
                            continue
                        seen = True
                        bindings = pipeline.get('bindings', [[], []])[stage_index]
                        matches = [b for b in bindings if b['type']==2 and b['index'] <= int(slot) < b['index']+max(1,b.get('array_length',1))]
                        proof = proof and pipeline.get('binding_reflection_observed', False) and bool(matches) and all(not b['used'] or b['access']==0 for b in matches)
            binding_proof = bool(seen and proof)
            if record['read_only_binding_proof'] != binding_proof:
                raise ValueError('snapshot read-only binding proof contradicts reflection')
            read_only = (read_only or binding_proof) and 'buffer_backing_gap' not in texture
        safe = record['resource_id'] in sampled and backing(record['resource_id']) not in written and read_only
        if record['input_equivalent'] != safe:
            raise ValueError('snapshot input equivalence contradicts resource usage')
        if 'capture_gap' in record:
            explicit_gaps += 1
            continue
        expected = {(slice_, level) for slice_ in range(texture['array_length']) for level in range(texture['mips'])}
        actual = [(p['slice'], p['level']) for p in record['levels']]
        if len(actual) != len(expected) or set(actual) != expected:
            raise ValueError('snapshot subresource coverage')
        bpp = {80:4, 115:8}[texture['format']]
        for part in record['levels']:
            width=max(1,texture['width'] >> part['level']);height=max(1,texture['height'] >> part['level'])
            if not part['complete'] or (part['width'],part['height'],part['row_bytes'],part['bytes']) != (width,height,width*bpp,width*height*bpp):
                raise ValueError('snapshot completion/geometry')
            path=Path(part['file'])
            if path.name!=part['file'] or (root/path).stat().st_size!=part['bytes']:
                raise ValueError('snapshot file extent')
            planes += 1
        input_records += safe
    for draw in draws.values():
        ids={a['texture']['resource_id'] for a in draw['attachments']}
        ids.update(t['resource_id'] for stage in draw['textures'] for t in stage.values() if not t.get('unbound'))
        if any((draw['encoder_id'], identity) not in snapshots for identity in ids):
            raise ValueError('missing encoder resource snapshot')
    final_frames = []
    for frame in captured['frames']:
        last = [d for d in draws.values() if d['scene']==frame['scene']][-1]
        primary=next(a for a in last['attachments'] if a['index']==0)
        record=snapshots[(last['encoder_id'],primary['texture']['resource_id'])]
        part=next(p for p in record['levels'] if p['slice']==primary['slice'] and p['level']==primary['level'])
        if (root/part['file']).read_bytes() != (root/frame['file']).read_bytes():
            raise ValueError('final attachment snapshot differs from native frame')
        final_frames.append(frame['scene'])
    return {'records':len(snapshots), 'complete_planes':planes, 'read_only_input_records':input_records,
            'explicit_snapshot_gaps':explicit_gaps, 'final_attachment_matches':final_frames}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe-library', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--color-transitions', action='store_true', help='capture offscreen sRGB / Display P3 / sRGB outputs')
    mode.add_argument('--blur', action='store_true', help='capture Core Animation Gaussian layer and background blur')
    mode.add_argument('--kernel-scenes', action='store_true', help='capture blur radius bands, a backdrop layer and variable blur')
    mode.add_argument('--perspective-mixed', action='store_true', help='capture perspective with an unrotated sibling layer')
    mode.add_argument('--display-transitions', action='store_true',
                      help='switch the main display to a mode of another backing scale and back (#105 N3.5); GUI session only')
    parser.add_argument('--target', help='cross-build the collector, e.g. x86_64-apple-macos14.4 (the Surface plugin kit)')
    split = parser.add_mutually_exclusive_group()
    split.add_argument('--build-only', action='store_true', help='build OUTPUT/capture-ca and stop (run it on another machine)')
    split.add_argument('--validate', action='store_true', help='validate OUTPUT/capture, copied back from the machine that ran it')
    args = parser.parse_args()
    root = args.output.resolve()
    source = Path(__file__).with_suffix('.m').resolve()
    executable = root/'capture-ca'
    if args.validate:
        if not (root/'capture/capture.json').is_file():
            raise SystemExit(f'{root}/capture/capture.json is missing')
    else:
        root.mkdir(parents=True, exist_ok=False)
    build = (['xcrun', 'clang', '-target', args.target] if args.target else ['/usr/bin/clang']) + ['-fno-objc-arc', '-fblocks']
    for framework in ('Foundation', 'Metal', 'QuartzCore', 'CoreGraphics', 'ImageIO'):
        build += ['-framework', framework]
    build += [str(source), '-o', str(executable)]
    run = [str(executable), str(args.probe_library.resolve()), str(root/'capture')]
    if args.color_transitions:
        run.append('--color-transitions')
    if args.blur:
        run.append('--blur')
    if args.kernel_scenes:
        run.append('--kernel-scenes')
    if args.perspective_mixed:
        run.append('--perspective-mixed')
    if args.display_transitions:
        run.append('--display-transitions')
    commands = json.loads((root/'commands.json').read_text()) if args.validate and (root/'commands.json').is_file() else []
    for i, argv in enumerate(() if args.validate else (build,) if args.build_only else (build, run)):
        with (root/f'{i}.log').open('wb') as log:
            result = subprocess.run(argv, stdout=log, stderr=subprocess.STDOUT, timeout=120)
        commands.append({'argv': argv, 'exit': result.returncode})
        (root/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
        if result.returncode:
            raise RuntimeError(f'collector failed, see {root}/{i}.log')
    if args.build_only:
        subprocess.run(['codesign', '--force', '--sign', '-', str(executable)], check=True, capture_output=True)
        print(json.dumps({'collector': str(executable), 'sha256': sha(executable), 'run': run[1:]}))
        return
    captured = json.loads((root/'capture/capture.json').read_text())
    expected_scenes = (['display-start','display-switched','display-return'] if args.display_transitions else
                       ['color-srgb-start','color-display-p3','color-srgb-return'] if args.color_transitions else
                       ['solid','blur-filter','blur-background'] if args.blur else
                       ['solid','blur-radii','backdrop','variable-blur'] if args.kernel_scenes else
                       ['solid','perspective','perspective-mixed'] if args.perspective_mixed else
                       ['solid','rounded-shadow','gradient-text','transformed','scroll-start','scroll-end','animation-start','animation-mid','animation-end','text-scale-1x','text-scale-2x','perspective'])
    if [f['scene'] for f in captured['frames']] != expected_scenes or not captured['pipelines']:
        raise ValueError('missing expected native capture records')
    if args.display_transitions:
        modes = [f.get('display', {}).get('mode') for f in captured['frames']]
        if None in modes or modes[0] != modes[2] or modes[1] == modes[0]:
            raise ValueError('display transition frames do not record start, switched and returned modes')
    if any('created' in p and not p['created'] for p in captured['pipelines']+captured['compute_pipelines']):
        raise ValueError('capture includes failed pipeline creation')
    # A record without 'created' was still inside its hook when capture.json was written: Core Animation asks for
    # its specialised fc programs on its own queue after the frame that wanted them has drawn with the generic one
    # (#362 run Z1 spirv perspective-mixed 2: PBGRABsovXb_Xh, bound by no draw, created in the plugin's log after the
    # JSON). Collectors that settle pipeline creation before writing (capture_ca.m CREATION_QUIET_US) leave none; an
    # older capture passes only when no draw or dispatch used such a pipeline.
    unfinished = {p['id'] for p in captured['pipelines'] if 'created' not in p}
    unfinished_kernels = {p['id'] for p in captured['compute_pipelines'] if 'created' not in p}
    if any(d['pipeline_id'] in unfinished for d in captured['draws']) or \
            any(d['pipeline_id'] in unfinished_kernels for d in captured['compute_dispatches']):
        raise ValueError('a draw or dispatch used a pipeline whose creation had not finished')
    unfinished_labels = sorted(p.get('label') or str(p['id']) for p in captured['pipelines']+captured['compute_pipelines']
                               if 'created' not in p)
    if captured['uncaptured_pipeline_calls']:
        raise ValueError('pipelines created through entry points the collector does not record')
    kernel_ids = {p['id'] for p in captured['compute_pipelines']}
    if any(d['pipeline_id'] not in kernel_ids for d in captured['compute_dispatches']):
        raise ValueError('compute/tile dispatch without a recorded pipeline')
    for dispatch in captured['compute_dispatches']:
        if dispatch['bindings']['unrecorded_bindings']:
            raise ValueError('dispatch used binding entry points the collector does not record')
        for binding in dispatch['bindings']['buffers'].values():
            if 'file' in binding:
                if Path(binding['file']).name != binding['file'] or (root/'capture'/binding['file']).stat().st_size != binding['bytes']:
                    raise ValueError('dispatch snapshot path/extent mismatch')
            elif not ('capture_gap' in binding or binding.get('unbound')):
                raise ValueError('dispatch buffer has neither snapshot nor explicit gap')
    if args.display_transitions:
        # No solid scene: the box is drawn at opacity 0.9 in the display's own colour space, so its bytes are the
        # display profile's red, not sRGB red. The returned mode must reproduce the start frame exactly and the
        # switched backing scale must change the text's pixels but no alpha.
        start, switched, returned = ((root/'capture'/(n+'.bgra')).read_bytes() for n in ('display-start', 'display-switched', 'display-return'))
        box = start[(60*256+80)*4:(60*256+80)*4+4]
        if len(start) != 256*128*4 or start[:4] != bytes([0, 0, 0, 255]) or box[3] != 255 or box[2] <= max(box[0], box[1]):
            raise ValueError('display-start sentinel pixels: black background, opaque red-dominant box')
        if returned != start or switched == start or switched[3::4] != start[3::4]:
            raise ValueError('display transition must restore the start frame and change only colour bytes in the switched mode')
    else:
        pixels = (root/'capture'/('color-srgb-start.bgra' if args.color_transitions else 'solid.bgra')).read_bytes()
        def pixel(x, y):
            return pixels[(y*256+x)*4:(y*256+x+1)*4]
        if len(pixels) != 256*128*4 or pixel(80, 60) != bytes([0, 0, 255, 255]) or pixel(0, 0) != bytes([0, 0, 0, 255]):
            raise ValueError('native solid-scene sentinel pixels differ from their independent expected values')
    if args.color_transitions:
        if [f['output_color_space'] for f in captured['frames']] != ['sRGB','Display P3','sRGB']:
            raise ValueError('output color-space sequence')
        returned = (root/'capture/color-srgb-return.bgra').read_bytes()
        p3 = (root/'capture/color-display-p3.bgra').read_bytes()
        if pixels != returned or len(p3) != len(pixels) or p3 == pixels or p3[3::4] != pixels[3::4]:
            raise ValueError('color transition must change RGB, preserve alpha and restore original sRGB bytes')
    if args.blur or args.kernel_scenes:
        for name in (('blur-filter', 'blur-background') if args.blur else ('blur-radii', 'backdrop', 'variable-blur')):
            if (root/'capture'/(name+'.bgra')).read_bytes() == pixels:
                raise ValueError(name+' frame equals the unblurred solid scene')
            # Apple GPUs blur with tile kernels (tile_downsample_4 on the M1 Max). A device without tile
            # shading (the plugin: no newRenderPipelineStateWithTileDescriptor, so no compute or tile
            # pipeline is ever created) gets Core Animation's render-pass blur: downsample and
            # narrow_blur draws into smaller offscreen targets, then a composite into the frame.
            offscreen = any(d['scene'] == name and tuple(d['render_target_size']) != (256, 128) for d in captured['draws'])
            if not offscreen and not any(d['scene'] == name for d in captured['compute_dispatches']):
                raise ValueError(name+' recorded neither a compute/tile dispatch nor an offscreen render pass')
    draw_report = validate_draws(captured, root/'capture')
    resource_report = validate_resources(captured)
    snapshot_report = validate_snapshots(captured, root/'capture')
    if not captured['resource_hook_probe']['pass']:
        raise ValueError('resource hook probe failed')
    hashes = {p.name: sha(p) for p in sorted((root/'capture').iterdir()) if p.is_file()}
    report = {'schema': 1, 'capture_pass': True, 'n3_acceptance': 'incomplete', 'commands': commands,
              'source_sha256': sha(source), 'draw_source_sha256': sha(source.with_name('capture_draws.h')), 'compute_source_sha256': sha(source.with_name('capture_compute.h')), 'resource_source_sha256': sha(source.with_name('capture_resources.h')), 'snapshot_source_sha256': sha(source.with_name('capture_snapshots.h')), 'executable_sha256': sha(executable),
              'probe_library_sha256': sha(args.probe_library), 'shader_route': captured.get('shader_route'), 'missing_hooks': captured.get('missing_hooks', []), 'artifacts': hashes,
              'draws': draw_report, 'resources': resource_report, 'snapshots': snapshot_report, 'pipelines': len(captured['pipelines']), 'frames': len(captured['frames']),
              'compute_pipelines': len(captured['compute_pipelines']), 'compute_dispatches': len(captured['compute_dispatches']),
              'unfinished_unbound': unfinished_labels, 'creation_settle_ms': captured.get('creation_settle_ms'),
              'oracle': ('display transitions: black/red-dominant sentinels; returned mode reproduces the start frame exactly; switched scale changes colour bytes only; frames are native references' if args.display_transitions else 'sRGB red/black sentinels; exact sRGB return; P3 differs with unchanged alpha; P3 RGB is a native reference' if args.color_transitions else 'solid scene: red interior and opaque black background; other images are native references'),
              'limitations': captured['limitations']}
    (root/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'pipelines': report['pipelines'], 'compute_pipelines': report['compute_pipelines'],
                      'compute_dispatches': report['compute_dispatches'], 'frames': report['frames'], 'capture_pass': True,
                      'unfinished_unbound': report['unfinished_unbound'], 'creation_settle_ms': report['creation_settle_ms'], **draw_report}))


if __name__ == '__main__':
    main()
