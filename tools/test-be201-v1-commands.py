#!/usr/bin/env python3
"""Compare the v1 station's firmware submissions from two builds of production C++."""
import argparse
import collections
import difflib
import importlib.util
import io
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BASE = 'bd76bf5133b64508c62b460905e7c995b2e1fbba'
WIFI = Path('kexts/BigSurfWiFi')


def capture(root, out, image, runtime):
    """Use identical device replies, DMA mappings and command-version TLVs in each build."""
    source = root / WIFI / 'src'
    tests = ROOT / WIFI / 'tests'
    runtime.link_production_fixture(out, root)
    runtime.extract_production_members(source / 'MldTxQueue.cpp', 'MldTxQueue',
                                       ('create', 'transmit', 'remove', 'releaseAfterStop'), out / 'V1QueueProduction.inc')
    runtime.extract_production_members(source / 'ItlMld.cpp', 'ItlMld',
                                       ('initializePhy', 'loadNvm', 'transmitSupplicantAuth', 'associateSupplicant', 'commitSupplicantAssociation'), out / 'V1InitProduction.inc')
    # Place the common fixture next to this revision's CNVi header (relative include).
    fixture = out / 'kexts/BigSurfWiFi/tests/LinkSequenceTests.cpp'
    fixture.parent.mkdir(parents=True)
    fixture.write_bytes((tests / fixture.name).read_bytes())
    (out / 'kexts/CNViTopReset.hpp').write_bytes((root / 'kexts/CNViTopReset.hpp').read_bytes())
    binary = out / 'capture'
    subprocess.run(['xcrun', 'clang++', '-std=c++17', '-DBIGSURF_V1_TRACE', '-I', str(out),
                    '-I', str(source), '-I', str(tests), str(fixture), '-o', str(binary)], check=True)
    return subprocess.check_output([str(binary), str(image)], text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', default=BASE, help='original single-link driver revision')
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    args.evidence.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('be201_runtime', ROOT / 'tools/test-be201-runtime.py')
    runtime = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runtime)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        rev = subprocess.check_output(['git', 'rev-parse', '--verify', args.baseline + '^{commit}'],
                                      cwd=ROOT, text=True).strip()
        sources = subprocess.check_output(['git', 'archive', rev, str(WIFI / 'src'), 'kexts/CNViTopReset.hpp'], cwd=ROOT)
        original = work / 'original'
        with tarfile.open(fileobj=io.BytesIO(sources)) as archive:
            archive.extractall(original, filter='data')
        image = work / 'c107.ucode'
        image.write_bytes(subprocess.check_output(['git', '-C', str(ROOT / 'refs/linux-firmware'), 'show',
            'a2dcb924f0897368b0b4f305cbf9808cdda90ce0:intel/iwlwifi/iwlwifi-bz-b0-fm-c0-c107.ucode']))
        traces = []
        for label, root in [('baseline', original), ('candidate', ROOT)]:
            build = work / label
            build.mkdir()
            trace = capture(root, build, image, runtime)
            (args.evidence / (label + '.trace')).write_text(trace)
            traces.append(trace)
        if traces[0] != traces[1]:
            diff = difflib.unified_diff(*(t.splitlines(True) for t in traces), fromfile=rev, tofile='worktree')
            raise SystemExit(''.join(diff))
        counts = collections.Counter()
        for line in traces[0].splitlines():
            if line.startswith('['):
                scenario = line.strip('[]')
            else:
                counts[scenario] += 1
        print('Identical to', rev, dict(counts))


if __name__ == '__main__':
    main()
