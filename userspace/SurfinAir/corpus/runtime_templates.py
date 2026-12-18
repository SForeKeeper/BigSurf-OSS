#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Instantiate locally extracted SkyLight templates for compile coverage.

Generator adapted from air2ir3 tools/templates.py at
55865cc84c1523d48fa469fff693c2164bf9c1b9; license in ../frontend/LICENSE.
The Gaussian weights approximate the upstream structural generator. These are
compile-stress inputs, not captured runtime weights or pixel reference scenes.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import re
import subprocess

def g(x):  # %g
    return '%g' % x

def gaussian(var, coord, swz, radius, horizontal):
    if radius <= 0:
        return f'// Gaussian blur radius:{radius}\n  {var} += tex2D.sample(s, {coord}){swz};\n'
    sigma = max(radius / 2.0, 0.5)
    w = [math.exp(-(i * i) / (2 * sigma * sigma)) for i in range(radius + 1)]
    tot = w[0] + 2 * sum(w[1:])
    w = [x / tot for x in w]
    pairs = []
    i = 1
    while i <= radius:
        a = w[i]; b = w[i + 1] if i + 1 <= radius else 0.0
        off = i + (b / (a + b) if a + b > 0 else 0)
        pairs.append((a + b, off)); i += 2
    trim = len(pairs)
    s = f'// Gaussian blur radius:{radius}\n  // Trim:{trim} * 2 = {2 * trim} taps\n'
    s += f'  {var} += {g(w[0])} * tex2D.sample(s, {coord}){swz};\n'
    for wt, off in pairs:
        for sgn in (1, -1):
            dx, dy = (sgn * off, 0.0) if horizontal else (0.0, sgn * off)
            s += f'  {var} += {g(wt)} * tex2D.sample(s, {coord} + float2({g(dx)}, {g(dy)})){swz};\n'
    return s

def maxfilter(var, coord, swz, radius, horizontal, invert=False):
    if invert:
        s = f'// Max filter radius:{radius}, skipping horizontal.\n  {var} = 1 - tex2D.sample(s, {coord}){swz};\n'
    else:
        s = f'// Max filter radius:{radius}\n  {var} = tex2D.sample(s, {coord}){swz};\n'
    for d in range(1, radius + 1):
        for sgn in (1, -1):
            dx, dy = (sgn * d, 0.0) if horizontal else (0.0, sgn * d)
            if invert:
                wt = 1.0 - d / (radius + 1.0)
                s += f'  {var} = max({var}, 1 - ({g(wt)} * tex2D.sample(s, {coord} + float2({g(dx)}, {g(dy)})){swz}));\n'
            else:
                s += f'  {var} = max({var}, tex2D.sample(s, {coord} + float2({g(dx)}, {g(dy)})){swz});\n'
    return s

def fill(tmpl, parts):
    # replace the i-th "%s" hole with parts[i]
    out = tmpl
    for p in parts:
        k = out.index('%s')
        out = out[:k] + p + out[k + 2:]
    assert '%s' not in out
    return out

def variants(src):
    v = []
    for r in [1, 2, 4, 8, 16, 32, 64, 128]:
        v.append(('HorizontalBackgroundBlur', f'hbb_r{r}', 'HorizontalBackgroundBlur',
                  fill(src[0], [gaussian('color', 'in_frag.tex_coord', '', r, True)]), dict(radius=r)))
        v.append(('VerticalBackgroundBlurComposite', f'vbbc_r{r}', 'VerticalBackgroundBlurComposite',
                  fill(src[4], [gaussian('back', 'blurTexCoord', '', r, False)]), dict(radius=r)))
    for r in [0, 3, 12, 24, 56, 112, 236, 460, 712]:
        for rim in [0, 2, 4]:
            for glow in [0, 2]:
                tag = f'r{r}_rim{rim}_glow{glow}'
                sh = gaussian('shadow_alpha', 'in_frag.tex_coord', '.a', r, True)
                rm = maxfilter('rim_alpha', 'in_frag.tex_coord', '.a', rim, True) if rim else '// no rim'
                gl = maxfilter('glow_alpha', 'in_frag.tex_coord', '.a', glow, True, invert=True) if glow else '// no glow'
                v.append(('ShadowHorizontalBlur', f'shb_{tag}', 'ShadowHorizontalBlur', fill(src[1], [sh, rm, gl]),
                          dict(radius=r, rim=rim, glow=glow)))
                sh = gaussian('shadow_alpha', 'in_frag.tex_coord', '.g', r, False)
                rm = maxfilter('rim_alpha', 'in_frag.tex_coord + offset_vector', '.r', rim, False) if rim else '// no rim'
                gl = maxfilter('glow_alpha', 'in_frag.tex_coord + offset_vector', '.a', glow, False) if glow else '// no glow'
                v.append(('ShadowVerticalBlur', f'svb_{tag}', 'ShadowVerticalBlur', fill(src[2], [sh, rm, gl]),
                          dict(radius=r, rim=rim, glow=glow)))
                v.append(('ShadowVerticalBlurRGBA', f'svbrgba_{tag}', 'ShadowVerticalBlur', fill(src[3], [sh, rm, gl]),
                          dict(radius=r, rim=rim, glow=glow)))
    return v


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--extracted', type=Path, required=True)
    parser.add_argument('--metal-bin', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    extraction = json.loads((args.extracted/'manifest.json').read_text())
    sources, extra = {}, []
    for record in extraction['templates']:
        path = args.extracted/record['file']
        if sha(path) != record['sha256']:
            raise ValueError(f'extracted source integrity: {path}')
        source = path.read_text()
        match = re.search(r'fragment\s+(\w+)\s+(\w+)\s*\(', source)
        if not match:
            raise ValueError(f'unknown template entry: {path}')
        key = match[1], match[2]
        if record['format_holes']:
            if key in sources:
                raise ValueError(f'duplicate template entry: {key}')
            sources[key] = source
        else:
            extra.append(('Embedded', path.stem, match[2], source, {}))
    order = [('float4', 'HorizontalBackgroundBlur'), ('float4', 'ShadowHorizontalBlur'),
             ('float', 'ShadowVerticalBlur'), ('float4', 'ShadowVerticalBlur'),
             ('float4', 'VerticalBackgroundBlurComposite')]
    if set(sources) != set(order):
        raise ValueError('extracted parameterized template set differs from the generator contract')
    jobs = variants([sources[key] for key in order])+extra
    spec = importlib.util.spec_from_file_location('air_corpus', Path(__file__).with_name('corpus.py'))
    corpus = importlib.util.module_from_spec(spec); spec.loader.exec_module(corpus)
    args.output.mkdir(parents=True, exist_ok=False)
    for folder in ('sources', 'libraries', 'air', 'logs'):
        (args.output/folder).mkdir()

    def build(item):
        template, name, entry, source, params = item
        src = args.output/'sources'/(name+'.metal'); src.write_text(source)
        air = args.output/'air'/(name+'.air')
        library = args.output/'libraries'/(name+'.metallib')
        commands = [[str(args.metal_bin/'metal'), '-std=metal3.0', '-mmacosx-version-min=14.4',
                     '-fno-fast-math', '-include', 'metal_stdlib', '-c', str(src), '-o', str(air)],
                    [str(args.metal_bin/'metallib'), str(air), '-o', str(library)]]
        result = {'template': template, 'variant': name, 'entry': entry, 'params': params,
                  'source_sha256': sha(src), 'commands': [], 'functions': []}
        for i, argv in enumerate(commands):
            try:
                run = subprocess.run(argv, capture_output=True, timeout=180)
                code, log = run.returncode, run.stdout+run.stderr
            except subprocess.TimeoutExpired:
                code, log = 124, b'Metal compile timeout'
            (args.output/'logs'/f'{name}-{i}.log').write_bytes(log)
            result['commands'].append({'argv': argv, 'exit': code})
            if code:
                result['pass'] = False
                return result
        for function in corpus.parse_metallib(library.read_bytes()):
            path = args.output/'air'/(name+'-'+function['name']+'.air')
            path.write_bytes(function['blob'])
            result['functions'].append({'name': function['name'], 'stage': function['stage'],
                                        'file': str(path.relative_to(args.output)), 'sha256': sha(path)})
        if entry not in {f['name'] for f in result['functions']}:
            raise ValueError(f'compiled library is missing expected entry: {name}/{entry}')
        result['pass'] = True
        return result

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(build, jobs))
    report = {'schema': 1, 'scope': 'approximate structural template instantiations; compile only',
              'extraction_sha256': sha(args.extracted/'manifest.json'), 'generator_sha256': sha(Path(__file__)),
              'metal_sha256': sha(args.metal_bin/'metal'),
              'standard_library_context': 'forced include metal_stdlib; extracted source bytes unchanged',
              'metal_version': subprocess.check_output([args.metal_bin/'metal', '--version'], text=True),
              'pass': all(r['pass'] for r in results), 'variants': results}
    (args.output/'manifest.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'variants': len(results), 'compiled': sum(r['pass'] for r in results),
                      'functions': sum(len(r['functions']) for r in results)}))
    raise SystemExit(0 if report['pass'] else 1)


if __name__ == '__main__':
    main()

