#!/usr/bin/env python3
"""Census of the Surface's shader-store recipes (#105 N3.2-S).

Each recipe (userspace/BigSurfMetal/plugin/nvmtl_recipe.h) names a system metallib, an entry, a stage and the
function constants (index, MTLDataType, little-endian bytes) the plugin was asked to compile. This tool finds the
function in the copied library by library SHA and bitcode SHA, decodes the constants by their Metal data type and
runs bigsurf-compile-air with them keyed by index, the same call the plugin's route makes. No frontend change.
"""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess

HERE = Path(__file__).resolve().parent
_corpus = runpy.run_path(str(HERE/'corpus.py'), run_name='corpus_lib')
air_slices, parse_metallib = _corpus['air_slices'], _corpus['parse_metallib']

# MTLDataType: each family is four consecutive values (scalar, 2, 3, 4); Bool is 53 (vectors 54-56).
FAMILIES = {3: 'f', 16: 'e', 29: 'i', 33: 'I', 37: 'h', 41: 'H', 45: 'b', 49: 'B', 53: '?'}
NAMES = {3: 'float', 16: 'half', 29: 'int', 33: 'uint', 37: 'short', 41: 'ushort', 45: 'char', 49: 'uchar', 53: 'bool'}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def decode_constant(index, mtl_type, hex_bytes):
    base = max(b for b in FAMILIES if b <= mtl_type)
    count = mtl_type-base+1
    if count > 4:
        raise ValueError(f'constant {index}: unsupported Metal data type {mtl_type}')
    data = bytes.fromhex(hex_bytes)
    fmt = FAMILIES[base]
    # Metal stores 3-component vectors in 16 bytes; the value is the first three components.
    stride = struct.calcsize('<'+fmt)
    if len(data) < stride*count:
        raise ValueError(f'constant {index}: {len(data)} bytes for {NAMES[base]}{count}')
    values = [int(v) if isinstance(v, bool) else v for v in struct.unpack('<'+fmt*count, data[:stride*count])]
    return {'type': f'{NAMES[base]}{count if count > 1 else ""}', 'index': index, 'bytes': hex_bytes,
            'value': values if count > 1 else values[0]}


def plugin_blob(blob):
    """The bytes the plugin hashes and passes on: the bitcode wrapper trimmed to header offset+size
    (NVMTLLibraryLoad.m nvmtl_index_from_record), without the metallib's trailing padding."""
    magic, _, offset, size = struct.unpack('<4I', blob[:16])
    if magic != 0x0b17c0de or offset+size > len(blob):
        raise ValueError('function blob is not a bitcode wrapper')
    return blob[:offset+size]


def function_table(data):
    """Functions of a metallib keyed by the SHA-256 of the bitcode the plugin hashes."""
    table = {}
    for _, slice_data in air_slices(data):
        for f in parse_metallib(slice_data):
            f['blob'] = plugin_blob(f['blob'])
            table[sha(f['blob'])] = (f, 0)
    return table


def load_function(libs, recipe, cache):
    """Return (air bytes, error) for the recipe's function; the library must match the recorded SHA."""
    path = libs/recipe['library'].lstrip('/')
    key = recipe['library_sha256']
    if key not in cache:
        if not path.is_file():
            cache[key] = (None, f'library not copied: {recipe["library"]}')
        else:
            data = path.read_bytes()
            cache[key] = (None, 'library SHA differs from the recipe') if sha(data) != key else (function_table(data), None)
    table, error = cache[key]
    if error:
        return None, error
    hit = table.get(recipe['bitcode_sha256'])
    if not hit:
        return None, 'bitcode SHA not in the library (plugin form: wrapper trimmed to offset+size)'
    function = hit[0]
    if function['name'] != recipe['entry']:
        return None, f'bitcode SHA belongs to {function["name"]}, recipe names {recipe["entry"]}'
    if function['stage'] != recipe['stage']:
        return None, f'library stage {function["stage"]}, recipe stage {recipe["stage"]}'
    return function, None


def load_linked(libs, recipe, cache, output):
    """The AIR of each of the recipe's linked functions (#722: the pipeline's MTLLinkedFunctions that resolve the entry's
    visible-function references, recorded at link time) as compile-air's profile takes them, or (None, error).
    Each entry names its library like the recipe does, the function's bitcode SHA and the symbol the references use."""
    linked = []
    for item in recipe.get('linked', []):
        function, error = load_function(libs, dict(item, entry=item['function'], stage='other'), cache)
        if error:
            return None, f'linked function {item["function"]}: {error}'
        air = output/'air'/(item['bitcode_sha256']+'.air')
        air.write_bytes(function['blob'])
        linked.append({'air': str(air.resolve()), 'function': item['function'], 'symbol': item['symbol']})
    return linked, None


def run_compiler(compiler, air_path, entry, constants, linked=()):
    # The plugin route's contract (bsn_compile: constant buffers up to buffer(30), 128 textures), not ABI v6's UBO 0..15.
    profile = {'plugin_contract': True}
    if linked:
        profile['linked'] = list(linked)
    argv = [str(compiler), str(air_path), entry, json.dumps(constants, sort_keys=True), json.dumps(profile)]
    try:
        run = subprocess.run(argv, capture_output=True, text=True, timeout=120,
                             env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
        return run.returncode, run.stdout.strip(), run.stderr.strip()
    except subprocess.TimeoutExpired:
        return 124, '', 'timeout'


def route_functions(paths):
    """Functions the plugin made, from route counter files ("fn=stage<TAB>entry<TAB>library sha12<TAB>bitcode
    sha12<TAB>route", nvmtl_route_stats.h), with the programs that made them. A file may be one counter file or
    several joined under '=== <path>' headers."""
    selected, program, sandboxed = {}, '?', False
    for path in paths:
        for line in path.read_text(errors='replace').splitlines():
            if line.startswith('=== '):
                # A process whose sandbox refuses both spools writes its counter file in its container
                # (NVMTLShaderRoute.m); it records no recipe there.
                program, sandboxed = '?', '/Library/Containers/' in line
            elif line.startswith('program='):
                program = line.split('=', 1)[1]
            elif line.startswith('fn='):
                fields = line[3:].split('\t')
                if len(fields) != 5:
                    raise ValueError(f'{path}: route line with {len(fields)} fields: {line[:120]}')
                stage, entry, library, bitcode, route = fields
                item = selected.setdefault((stage, entry, library, bitcode), {
                    'stage': stage, 'entry': entry, 'library_sha12': library, 'bitcode_sha12': bitcode,
                    'programs': set(), 'routes': set(), 'sandboxed': set()})
                item['programs'].add(program)
                if sandboxed:
                    item['sandboxed'].add(program)
                item['routes'].add(route)
    return list(selected.values())


def kept_airs(folder):
    """The AIR the plugin kept for functions of libraries without a file (.nvmtl-air.<SHA-256>, NVMTLShaderRoute.m
    nvmtl_route_keep_air), as the Surface copy gathers them: digest -> path, each file checked against its name."""
    kept = {}
    for path in sorted(folder.glob('.nvmtl-air.*')) if folder.is_dir() else []:
        digest = path.name[len('.nvmtl-air.'):]
        if re.fullmatch(r'[0-9a-f]{64}', digest) and path.is_file() and sha(path.read_bytes()) == digest:
            kept[digest] = path
    return kept


def join_selected(selected, rows, libs, output, compiler, jobs, kept=None):
    """Each selected function: compiled through its recipes, refused, or (no recipe recorded) compiled from the
    copied library without constants, as the plugin compiles an unspecialized entry. The nir route spools a recipe for
    every specialized miss (NVMTLShaderRoute.m) of a process that may write a spool; a sandboxed process (counter file
    in its container) and a function deferred to pipeline creation (before f629dc81) record none. A function without a
    recipe passes only when it declares no function constants (compile-air's `constants=0`).
    A route line with library "-" names a library without a file (newLibraryWithData:, which CoreImage's run-time
    kernel link ends in): no copy has it and no recipe records it; it compiles from the AIR the plugin kept (kept:
    kept_airs), else reads 'library has no file, AIR not kept'."""
    libraries = {}
    for path in sorted(libs.rglob('*.metallib')) if libs.is_dir() else []:
        real = path.resolve()
        if real.is_file() and real not in libraries.values():
            libraries[sha(real.read_bytes())] = real
    tables, pending, kept = {}, [], kept or {}
    for item in selected:
        mine = [r for r in rows if r['entry'] == item['entry'] and r['bitcode_sha256'].startswith(item['bitcode_sha12'])]
        item['programs'], item['routes'] = sorted(item['programs']), sorted(item['routes'])
        item['only_sandboxed'] = set(item['programs']) == item.pop('sandboxed')
        item['recipes'] = len(mine)
        if mine:
            refused = [r for r in mine if not r['compiled'] and not r.get('superseded_by')]
            item['status'] = 'recipe refused' if refused else 'compiled from recipes'
            item['messages'] = sorted({r['message'] for r in refused})
            continue
        if item['library_sha12'] == '-':
            airs = [p for k, p in kept.items() if k.startswith(item['bitcode_sha12'])]
            if len(airs) != 1:
                item['status'] = 'library has no file, AIR not kept'
                continue
            air = output/'air'/airs[0].name[len('.nvmtl-air.'):]
            air = air.with_name(air.name+'.air')
            air.write_bytes(airs[0].read_bytes())
            pending.append((item, air))
            continue
        found = [k for k in libraries if k.startswith(item['library_sha12'])]
        if len(found) != 1:
            item['status'] = 'library not copied' if not found else 'library SHA prefix ambiguous'
            continue
        if found[0] not in tables:
            tables[found[0]] = function_table(libraries[found[0]].read_bytes())
        hits = [f for k, (f, _) in tables[found[0]].items() if k.startswith(item['bitcode_sha12']) and f['name'] == item['entry']]
        if len(hits) != 1:
            item['status'] = 'bitcode not in the copied library'
            continue
        air = output/'air'/(sha(hits[0]['blob'])+'.air')
        air.write_bytes(hits[0]['blob'])
        pending.append((item, air))
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        futures = {pool.submit(run_compiler, compiler, air.resolve(), item['entry'], {}): item for item, air in pending}
        for future in concurrent.futures.as_completed(futures):
            item = futures[future]
            code, out, err = future.result()
            declared = re.search(r'constants=(\d+)', out)
            item['declared_constants'] = int(declared.group(1)) if declared else None
            item['status'] = ('compiled, no function constants' if item['declared_constants'] == 0 else
                              'compiled with its constants unset') if code == 0 else 'refused without constants'
            item['messages'] = [] if code == 0 else [err.splitlines()[0] if err else f'exit {code}']
    selected.sort(key=lambda i: (i['library_sha12'], i['entry'], i['stage'], i['bitcode_sha12']))
    counts = collections.Counter(i['status'] for i in selected)
    passing = ('compiled from recipes', 'compiled, no function constants')
    met = set(counts) <= set(passing)
    return {'functions': len(selected), 'by_status': dict(counts.most_common()),
            'every_selected_function_compiles': met and bool(selected),
            'not_compiled': [{k: i[k] for k in ('entry', 'stage', 'library_sha12', 'bitcode_sha12', 'status', 'programs', 'only_sandboxed')}
                             for i in selected if i['status'] not in passing],
            'rows': selected}


# Folders of a Surface copy (n32-surface-copy.sh) holding recipes, in precedence order: the store's filled recipes,
# then the spools recorded but not yet filled when the store was copied: the store's spool, the shared temp spool
# (/private/var/tmp/BigSurfShaderSpool) and the recipes sandboxed processes spooled to their own temp dirs (#725).
RECIPE_FOLDERS = ('recipes', 'spool', 'spool-tmp', 'spool-sandbox')


NO_LINKED = 'recipe names no linked function: '
SUPERSEDED = 'superseded by a recipe with linked functions'


def supersede(rows, recipes):
    """A link-time recipe recorded before 0b3540cb names no linked function, so it can never compile; it stays in the
    store. When a recipe with the same fields (library and its hash, function, stage, constants: everything but
    `linked` and the id derived from it) carries `linked` and compiles, the incomplete one is marked superseded_by
    that recipe and reads SUPERSEDED; without such a sibling it stays refused."""
    def key(recipe):
        return json.dumps({k: v for k, v in recipe.items() if k not in ('linked', 'recipe', 'source')}, sort_keys=True)
    keys = {r['recipe']: key(r) for r in recipes}
    complete = {}
    for row in rows:
        if row['compiled'] and row.get('linked'):
            complete.setdefault(keys[row['recipe']], row['recipe'])
    for row in rows:
        sibling = complete.get(keys[row['recipe']])
        if not row['compiled'] and row['message'].startswith(NO_LINKED) and sibling:
            row.update(superseded_by=sibling, message=SUPERSEDED)


def excluded_but_selected(exclusions, functions, selected_rows=(), log_names=()):
    """Accepted N3.2 exclusions (#168, accepted_exclusions.json) whose function this capture shows selected: a
    recorded recipe, a strict boot's route files or a name in the plugin log. Each goes back in the gate."""
    seen = {'recipes': {f['entry'] for f in functions}, 'route_files': {i['entry'] for i in selected_rows},
            'plugin_log': set(log_names)}
    out = []
    for item in exclusions:
        entry = item['function'].rsplit('/', 1)[-1]
        where = [name for name, entries in seen.items() if entry in entries]
        if where:
            out.append({'function': item['function'], 'kind': item['kind'], 'entry': entry, 'seen_in': where})
    return out


def load_recipes(capture):
    """Every distinct recipe of a copy; a recipe id (its file name) found in several folders is taken from the first."""
    recipes, seen = [], set()
    for folder in RECIPE_FOLDERS:
        for path in sorted((capture/folder).glob('*.json')):
            if path.stem in seen:
                continue
            seen.add(path.stem)
            recipe = json.loads(path.read_text())
            recipe['recipe'] = path.stem
            recipe['source'] = folder
            recipes.append(recipe)
    return recipes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, required=True, help='surface-capture-* directory')
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--mac-sweep', type=Path, help='Mac compile sweep results.json (names the imageblock functions)')
    parser.add_argument('--lacking', nargs='*', default=[
        'backdrop_capture_compute_tile_lpf', 'fixed_vert_lpf_spc', 'fixed_vert_lpf_gen', 'fixed_frag_lph_cph',
        'fixed_frag_lpf_cpf'], help='functions N3.2 lists as lacking constants on the Mac')
    parser.add_argument('--route-files', type=Path, nargs='*', default=[],
                        help='route counter files of a strict nir boot: the functions the Surface selected')
    parser.add_argument('--jobs', type=int, default=6)
    parser.add_argument('--accepted-exclusions', type=Path, default=HERE/'accepted_exclusions.json',
                        help="the owner's accepted N3.2 exclusions (#168); a selected one is reported")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output/'air').mkdir(exist_ok=True)

    recipes = load_recipes(args.capture)
    libs, cache = args.capture/'libs', {}
    jobs = []
    for recipe in recipes:
        row = {'recipe': recipe['recipe'], 'library': recipe['library'], 'stage': recipe['stage'],
               'entry': recipe['entry'], 'bitcode_sha256': recipe['bitcode_sha256'], 'kind': recipe['kind'],
               'state': recipe.get('state', ''), 'source': recipe['source']}
        function, error = load_function(libs, recipe, cache)
        try:
            decoded = [decode_constant(i, t, b) for i, t, b in recipe['constants']] if not error else []
        except ValueError as exc:
            decoded, error = [], str(exc)
        row['constants'] = decoded
        linked = []
        if not error and recipe.get('linked'):
            linked, error = load_linked(libs, recipe, cache, args.output)
            row['linked'] = [{'function': l['function'], 'symbol': l['symbol']} for l in linked or []]
        if error:
            row.update(compiled=False, stage_of_failure='recipe', message=error)
        else:
            air = args.output/'air'/(recipe['bitcode_sha256']+'.air')
            air.write_bytes(function['blob'])
            row['air'] = str(air.relative_to(args.output))
            jobs.append((row, air, {str(c['index']): c['value'] for c in decoded}, linked))
        if error:
            jobs.append((row, None, None, None))
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        futures = {pool.submit(run_compiler, args.compiler.resolve(), air.resolve(), row['entry'], consts, linked): row
                   for row, air, consts, linked in jobs if air}
        for future in concurrent.futures.as_completed(futures):
            row = futures[future]
            code, out, err = future.result()
            row.update(compiled=code == 0, exit=code, stdout=out, message=err.splitlines()[0] if err else '',
                       stage_of_failure=None if code == 0 else 'frontend')
            if code and '.MTL_VISIBLE_FN_REF' in row['message'] and not row.get('linked'):
                # Made at pipeline link time without the linked functions that resolve its references (#722).
                row['message'] = NO_LINKED + row['message']
    rows = sorted((r for r, _, _, _ in jobs), key=lambda r: (r['library'], r['entry'], r['recipe']))
    supersede(rows, recipes)
    
    # Distinct functions the Surface selects, with their constant sets.
    functions = collections.OrderedDict()
    for row in rows:
        key = (row['library'], row['entry'], row['stage'], row['bitcode_sha256'])
        item = functions.setdefault(key, {'library': key[0], 'entry': key[1], 'stage': key[2], 'bitcode_sha256': key[3],
                                          'constant_sets': [], 'compiled': 0, 'refused': 0, 'superseded': 0,
                                          'messages': []})
        item['constant_sets'].append({'recipe': row['recipe'], 'constants': row['constants'], 'compiled': row['compiled'],
                                      'message': row['message'] if not row['compiled'] else ''})
        item['compiled' if row['compiled'] else 'superseded' if row.get('superseded_by') else 'refused'] += 1
        if not row['compiled'] and not row.get('superseded_by') and row['message'] not in item['messages']:
            item['messages'].append(row['message'])
    functions = list(functions.values())

    selected = {r['entry'] for r in rows}
    log = (args.capture/'nvmtl.log').read_text(errors='replace') if (args.capture/'nvmtl.log').is_file() else ''
    log_names = collections.Counter(re.findall(r'newFunctionWithDescriptor: "([A-Za-z0-9_]+)"', log))
    not_spooled = collections.Counter(re.findall(r'recipe for ([A-Za-z0-9_]+) not spooled \(([^)]*)\)', log))
    targets = {}
    for name in args.lacking:
        targets[name] = {'set': 'lacking constants on the Mac'}
    if args.mac_sweep:
        for x in json.loads(args.mac_sweep.read_text())['functions']:
            if 'air.imageblock' in x['stderr']:
                targets.setdefault(x['function'], {'set': 'imageblock target'})
    for name, item in targets.items():
        item['in_recipes'] = name in selected
        item['recipe_constant_sets'] = [c['constants'] for f in functions if f['entry'] == name for c in f['constant_sets']]
        item['named_in_plugin_log'] = log_names.get(name, 0)
        item['recipe_not_spooled'] = sum(v for (n, _), v in not_spooled.items() if n == name)

    refused = [r for r in rows if not r['compiled'] and not r.get('superseded_by')]
    by_cause = collections.Counter(r['message'] for r in refused)
    census = {'schema': 1, 'capture': str(args.capture), 'compiler_sha256': sha(args.compiler.read_bytes()),
              'recipes': len(rows), 'distinct_functions': len(functions),
              'compiled': sum(r['compiled'] for r in rows), 'refused': len(refused),
              'superseded_recipes': sum(bool(r.get('superseded_by')) for r in rows),
              'refusals_by_cause': dict(by_cause.most_common()),
              'recipes_by_library_stage': {f'{lib} {stage}': n for (lib, stage), n in sorted(collections.Counter(
                  (r['library'], r['stage']) for r in rows).items())},
              'functions': functions, 'targets': targets,
              'plugin_log_function_names': dict(log_names.most_common()),
              'plugin_log_recipes_not_spooled': {f'{n}: {why}': v for (n, why), v in not_spooled.items()},
              'rows': rows}
    if args.route_files:
        census['route_files'] = {str(p): sha(p.read_bytes()) for p in args.route_files}
        census['selected'] = join_selected(route_functions(args.route_files), rows, libs, args.output,
                                           args.compiler.resolve(), args.jobs,
                                           kept_airs(args.capture/'air-kept'))
        # Refused recipes split by whether the boot selected the function: the others are records of earlier
        # boots and routes (SPIR-V entry recipes, kind 3); each still has its named refusal in 'rows'.
        chosen = {(i['entry'], i['bitcode_sha12']) for i in census['selected']['rows']}
        mine = [r for r in refused if (r['entry'], r['bitcode_sha256'][:12]) in chosen]
        census['refused_recipes_of_selected'] = len(mine)
        census['refused_recipes_of_other_functions'] = len(refused) - len(mine)
    exclusions = json.loads(args.accepted_exclusions.read_text())['exclusions']
    census['accepted_exclusions_sha256'] = sha(args.accepted_exclusions.read_bytes())
    census['excluded_but_selected'] = excluded_but_selected(
        exclusions, functions, census.get('selected', {}).get('rows', []), log_names)
    (args.output/'census.json').write_text(json.dumps(census, indent=2)+'\n')
    summary = {k: census[k] for k in ('recipes', 'distinct_functions', 'compiled', 'refused', 'superseded_recipes',
                                      'refusals_by_cause')}
    if 'selected' in census:
        summary['selected'] = {k: census['selected'][k] for k in ('functions', 'by_status', 'every_selected_function_compiles')}
        summary.update({k: census[k] for k in ('refused_recipes_of_selected', 'refused_recipes_of_other_functions')})
    summary['excluded_but_selected'] = [e['function'] for e in census['excluded_but_selected']]
    print(json.dumps(summary, indent=1))
    if census['excluded_but_selected']:
        return 1
    return 0 if 'selected' not in census or census['selected']['every_selected_function_compiles'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
