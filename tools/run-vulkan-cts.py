#!/usr/bin/env python3
"""Linux runner and Linux-vs-XNU comparator for #481 (upstream Khronos deqp-vk + Metal-route SPIR-V/NIR).

Subcommands:
  run      Build/run pinned Khronos `deqp-vk` (`vulkan-cts-1.4.7.1`) and `bsxe-metal-route --spirv-only`
           on Linux Lunar Lake (`0x8086:0x64a0`), enforcing explicit subprocess timeouts and failing if
           `deqp-vk` fails or QPA results are missing.
  compare  Compare a passing Surface `tools/test-gpu-xe.py uapi --test vk-cts` `report.json` (plus its
           `round-<N>/remote/deqp.qpa` and `deqp.exit`) against a passing Linux `linux-vk-cts.json`.
"""

import argparse
import fnmatch
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / 'tests/sources.lock'
SUITE_DIR = ROOT / 'tests/vulkan-cts'
CASELIST_PATH = SUITE_DIR / 'caselist.txt'
SKIPS_PATH = SUITE_DIR / 'skips-xnu.txt'
FRONTEND_DIR = ROOT / 'userspace/SurfinAir/frontend'
QPA_OK_CODES = ('Pass', 'QualityWarning', 'CompatibilityWarning')


def active_caselist(caselist_path: Path = CASELIST_PATH, skips_path: Path = SKIPS_PATH) -> list[str]:
    skips = [l.split('#', 1)[0].strip() for l in skips_path.read_text().splitlines() if l.split('#', 1)[0].strip()]
    cases = [l.split('#', 1)[0].strip() for l in caselist_path.read_text().splitlines() if l.split('#', 1)[0].strip()]
    active = [c for c in cases if not any(fnmatch.fnmatchcase(c, pat) for pat in skips)]
    if not active:
        raise SystemExit('active caselist is empty')
    return active


def parse_qpa(qpa_text: str) -> dict[str, str]:
    results = {}
    cur = None
    for line in qpa_text.splitlines():
        if line.startswith('#beginTestCaseResult '):
            cur = line[len('#beginTestCaseResult '):].strip()
        elif cur and '<Result StatusCode="' in line:
            m = re.search(r'<Result StatusCode="([^"]+)"', line)
            if m:
                results[cur] = m.group(1)
        elif line.startswith('#endTestCaseResult'):
            cur = None
    return results


def verify_linux_pci_id(expected_pci: str) -> dict:
    if platform.system() != 'Linux':
        raise SystemExit('run-vulkan-cts.py run must execute on Linux hardware')
    drm_root = Path('/sys/class/drm')
    found = []
    for node in sorted(drm_root.glob('renderD*')):
        vp, dp = node / 'device/vendor', node / 'device/device'
        if vp.is_file() and dp.is_file():
            pci = f'{vp.read_text().strip().lower()}:{dp.read_text().strip().lower()}'
            found.append(pci)
            if pci == expected_pci.lower():
                return {'render_node': f'/dev/dri/{node.name}', 'pci_id': pci}
    raise SystemExit(f'no Linux DRM render node matching {expected_pci} (saw {found})')


def cmd_run(args) -> int:
    dev_info = verify_linux_pci_id(args.pci_id)
    cases = active_caselist(
        Path(args.caselist) if args.caselist else CASELIST_PATH,
        Path(args.skips) if args.skips else SKIPS_PATH,
    )
    deqp_bin = Path(args.deqp_binary).resolve() if args.deqp_binary else None
    if not deqp_bin or not deqp_bin.is_file() or not os.access(deqp_bin, os.X_OK):
        raise SystemExit('pass --deqp-binary pointing to compiled Khronos deqp-vk (vulkan-cts-1.4.7.1)')
    archive_dir = Path(args.archive_dir).resolve() if args.archive_dir else deqp_bin.parent
    shader_dir = Path(args.shaders).resolve()
    if not (shader_dir / 'mtl_compute_buf.spv').is_file():
        raise SystemExit(f'missing translated .spv shaders in {shader_dir}')

    with tempfile.TemporaryDirectory(prefix='bsxe-linux-vkcts-') as tmp_str:
        tmp = Path(tmp_str)
        active_file = tmp / 'active-caselist.txt'
        active_file.write_text('\n'.join(cases) + '\n')
        qpa_path = tmp / 'deqp.qpa'

        cc = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
        if not cc:
            raise SystemExit('no C compiler found on Linux host to compile metal_route_probe.c')
        route_bin = tmp / 'bsxe-metal-route'
        subprocess.run([
            cc, '-std=c17', '-O2', '-Wall', '-Wextra',
            '-I', str(FRONTEND_DIR),
            str(SUITE_DIR / 'metal_route_probe.c'),
            '-ldl', '-lm', '-o', str(route_bin),
        ], check=True)

        env = dict(os.environ, MESA_SHADER_CACHE_DISABLE='true')
        if args.icd:
            env['VK_DRIVER_FILES'] = str(Path(args.icd).resolve())
            env['VK_ICD_FILENAMES'] = str(Path(args.icd).resolve())

        # The binary-semaphore case submits to two logical graphics queues.
        # Match the Surface CTS process on single-render-engine Lunar Lake.
        t0 = time.monotonic()
        deqp_res = subprocess.run([
            str(deqp_bin),
            f'--deqp-archive-dir={archive_dir}',
            f'--deqp-caselist-file={active_file}',
            f'--deqp-log-filename={qpa_path}',
            '--deqp-shadercache=disable',
            '--deqp-log-images=disable',
            '--deqp-log-shader-sources=disable',
        ], cwd=tmp, env=dict(env, ANV_QUEUE_OVERRIDE='gc=2'), capture_output=True, text=True, timeout=args.timeout)
        deqp_dur_s = round(time.monotonic() - t0, 2)

        qpa_map = parse_qpa(qpa_path.read_text(errors='replace')) if qpa_path.is_file() else {}
        route_res = subprocess.run(
            [str(route_bin), '--spirv-only', '--shaders', str(shader_dir)],
            env=env, capture_output=True, text=True, timeout=60,
        )
        metal_records = [
            json.loads(line) for line in route_res.stdout.splitlines()
            if line.strip().startswith('{')
        ]
        metal_cases = [r for r in metal_records if r.get('schema') == 'bsxe-vk-cts/1']
        metal_summary = next((r for r in metal_records if r.get('schema') == 'bsxe-vk-cts-summary/1'), None)

        missing_qpa = [c for c in cases if c not in qpa_map]
        failed_qpa = [c for c, st in qpa_map.items() if st not in QPA_OK_CODES]
        ok = (
            deqp_res.returncode == 0 and not missing_qpa and not failed_qpa and
            any(st == 'Pass' for st in qpa_map.values()) and
            route_res.returncode == 0 and metal_summary is not None and metal_summary.get('pass') is True and
            bool(metal_cases) and all(r.get('pass') is True and r.get('executed') is True for r in metal_cases)
        )
        doc = {
            'schema': 'bsxe-linux-vk-cts/1',
            'issue': '#481',
            'platform': 'Linux',
            'kernel_release': platform.release(),
            'pci_id': dev_info['pci_id'],
            'pass': ok,
            'deqp_exit': deqp_res.returncode,
            'deqp_duration_s': deqp_dur_s,
            'deqp_results': qpa_map,
            'metal_cases': metal_cases,
        }
        out_path = Path(args.output).resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(doc, indent=2) + '\n')
        return 0 if ok else 1


def cmd_compare(args) -> int:
    linux_doc = json.loads(Path(args.linux).read_text())
    xnu_path = Path(args.xnu).resolve()
    xnu_doc = json.loads(xnu_path.read_text())
    expected_cases = active_caselist(
        Path(args.caselist) if args.caselist else CASELIST_PATH,
        Path(args.skips) if args.skips else SKIPS_PATH,
    )

    problems = []
    if linux_doc.get('schema') != 'bsxe-linux-vk-cts/1' or linux_doc.get('platform') != 'Linux':
        problems.append('linux input is not a Linux bsxe-linux-vk-cts/1 report')
    if linux_doc.get('pci_id', '').lower() != args.pci_id.lower():
        problems.append(f'linux pci_id {linux_doc.get("pci_id")!r} != {args.pci_id!r}')
    if linux_doc.get('pass') is not True or linux_doc.get('deqp_exit') != 0:
        problems.append('linux report did not pass')

    uapi = xnu_doc.get('uapi') if isinstance(xnu_doc, dict) else None
    # Everyday suites share global counters with the desktop. Older reports
    # and isolated windows carry a leak verdict instead.
    accounting = (uapi.get('desktop_health') or uapi.get('leak') or {}) if isinstance(uapi, dict) else {}
    if (xnu_doc.get('passed') is not True or xnu_doc.get('verdict') != 'pass' or
            xnu_doc.get('refused_by_prechecks') is not False or not isinstance(uapi, dict) or
            uapi.get('test') != 'vk-cts' or accounting.get('status') != 'pass'):
        problems.append('xnu input is not a passing Surface test-gpu-xe.py uapi --test vk-cts report.json')

    xnu_rounds = (uapi or {}).get('records') or []
    if not xnu_rounds or not isinstance(xnu_rounds[-1], list):
        problems.append('xnu report has no round records')
        round_num = 0
        xnu_last = []
    else:
        round_num = len(xnu_rounds)
        xnu_last = xnu_rounds[-1]

    # Read deqp.exit and deqp.qpa from the exact same final round directory as xnu_rounds[-1] (Finding 3).
    remote_dir = xnu_path.parent / f'round-{round_num}/remote'
    xnu_deqp_exit_path = remote_dir / 'deqp.exit'
    xnu_qpa_path = Path(args.xnu_qpa).resolve() if args.xnu_qpa else (remote_dir / 'deqp.qpa')
    if not xnu_deqp_exit_path.is_file() or xnu_deqp_exit_path.read_text().strip() != '0':
        problems.append(f'missing or non-zero {xnu_deqp_exit_path}')
    if not xnu_qpa_path.is_file():
        problems.append(f'missing XNU QPA log at {xnu_qpa_path}')
        xnu_qpa = {}
    else:
        xnu_qpa = parse_qpa(xnu_qpa_path.read_text(errors='replace'))

    linux_qpa = linux_doc.get('deqp_results') or {}
    deqp_mismatches = []
    deqp_matched = 0
    for c in expected_cases:
        ls = linux_qpa.get(c)
        xs = xnu_qpa.get(c)
        if ls is None or xs is None:
            deqp_mismatches.append({'case': c, 'linux': ls, 'xnu': xs, 'reason': 'missing'})
        elif ls not in QPA_OK_CODES or xs not in QPA_OK_CODES or (ls == 'Pass') != (xs == 'Pass'):
            deqp_mismatches.append({'case': c, 'linux': ls, 'xnu': xs, 'reason': 'status_mismatch'})
        else:
            deqp_matched += 1
    if deqp_mismatches:
        problems.append(f'{len(deqp_mismatches)} dEQP case mismatch(es)')

    linux_metal = {
        r['case']: r for r in (linux_doc.get('metal_cases') or [])
        if isinstance(r, dict) and 'case' in r
    }
    xnu_metal = {
        r['case']: r for r in xnu_last
        if isinstance(r, dict) and r.get('schema') == 'bsxe-vk-cts/1' and 'case' in r
    }
    metal_mismatches = []
    metal_matched = 0
    for spv_case, lrec in sorted(linux_metal.items()):
        xspv = xnu_metal.get(spv_case)
        if (not xspv or not lrec.get('pass') or not lrec.get('executed') or
                not xspv.get('pass') or not xspv.get('executed') or
                not lrec.get('sha256') or lrec.get('sha256') != xspv.get('sha256')):
            metal_mismatches.append({'case': spv_case, 'linux': lrec, 'xnu': xspv})
            continue
        metal_matched += 1
        if spv_case.endswith('.spirv') and 'dual_blend' not in spv_case:
            nir_case = spv_case[:-6] + '.nir'
            xnir = xnu_metal.get(nir_case)
            if (not xnir or not xnir.get('pass') or not xnir.get('executed') or
                    xnir.get('sha256') != lrec.get('sha256')):
                metal_mismatches.append({'case': nir_case, 'linux_spirv_sha256': lrec.get('sha256'), 'xnu': xnir})
            else:
                metal_matched += 1
    if not linux_metal or metal_mismatches:
        problems.append(f'{len(metal_mismatches)} Metal-route mismatch(es) (linux cases: {len(linux_metal)})')

    ok = not problems and deqp_matched == len(expected_cases) and metal_matched > 0
    report = {
        'schema': 'bsxe-vk-cts-compare/1',
        'issue': '#481',
        'pass': ok,
        'round_compared': round_num,
        'expected_deqp_cases': len(expected_cases),
        'matched_deqp_cases': deqp_matched,
        'matched_metal_cases': metal_matched,
        'deqp_mismatches': deqp_mismatches,
        'metal_mismatches': metal_mismatches,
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

    p_run = sub.add_parser('run', help='Run pinned deqp-vk + bsxe-metal-route on Linux Lunar Lake')
    p_run.add_argument('--output', required=True, help='Output JSON path')
    p_run.add_argument('--deqp-binary', required=True, help='Path to compiled Khronos deqp-vk binary')
    p_run.add_argument('--archive-dir', help='Parent directory containing vulkan/ data archive')
    p_run.add_argument('--shaders', required=True, help='Directory containing translated .spv shaders')
    p_run.add_argument('--icd', help='Optional Linux ANV ICD manifest JSON path')
    p_run.add_argument('--caselist', help='Override caselist.txt path')
    p_run.add_argument('--skips', help='Override skips-xnu.txt path')
    p_run.add_argument('--pci-id', default='0x8086:0x64a0', help='Expected DRM render-node PCI vendor:device')
    p_run.add_argument('--timeout', type=int, default=180, help='deqp-vk timeout in seconds')

    p_cmp = sub.add_parser('compare', help='Compare Linux run JSON against Surface test-gpu-xe.py report.json')
    p_cmp.add_argument('--linux', required=True, help='Linux JSON produced by run-vulkan-cts.py run')
    p_cmp.add_argument('--xnu', required=True, help='Surface report.json produced by test-gpu-xe.py uapi --test vk-cts')
    p_cmp.add_argument('--xnu-qpa', help='Optional override path to XNU deqp.qpa')
    p_cmp.add_argument('--caselist', help='Override caselist.txt path')
    p_cmp.add_argument('--skips', help='Override skips-xnu.txt path')
    p_cmp.add_argument('--pci-id', default='0x8086:0x64a0', help='Expected Linux PCI vendor:device')
    p_cmp.add_argument('--output', help='Optional output comparison JSON path')

    args = ap.parse_args(argv)
    return cmd_run(args) if args.cmd == 'run' else cmd_compare(args)


if __name__ == '__main__':
    raise SystemExit(main())
