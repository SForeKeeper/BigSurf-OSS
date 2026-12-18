#!/usr/bin/env python3
"""Kit artifact checks of the frontend library and the patched ICD (#105 N6.2), on the build Mac, offscreen.

  python3 -I userspace/SurfinAir/kit/kit_check.py --userland build/xe-userland-NNN --output DIR \
      [--host-frontend build/.../libbigsurf_air2nir.dylib] [--tsan-frontend DYLIB] [--threads 8] [--rounds 5]

Inputs: every recipe of the Surface capture (corpus/recipe_census.py's reading of recipes/ and spool/, AIR from the
copied libraries) and the QuartzCore differential inputs JSON. Render stages
are compiled with BSN_OPT_SAFE_ALIGN, as the plugin will.

  compile   bsn-kit (x86_64, Rosetta) compiles every input once with the userland's libbigsurf_air2nir.dylib
  host      the same with the arm64 host build (--host-frontend); containers compared byte for byte outside the
            mesa_build_id field, which names each library's own Mesa build
  threads   --rounds - 1 further rounds of every input on --threads threads, each result compared with the first
            (x86_64; and arm64 under ThreadSanitizer with --tsan-frontend)
  anv       with the staged libintel_noop_drm_shim.dylib and INTEL_STUB_GPU_PLATFORM=lnl, ANV creates one pipeline per
            container (fragment containers after a SPIR-V vertex stage writing each varying location); run twice with
            one VkPipelineCache file and the disk cache off: the first run must have no hit, the second only hits
  refuse    one container as is, with another build id and with a changed NIR byte

results.json records every row; the summary goes to stdout. Nothing is drawn and nothing touches the Surface.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
COMPILER = HERE.parent
ROOT = COMPILER.parents[1]
CENSUS = runpy.run_path(str(COMPILER / 'corpus/recipe_census.py'), run_name='recipe_census')
BSN_OPT_SAFE_ALIGN = 1
BUILD_ID = slice(16, 80)            # bsn_container_header.mesa_build_id


def sha(data):
    return hashlib.sha256(data).hexdigest()


def build_kit(userland, output, arch, sanitize=None, cc=None):
    """bsn-kit for arch; a sanitizer build uses the compiler (and so the runtime) the sanitized library was built with."""
    exe = output / f'bsn-kit-{arch}{"-" + sanitize if sanitize else ""}'
    sdk = subprocess.run(['xcrun', '--show-sdk-path'], capture_output=True, text=True, check=True).stdout.strip()
    argv = [*([cc, '-isysroot', sdk] if cc else ['xcrun', 'clang']), '-arch', arch, '-std=c11', '-O1', '-g', '-Wall', '-Werror',
            f'-I{userland / "src/mesa/include"}', f'-I{COMPILER / "frontend"}', str(HERE / 'bsn_kit.c'), '-o', str(exe)]
    if sanitize:
        argv.append(f'-fsanitize={sanitize}')
    subprocess.run(argv, check=True)
    return exe


def inputs(capture, quartzcore, work):
    """(id, stage, entry, AIR path, constants text) for every recipe and QuartzCore input."""
    rows, cache = [], {}
    seen = set()
    (work / 'air').mkdir(parents=True, exist_ok=True)
    for folder in ('recipes', 'spool'):
        for path in sorted((capture / folder).glob('*.json')):
            if path.stem in seen:
                continue
            seen.add(path.stem)
            recipe = json.loads(path.read_text())
            function, error = CENSUS['load_function'](capture / 'libs', recipe, cache)
            if error:
                raise SystemExit(f'{path.name}: {error}')
            air = work / 'air' / (recipe['bitcode_sha256'] + '.air')
            air.write_bytes(function['blob'])
            rows.append(('recipe-' + path.stem, recipe['stage'], recipe['entry'], air, recipe['constants']))
    for item in json.loads(quartzcore.read_text()):
        rows.append((item['id'], item['stage'], item['entry'], Path(item['air']), item['constants']))
    return rows


def write_manifest(rows, path):
    lines = []
    for id_, stage, entry, air, constants in rows:
        text = ','.join(f'{i}:{t}:{h}' for i, t, h in constants) or '-'
        flags = BSN_OPT_SAFE_ALIGN if stage in ('vertex', 'fragment') else 0
        lines.append('\t'.join([id_, stage, entry, str(air), text, str(flags)]))
    path.write_text('\n'.join(lines) + '\n')


def run_json(argv, env=None, check=True):
    result = subprocess.run([str(a) for a in argv], capture_output=True, text=True, env=env)
    lines = [json.loads(l) for l in result.stdout.splitlines() if l.startswith('{')]
    if check and result.returncode not in (0, 1) or not lines or 'summary' not in lines[-1]:
        raise SystemExit(f'{argv[0]} {argv[1]}: exit {result.returncode}\n{result.stderr[-3000:]}')
    return result.returncode, lines, result.stderr


def compile_run(kit, frontend, manifest, out, threads=1, rounds=1, env=None):
    out.mkdir(parents=True, exist_ok=True)
    return run_json([kit, 'compile', frontend, manifest, out, threads, rounds], env=env)


def compare(rows, a, b):
    """Byte comparison of two compile outputs outside the build id field."""
    same, differing, refusals = 0, [], []
    for id_, *_ in rows:
        pa, pb = a / f'{id_}.bsn', b / f'{id_}.bsn'
        if not pa.exists() or not pb.exists():
            refusals.append({'id': id_, 'a': pa.exists(), 'b': pb.exists()})
            continue
        x, y = bytearray(pa.read_bytes()), bytearray(pb.read_bytes())
        x[BUILD_ID], y[BUILD_ID] = bytes(64), bytes(64)
        if x == y:
            same += 1
        else:
            first = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
            differing.append({'id': id_, 'bytes': [len(x), len(y)], 'first_difference': first})
    return {'same': same, 'differing': differing, 'missing': refusals}


def vertex_spirv(kit, container, work, cache):
    """A SPIR-V vertex stage writing vec4 zero to every location the fragment container reads."""
    _, lines, _ = run_json([kit, 'varyings', container])
    varyings = lines[-1]['varyings']
    locations = {}
    for v in varyings:
        locations[v['location']] = locations.get(v['location'], False) or bool(v['flat'])
    key = json.dumps(sorted(locations.items()))
    if key in cache:
        return cache[key]
    body = ['#version 450']
    for loc, flat in sorted(locations.items()):
        body.append(f'layout(location = {loc}) {"flat " if flat else ""}out vec4 o{loc};')
    body.append('void main() {\n  gl_Position = vec4(0.0);')
    body += [f'  o{loc} = vec4(0.0);' for loc in sorted(locations)]
    body.append('}')
    name = sha(key.encode())[:16]
    src, spv = work / f'vs-{name}.vert', work / f'vs-{name}.spv'
    src.write_text('\n'.join(body) + '\n')
    subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.2', '-o', str(spv), str(src)], check=True,
                   capture_output=True)
    cache[key] = spv
    return spv


def anv_env(userland, home):
    lib = userland / 'stage/lib'
    return {'PATH': '/usr/bin:/bin', 'HOME': str(home), 'TMPDIR': str(home), 'MESA_SHADER_CACHE_DISABLE': 'true',
            'DYLD_LIBRARY_PATH': str(lib), 'DYLD_INSERT_LIBRARIES': str(lib / 'libintel_noop_drm_shim.dylib'),
            'INTEL_STUB_GPU_PLATFORM': 'lnl'}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--userland', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--capture', type=Path, required=True, help='Surface capture directory (recipes/, spool/, libs/)')
    p.add_argument('--quartzcore', type=Path, required=True, help='QuartzCore differential inputs JSON')
    p.add_argument('--host-frontend', type=Path, help='arm64 host build of libbigsurf_air2nir.dylib')
    p.add_argument('--tsan-frontend', type=Path, help='arm64 ThreadSanitizer build of libbigsurf_air2nir.dylib')
    p.add_argument('--tsan-cc', default='/opt/homebrew/opt/llvm/bin/clang', help='the compiler of --tsan-frontend')
    p.add_argument('--threads', type=int, default=8)
    p.add_argument('--rounds', type=int, default=5)
    a = p.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    userland = a.userland.resolve()
    frontend = userland / 'stage/lib/libbigsurf_air2nir.dylib'
    icd = userland / 'stage/lib/libvulkan_intel.dylib'
    rows = inputs(a.capture.resolve(), a.quartzcore.resolve(), out)
    manifest = out / 'manifest.tsv'
    write_manifest(rows, manifest)
    kit = build_kit(userland, out, 'x86_64')
    results = {'userland': str(userland), 'frontend_sha256': sha(frontend.read_bytes()),
               'icd_sha256': sha(icd.read_bytes()), 'inputs': len(rows)}
    # compile
    _, lines, _ = compile_run(kit, frontend, manifest, out / 'x86_64')
    results['compile'] = lines[-1]
    results['compile_rows'] = lines[:-1]
    print('compile x86_64:', json.dumps(lines[-1]))
    # host
    if a.host_frontend:
        host_kit = build_kit(userland, out, 'arm64')
        _, hl, _ = compile_run(host_kit, a.host_frontend.resolve(), manifest, out / 'arm64')
        results['host'] = {'summary': hl[-1], 'compare': compare(rows, out / 'x86_64', out / 'arm64')}
        print('compile arm64:', json.dumps(hl[-1]))
        print('x86_64 vs arm64:', json.dumps({k: (v if k == 'same' else len(v))
                                               for k, v in results['host']['compare'].items()}))
    # threads
    rc, tl, err = compile_run(kit, frontend, manifest, out / 'x86_64-threads', a.threads, a.rounds)
    results['threads'] = {'summary': tl[-1], 'exit': rc, 'stderr': err[-2000:]}
    print('threads x86_64:', json.dumps(tl[-1]))
    if a.tsan_frontend:
        tsan_kit = build_kit(userland, out, 'arm64', 'thread', a.tsan_cc)
        env = dict(os.environ, TSAN_OPTIONS='halt_on_error=0:report_signal_unsafe=0:exitcode=66')
        rc, sl, err = compile_run(tsan_kit, a.tsan_frontend.resolve(), manifest, out / 'arm64-tsan', a.threads,
                                  max(2, a.rounds - 2), env=env)
        reports = err.count('WARNING: ThreadSanitizer')
        (out / 'tsan.log').write_text(err)
        results['tsan'] = {'summary': sl[-1], 'exit': rc, 'reports': reports}
        print('threads arm64 tsan:', json.dumps(sl[-1]), 'tsan reports', reports, 'exit', rc)
    # anv, twice
    containers = sorted((out / 'x86_64').glob('*.bsn'))
    vs_cache, anv_lines = {}, []
    stage_of = {r[0]: r[1] for r in rows}
    for c in containers:
        vs = vertex_spirv(kit, c, out, vs_cache) if stage_of[c.stem] == 'fragment' else '-'
        anv_lines.append('\t'.join([c.stem, str(c), str(vs)]))
    (out / 'anv.tsv').write_text('\n'.join(anv_lines) + '\n')
    # Inputs whose containers are byte-identical (constants that specialize to the same NIR) are one pipeline: in the
    # first run exactly the repeats of an earlier (container, vertex stage) pair may come from the cache.
    seen, repeat = set(), {}
    for line in anv_lines:
        id_, c, vs = line.split('\t')
        key = (sha(Path(c).read_bytes()), vs)
        repeat[id_] = key in seen
        seen.add(key)
    cache_file = out / 'pipeline-cache.bin'
    if cache_file.exists():
        cache_file.unlink()
    results['anv'] = []
    with tempfile.TemporaryDirectory(prefix='bsn-kit-') as home:
        for run in (1, 2):
            rc, al, err = run_json([kit, 'anv', icd, out / 'anv.tsv', cache_file], env=anv_env(userland, home))
            wrong = [r['id'] for r in al[1:-1] if r['cache_hit'] != (repeat[r['id']] if run == 1 else 1)]
            results['anv'].append({'run': run, 'exit': rc, 'device': al[0], 'summary': al[-1], 'rows': al[1:-1],
                                   'distinct': len(seen), 'unexpected_cache_hit_or_miss': wrong,
                                   'stderr': err[-2000:]})
            print(f'anv run {run}:', json.dumps(al[0]), json.dumps(al[-1]), 'distinct', len(seen),
                  'unexpected hit/miss', wrong)
        first = next((c for c in containers if stage_of[c.stem] == 'fragment'), containers[0])
        vs = vertex_spirv(kit, first, out, vs_cache) if stage_of[first.stem] == 'fragment' else '-'
        rc, rl, err = run_json([kit, 'refuse', icd, first, vs], env=anv_env(userland, home))
        results['refuse'] = {'id': first.stem, 'exit': rc, 'summary': rl[-1], 'stderr': err[-2000:]}
        print('refuse:', first.stem, json.dumps(rl[-1]))
    (out / 'results.json').write_text(json.dumps(results, indent=1) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
