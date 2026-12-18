#!/usr/bin/env python3
"""Linux runner and Linux-vs-XNU comparator for #475 (pinned upstream igt-gpu-tools v2.6 xe + syncobj).

Subcommands:
  run      Build pinned upstream `igt-gpu-tools` v2.6 from `tests/sources.lock` on Linux Lunar Lake, verify
           the render-node PCI ID (`0x8086:0x64a0`), execute `tests/igt-xe/testlist.txt` with per-subtest
           timeouts, and write `linux-igt.json`.
  compare  Compare a passing Surface `tools/test-gpu-xe.py uapi --test igt` `report.json` against a passing
           Linux `linux-igt.json` across the full `tests/igt-xe/testlist.txt`.
"""

import argparse
import json
import os
import platform
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / 'tests/sources.lock'
SUITE_DIR = ROOT / 'tests/igt-xe'
TESTLIST_PATH = SUITE_DIR / 'testlist.txt'
DIVERGENCES_PATH = SUITE_DIR / 'xnu-expected-divergences.json'
IGT_EXIT_SUCCESS = 0
IGT_EXIT_SKIP = 77


def load_testlist(path: Path) -> list[tuple[str, str, str]]:
    items = []
    for raw in path.read_text().splitlines():
        line = raw.split('#', 1)[0].strip()
        if not line:
            continue
        parts = line.split('@')
        if len(parts) != 3 or parts[0] != 'igt' or not parts[1] or not parts[2]:
            raise SystemExit(f'malformed testlist entry in {path}: {line}')
        items.append((line, parts[1], parts[2]))
    if not items:
        raise SystemExit(f'empty testlist: {path}')
    return items


def parse_igt_lock() -> dict:
    for raw in LOCK_PATH.read_text().splitlines():
        parts = raw.split('#', 1)[0].strip().split()
        if len(parts) == 5 and parts[0] == 'source' and parts[1] == 'igt-gpu-tools':
            return {'url': parts[2], 'commit': parts[3], 'tree': parts[4]}
    raise SystemExit('igt-gpu-tools missing from tests/sources.lock')


def verify_linux_pci_id(expected_pci: str) -> dict:
    if platform.system() != 'Linux':
        raise SystemExit('run-igt-xe.py run must execute on Linux hardware')
    drm_root = Path('/sys/class/drm')
    if not drm_root.is_dir():
        raise SystemExit('/sys/class/drm not found on Linux host')
    found = []
    for node in sorted(drm_root.glob('renderD*')):
        vpath = node / 'device/vendor'
        dpath = node / 'device/device'
        if not (vpath.is_file() and dpath.is_file()):
            continue
        vendor = vpath.read_text().strip().lower()
        device = dpath.read_text().strip().lower()
        pci = f'{vendor}:{device}'
        found.append({'render_node': f'/dev/dri/{node.name}', 'pci_id': pci})
        if pci == expected_pci.lower():
            return {'render_node': f'/dev/dri/{node.name}', 'pci_id': pci}
    raise SystemExit(f'no render node matching PCI ID {expected_pci} (saw {found})')


def build_linux_igt(spec: dict, work_dir: Path, jobs: int) -> Path:
    cache_dir = ROOT / 'build/src-cache'
    if cache_dir.is_symlink():
        cache_dir = ROOT / 'build/local-src-cache'
    cache_dir.mkdir(parents=True, exist_ok=True)
    repo = cache_dir / 'igt-gpu-tools.git'
    if not (repo / 'HEAD').exists():
        subprocess.run(['git', 'init', '--bare', '--quiet', str(repo)], check=True)
    chk = subprocess.run(['git', '--git-dir', str(repo), 'cat-file', '-e', spec['commit'] + '^{commit}'],
                         capture_output=True)
    if chk.returncode != 0:
        subprocess.run(['git', '--git-dir', str(repo), 'fetch', '--quiet', '--no-tags', spec['url'], spec['commit']],
                       check=True)
    tree = subprocess.check_output(['git', '--git-dir', str(repo), 'rev-parse', spec['commit'] + '^{tree}'],
                                   text=True).strip()
    if tree != spec['tree']:
        raise SystemExit(f'igt-gpu-tools tree mismatch: {tree} != {spec["tree"]}')

    src = work_dir / 'igt-src'
    src.mkdir(parents=True, exist_ok=True)
    p = subprocess.Popen(['git', '--git-dir', str(repo), 'archive', spec['commit']], stdout=subprocess.PIPE)
    subprocess.run(['tar', '-xf', '-', '-C', str(src)], stdin=p.stdout, check=True)
    if p.wait() != 0:
        raise SystemExit('git archive failed for igt-gpu-tools')

    bdir = work_dir / 'igt-build'
    subprocess.run([
        'meson', 'setup', str(bdir), str(src),
        '--buildtype=release',
        '-Dtests=enabled',
        '-Dxe_driver=enabled',
        '-Drunner=disabled',
        '-Dman=disabled',
        '-Ddocs=disabled',
    ], check=True)
    targets = sorted({f'tests/{binary}' for _, binary, _ in load_testlist(TESTLIST_PATH)})
    j_args = ['-j', str(jobs)] if jobs else []
    subprocess.run(['ninja', '-C', str(bdir), *j_args, *targets], check=True)
    return bdir / 'tests'


def cmd_run(args) -> int:
    dev_info = verify_linux_pci_id(args.pci_id)
    spec = parse_igt_lock()
    items = load_testlist(Path(args.testlist) if args.testlist else TESTLIST_PATH)

    temp_ctx = None
    if args.igt_bin_dir:
        bin_dir = Path(args.igt_bin_dir).resolve()
    else:
        temp_ctx = tempfile.TemporaryDirectory(prefix='bsxe-linux-igt-')
        bin_dir = build_linux_igt(spec, Path(temp_ctx.name), args.jobs)

    try:
        records = []
        passed = skipped = failed = timed_out = 0
        for full, binary, subname in items:
            exe = bin_dir / binary
            if not exe.is_file() or not os.access(exe, os.X_OK):
                raise SystemExit(f'missing compiled upstream IGT binary: {exe}')
            t0 = time.monotonic()
            try:
                res = subprocess.run(
                    [str(exe), '--run-subtest', subname],
                    env={**os.environ, 'IGT_DEVICE': f'sys:{dev_info["render_node"]}'},
                    capture_output=True, text=True, timeout=args.timeout,
                )
                dur_ms = round((time.monotonic() - t0) * 1000.0, 2)
                if res.returncode == IGT_EXIT_SUCCESS:
                    status = 'PASS'
                    passed += 1
                elif res.returncode == IGT_EXIT_SKIP:
                    status = 'SKIP'
                    skipped += 1
                else:
                    status = 'FAIL'
                    failed += 1
                rec = {
                    'subtest': full, 'binary': binary, 'name': subname,
                    'status': status, 'exit_code': res.returncode, 'duration_ms': dur_ms,
                }
                if status == 'FAIL':
                    rec['detail'] = (res.stdout + '\n' + res.stderr)[-500:]
            except subprocess.TimeoutExpired:
                dur_ms = round((time.monotonic() - t0) * 1000.0, 2)
                status = 'TIMEOUT'
                timed_out += 1
                failed += 1
                rec = {
                    'subtest': full, 'binary': binary, 'name': subname,
                    'status': status, 'exit_code': 124, 'duration_ms': dur_ms,
                }
            records.append(rec)

        ok = (len(records) == len(items) and passed > 0 and failed == 0 and timed_out == 0)
        out_doc = {
            'schema': 'bsxe-linux-igt/1',
            'issue': '#475',
            'platform': 'Linux',
            'kernel_release': platform.release(),
            'pci_id': dev_info['pci_id'],
            'render_node': dev_info['render_node'],
            'igt_commit': spec['commit'],
            'pass': ok,
            'total': len(records),
            'passed': passed,
            'skipped': skipped,
            'failed': failed,
            'timed_out': timed_out,
            'records': records,
        }
        out_path = Path(args.output).resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(out_doc, indent=2) + '\n')
        return 0 if ok else 1
    finally:
        if temp_ctx is not None:
            temp_ctx.cleanup()


def cmd_compare(args) -> int:
    linux_doc = json.loads(Path(args.linux).read_text())
    xnu_doc = json.loads(Path(args.xnu).read_text())
    expected_items = [full for full, _, _ in load_testlist(Path(args.testlist) if args.testlist else TESTLIST_PATH)]
    div_doc = json.loads(DIVERGENCES_PATH.read_text())
    allowed_div = div_doc.get('expected_subtest_divergences') or {}

    problems = []
    if linux_doc.get('schema') != 'bsxe-linux-igt/1' or linux_doc.get('platform') != 'Linux':
        problems.append('linux input is not a Linux bsxe-linux-igt/1 report')
    if linux_doc.get('pci_id', '').lower() != args.pci_id.lower():
        problems.append(f'linux pci_id {linux_doc.get("pci_id")!r} != {args.pci_id!r}')
    if linux_doc.get('pass') is not True:
        problems.append('linux report did not pass')

    uapi = xnu_doc.get('uapi') if isinstance(xnu_doc, dict) else None
    # Everyday suites share global counters with the desktop. Older reports
    # and isolated windows carry a leak verdict instead.
    accounting = (uapi.get('desktop_health') or uapi.get('leak') or {}) if isinstance(uapi, dict) else {}
    if (xnu_doc.get('passed') is not True or xnu_doc.get('verdict') != 'pass' or
            xnu_doc.get('refused_by_prechecks') is not False or not isinstance(uapi, dict) or
            uapi.get('test') != 'igt' or accounting.get('status') != 'pass'):
        problems.append('xnu input is not a passing Surface test-gpu-xe.py uapi --test igt report.json')

    linux_map = {r['subtest']: r['status'] for r in (linux_doc.get('records') or []) if 'subtest' in r and 'status' in r}
    xnu_rounds = (uapi or {}).get('records') or []
    xnu_last = xnu_rounds[-1] if xnu_rounds and isinstance(xnu_rounds[-1], list) else []
    xnu_map = {r['subtest']: r['status'] for r in xnu_last if r.get('schema') == 'bsxe-igt/1' and 'subtest' in r}

    missing_linux = [s for s in expected_items if s not in linux_map]
    missing_xnu = [s for s in expected_items if s not in xnu_map]
    if missing_linux:
        problems.append(f'linux missing {len(missing_linux)} subtest(s): {missing_linux[:5]}')
    if missing_xnu:
        problems.append(f'xnu missing {len(missing_xnu)} subtest(s): {missing_xnu[:5]}')

    mismatches = []
    matched = 0
    documented_divergences = []
    for sub in expected_items:
        ls = linux_map.get(sub)
        xs = xnu_map.get(sub)
        if ls is None or xs is None:
            continue
        if ls == xs and xs == 'PASS':
            matched += 1
        elif sub in allowed_div and allowed_div[sub].get('linux') == ls and allowed_div[sub].get('xnu') == xs:
            documented_divergences.append({'subtest': sub, 'linux': ls, 'xnu': xs, 'reason': allowed_div[sub].get('reason')})
        else:
            mismatches.append({'subtest': sub, 'linux': ls, 'xnu': xs})

    if mismatches:
        problems.append(f'{len(mismatches)} subtest mismatch(es) between Linux and XNU')

    ok = not problems and not mismatches and matched > 0
    report = {
        'schema': 'bsxe-igt-compare/1',
        'issue': '#475',
        'pass': ok,
        'expected_count': len(expected_items),
        'matched_pass_count': matched,
        'documented_divergences': documented_divergences,
        'unexpected_mismatches': mismatches,
        'problems': problems,
    }
    if args.output:
        out_p = Path(args.output).resolve()
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    return 0 if ok else 1


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_run = sub.add_parser('run', help='Build and run pinned upstream IGT xe subset on Linux Lunar Lake')
    p_run.add_argument('--output', required=True, help='Output JSON path')
    p_run.add_argument('--testlist', help='Override testlist.txt path')
    p_run.add_argument('--igt-bin-dir', help='Optional prebuilt upstream IGT tests/ binary directory')
    p_run.add_argument('--pci-id', default='0x8086:0x64a0', help='Expected DRM render-node PCI vendor:device')
    p_run.add_argument('--timeout', type=int, default=15, help='Per-subtest timeout in seconds')
    p_run.add_argument('--jobs', type=int, default=0, help='Ninja parallelism when building IGT')

    p_cmp = sub.add_parser('compare', help='Compare Linux run JSON against Surface test-gpu-xe.py report.json')
    p_cmp.add_argument('--linux', required=True, help='Linux JSON produced by run-igt-xe.py run')
    p_cmp.add_argument('--xnu', required=True, help='Surface report.json produced by test-gpu-xe.py uapi --test igt')
    p_cmp.add_argument('--testlist', help='Override testlist.txt path')
    p_cmp.add_argument('--pci-id', default='0x8086:0x64a0', help='Expected Linux PCI vendor:device')
    p_cmp.add_argument('--output', help='Optional output comparison JSON path')

    args = ap.parse_args(argv)
    return cmd_run(args) if args.cmd == 'run' else cmd_compare(args)


if __name__ == '__main__':
    raise SystemExit(main())
