#!/usr/bin/env python3
"""Linux reference run for bsxe-vk; Python standard library only.

  xe-linux-oracle.py run --output DIR [--icd JSON] [--source DIR] [--cc CC] [--cflag=FLAG] [--expect-mesa SHA]
  xe-linux-oracle.py compare REFERENCE CANDIDATE [--allow-host-test]

run (on the Linux Lunar Lake install): checks that the committed SPIR-V headers in vk/shaders/ still match their
GLSL sources and their recorded SPIR-V hashes (so Linux executes the same SPIR-V words as macOS), compiles the
same bsxe-vk C sources with the system C compiler against the system Vulkan headers, runs `bsxe-vk --oracle` (CPU
and analytic oracles) and `bsxe-vk --icd <Intel ICD> --dump ... info coh big render` against the installed ANV,
and writes DIR/oracle.json (result hashes per test, device, driver, kernel driver, oracle agreement), DIR/render.png
and the raw outputs. Nothing is installed. --host-test (with --bsxe-vk and --icd) allows a non-Linux host and marks
the record as not an oracle; tools/tests/test_bsxe_vk.py uses it with the mock ICD.

compare: REFERENCE and CANDIDATE are each an oracle.json or a file of bsxe-vk JSON lines (for example a Surface
run). Equal means hash equality: every tested coh memory type's buffer hash, big's output hash and sum, render's
image hash. Prints one JSON verdict; exit 0 equal, 1 different, 2 unusable input.
"""
import argparse
import glob
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys
import zlib

SCHEMA = 'bsxe-vk-linux-oracle/1'
ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'userspace/BigSurfXe/vk'
PROGRAM = ('bsxe_vk.c', 'bsxe_vk_oracle.c', 'bsxe_sha256.c')
SHADERS = ('fill.comp', 'big.comp', 'render.vert', 'render.frag')
TESTS = ('info', 'coh', 'big', 'render')
WIDTH = HEIGHT = 256


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def check_spirv(source):
    """Parses each committed <shader>.spv.h; its words must hash to the recorded SPIR-V sha256 and its recorded
    source hash must equal the GLSL file next to it."""
    report = {}
    for name in SHADERS:
        header = (source / 'shaders' / f'{name}.spv.h').read_text()
        glsl = (source / 'shaders' / name).read_bytes()
        want_src = re.search(r'source sha256 ([0-9a-f]{64})', header).group(1)
        want_spv = re.search(r'SPIR-V sha256 ([0-9a-f]{64}), (\d+) bytes', header)
        body = header[header.index('] = {') + 5:header.index('};')]
        words = [int(w, 16) for w in re.findall(r'0x([0-9a-f]{8})', body)]
        spirv = struct.pack(f'<{len(words)}I', *words)
        ok = (sha256(glsl) == want_src and sha256(spirv) == want_spv.group(1) and len(spirv) == int(want_spv.group(2))
              and words[:1] == [0x07230203])
        report[name] = {'source_sha256': sha256(glsl), 'spirv_sha256': sha256(spirv), 'ok': ok}
    return report


def png(rgba, width, height):
    rows = b''.join(b'\x00' + rgba[y * width * 4:(y + 1) * width * 4] for y in range(height))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


def json_lines(text):
    records = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('{'):
            records.append(json.loads(line))
    return records


def summarize(records):
    """Hash summary of bsxe-vk result lines: what two runs must share to be equal."""
    by_test = {r.get('test'): r for r in records}
    out = {}
    coh = by_test.get('coh')
    if coh:
        tested = [t for t in coh.get('types', []) if 'sha256' in t]
        out['coh'] = {'sha256': sorted({t['sha256'] for t in tested}), 'tested_types': len(tested),
                      'stale_lines': {str(t['type']): t['stale_lines'] for t in tested}}
    if by_test.get('big') and 'sha256' in by_test['big']:
        out['big'] = {'sha256': by_test['big']['sha256'], 'sum': by_test['big']['sum']}
    if by_test.get('render') and 'sha256' in by_test['render']:
        out['render'] = {'sha256': by_test['render']['sha256']}
    return out


def find_icd():
    candidates = sorted(glob.glob('/usr/share/vulkan/icd.d/intel_icd*.json') +
                        glob.glob('/etc/vulkan/icd.d/intel_icd*.json'))
    machine = platform.machine()
    preferred = [c for c in candidates if machine in os.path.basename(c)]
    return (preferred or candidates or [None])[0]


def linux_facts():
    facts = {'uname': ' '.join(platform.uname())}
    try:
        facts['os_release'] = dict(line.split('=', 1) for line in Path('/etc/os-release').read_text().splitlines()
                                   if '=' in line)
    except OSError:
        pass
    drivers = {}
    for node in sorted(glob.glob('/sys/class/drm/renderD*')):
        link = Path(node) / 'device/driver'
        if link.exists():
            drivers[os.path.basename(node)] = os.path.basename(os.path.realpath(link))
    facts['render_node_drivers'] = drivers
    return facts


def compile_program(source, output, cc, cflags):
    """Compiles bsxe-vk; warnings (another compiler than the macOS build's) are recorded, not fatal."""
    exe = output / 'bsxe-vk'
    command = [*cc.split(), '-std=c17', '-O2', '-Wall', '-Wextra', *cflags, '-I', str(source),
               *[str(source / s) for s in PROGRAM], '-o', str(exe), '-ldl']
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f'compile failed:\n{" ".join(command)}\n{result.stdout}{result.stderr}')
    return exe, {'command': command, 'warnings': result.stderr}


def run(args):
    if platform.system() != 'Linux' and not args.host_test:
        raise SystemExit('run is for the Linux oracle install; --host-test marks a non-oracle host check')
    if args.host_test and not (args.bsxe_vk and args.icd):
        raise SystemExit('--host-test needs --bsxe-vk and --icd')
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = args.source.resolve()
    spirv = check_spirv(source)
    if not all(s['ok'] for s in spirv.values()):
        raise SystemExit(f'committed SPIR-V headers do not match their sources: {spirv}')
    if args.bsxe_vk:
        exe, command = args.bsxe_vk.resolve(), None
    else:
        exe, command = compile_program(source, output, args.cc, args.cflags)
    icd = args.icd or find_icd()
    if not icd:
        raise SystemExit('no Intel ICD manifest found; pass --icd')
    for sub in ('oracle', 'dump'):
        (output / sub).mkdir()
    oracle = subprocess.run([str(exe), '--oracle', str(output / 'oracle')], capture_output=True, text=True,
                            timeout=300)
    (output / 'oracle.out').write_text(oracle.stdout + oracle.stderr)
    result = subprocess.run([str(exe), '--icd', str(icd), '--dump', str(output / 'dump'), *TESTS],
                            capture_output=True, text=True, timeout=300)
    (output / 'bsxe-vk.jsonl').write_text(result.stdout)
    (output / 'bsxe-vk.stderr').write_text(result.stderr)
    records = json_lines(result.stdout)
    expected = json_lines(oracle.stdout)[0] if oracle.returncode == 0 else {}
    summary = summarize(records)
    render_png = None
    rgba_path = output / 'dump/render.rgba'
    if rgba_path.is_file():
        rgba = rgba_path.read_bytes()
        if len(rgba) == WIDTH * HEIGHT * 4:
            render_png = png(rgba, WIDTH, HEIGHT)
            (output / 'render.png').write_bytes(render_png)
    agree = {
        'coh': summary.get('coh', {}).get('sha256') == [expected.get('coh', {}).get('sha256')],
        'big': summary.get('big') == {'sha256': expected.get('big', {}).get('sha256'),
                                      'sum': expected.get('big', {}).get('sum')},
        'render': summary.get('render', {}).get('sha256') == expected.get('render', {}).get('sha256'),
    }
    info = next((r for r in records if r.get('test') == 'info'), {})
    driver_info = info.get('device', {}).get('driver_info', '')
    record = {
        'schema': SCHEMA, 'host_test': bool(args.host_test), 'oracle_valid': not args.host_test,
        'bsxe_vk_exit': result.returncode, 'bsxe_vk_sha256': sha256(Path(exe).read_bytes()), 'compile': command,
        'icd': str(icd), 'device': info.get('device'), 'icd_info': info.get('icd'),
        'memory_types': info.get('memory_types'), 'host': linux_facts() if platform.system() == 'Linux' else
        {'uname': ' '.join(platform.uname())},
        'spirv': spirv, 'tests': summary, 'oracles': {k: expected.get(k) for k in ('coh', 'big', 'render')},
        'agree_with_cpu_and_analytic': agree,
        'render_png_sha256': sha256(render_png) if render_png else None,
        'results': records,
    }
    if args.expect_mesa:
        record['mesa_commit_match'] = args.expect_mesa[:7] in driver_info
    (output / 'oracle.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps({'oracle': str(output / 'oracle.json'), 'bsxe_vk_exit': result.returncode,
                      'agree_with_cpu_and_analytic': agree, 'host_test': bool(args.host_test)}))
    return 0 if result.returncode == 0 and all(agree.values()) else 1


def load_summary(path, allow_host_test):
    text = Path(path).read_text()
    try:
        whole = json.loads(text)
    except ValueError:
        whole = None
    if isinstance(whole, dict) and whole.get('schema') == SCHEMA:
        if whole.get('host_test') and not allow_host_test:
            raise ValueError(f'{path}: a --host-test record is not an oracle (pass --allow-host-test)')
        return whole['tests']
    records = [whole] if isinstance(whole, dict) else json_lines(text)
    if not records or any(r.get('tool') != 'bsxe-vk' for r in records):
        raise ValueError(f'{path}: neither an oracle.json nor bsxe-vk JSON lines')
    return summarize(records)


def compare(args):
    try:
        ref = load_summary(args.reference, args.allow_host_test)
        cand = load_summary(args.candidate, args.allow_host_test)
    except (OSError, ValueError) as error:
        print(json.dumps({'equal': False, 'error': str(error)}))
        return 2
    tests = {}
    for name in ('coh', 'big', 'render'):
        if name not in ref or name not in cand:
            tests[name] = {'equal': False, 'reason': 'missing in ' + ('reference' if name not in ref else 'candidate')}
            continue
        if name == 'coh':
            equal = ref[name]['sha256'] == cand[name]['sha256'] and len(ref[name]['sha256']) == 1
        else:
            equal = ref[name] == cand[name]
        tests[name] = {'equal': equal, 'reference': ref[name], 'candidate': cand[name]}
    equal = all(t['equal'] for t in tests.values())
    print(json.dumps({'equal': equal, 'tests': tests}))
    return 0 if equal else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    r = sub.add_parser('run')
    r.add_argument('--output', type=Path, required=True)
    r.add_argument('--icd', help='ICD manifest (default: the Intel ICD under /usr/share/vulkan/icd.d)')
    r.add_argument('--source', type=Path, default=SOURCE, help='bsxe-vk sources (default: this checkout)')
    r.add_argument('--cc', default='cc')
    r.add_argument('--cflag', dest='cflags', action='append', default=[],
                   help='extra compiler flag, repeatable, written --cflag=-I/path for Vulkan headers')
    r.add_argument('--bsxe-vk', type=Path, help='use this binary instead of compiling')
    r.add_argument('--expect-mesa', help='Mesa commit the install should report in driverInfo (B1: bffd919)')
    r.add_argument('--host-test', action='store_true', help='allow a non-Linux host; the record is not an oracle')
    c = sub.add_parser('compare')
    c.add_argument('reference')
    c.add_argument('candidate')
    c.add_argument('--allow-host-test', action='store_true')
    args = parser.parse_args()
    sys.exit(run(args) if args.command == 'run' else compare(args))


if __name__ == '__main__':
    main()
