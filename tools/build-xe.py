#!/usr/bin/env python3
"""Build the x86_64 BigSurfXe kext candidate. Run with python3 -I.

  python3 -I tools/build-xe.py [--developer-dir <Xcode or Command Line Tools, Apple clang 17 or newer>] \
      --deps build/typecover-deps --kdk build/kdk-25G241-expanded/KDK.pkg/Payload --output <new directory> \
      [--compare <earlier output>] [--stage-profile d0|d1|d2|disp]
  python3 -I tools/build-xe.py --record-warning-counts <finished build>

Compiler (R5a, #826): any Apple clang the config/toolchain.json xe profile accepts (17 or newer, SDK 26 or newer).
The vendored-warning counts are keyed by Apple clang major (build-config.json vendored_warning_tables and each
note's `counts`). Under a major with a table, T-WARN-VENDORED compares every (unit, flag) count exactly and the glue
compiles with -Werror. Under a major without one the build says so, compiles the glue without -Werror (its
diagnostics are shown and counted in T-WARN), and passes T-WARN-VENDORED as a report with the observed counts in
build.json (warning_reference). --record-warning-counts then writes that finished build's counts into
build-config.json as the table for its major (refused when the glue had diagnostics or the sources changed since);
commit the result. S6 links the libclang_rt.cc_kext.a of the clang in use (preflight-xe.py).

Stage profile (build-config.json stage_profiles): d1 (the default, stage_profile_default)
builds a candidate whose service accepts stages 1-6 (-DBSXE_MAX_STAGE=6); d0 builds the armed-idle D0 candidate
that refuses everything above stage 1; d2 (#98) builds the
D1 stages plus sub-stage U, the userspace window: -DBSXE_UAPI=1 for every C unit and every glue C++ unit, and the
profile's `exclude` list (glue/xnu/uapi/bsxe_devfs.cpp replaces shim/nullmoth/xnu/nmx_devfs.cpp; d0/d1 exclude
glue/xnu/uapi instead). The profile is part of input_digest and recorded in build.json (stage_profile, max_stage,
uapi, profile_defines), so tools/test-gpu-xe.py host --with-build (no flag: the default) and T-REPRO compare like
with like. disp (#107) is d2 plus CONFIG_DRM_XE_DISPLAY and the xe display
sources: a profile may add `groups`, replace keys of existing groups (`group_overrides`), add `config` values and
`vendored_warning_notes`; d0/d1/d2 use none of these keys.

Never loads, signs or installs anything. Nothing from refs/ is executed: refs/ is read as data by the sibling
gates (pins, firmware copy). The sibling tools are loaded with runpy (tools/build-display.py model) and used as
they are: preflight-xe.py (S0 inputs, pins; S3 firmware; S5 dependency gates), vendor-xe.py (S1 T-PROV),
fork-xe.py (S2 T-FORK), audit-xe.py (S7-S9).

Layout: everything is built in <output>.work (all compiler paths relative to it, so .d files, objects and
__FILE__ strings do not depend on the directory name) and the directory is renamed to <output> only when every
verdict passes (tools/build-power.py:90-93). On failure <output>.work keeps build.json, logs/ and objects.

  src/      kext-relative copy of vendor/, shim/, glue/ with the fork edits applied, plus the
            repository files listed in build-config.json repo_sources at their repository paths (drivers/GPU)
  gen/      generated/xe_wa_oob.{c,h}, compat/ wrappers, bsxe_fwblob.S, the host WA generator
  fw/       firmware copied and hash-checked by preflight-xe check_firmware
  obj/      one .o and .d per unit at its kext-relative path
  logs/     per-unit stderr, step logs
  BigSurfXe_all.o, BigSurfXe.kext, build.json, commands.json

build.json: input_digest, verdicts [{check, pass, details}; the S5 and S7-S9 audit results also
carry `audit`, the producing function], artifacts {bundle, all_object, work, depfiles}, candidate_only true,
hardware_qualified false.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / 'kexts/BigSurfXe'
TOOLS = ROOT / 'tools'
REFS = ROOT / 'refs'
REFS_LOCK = ROOT / 'refs.lock'
CONFIG = KEXT / 'build-config.json'
EDITS = KEXT / 'fork_edits.py'
FW_LOCK = KEXT / 'firmware/firmware.lock'
PROVENANCE = KEXT / 'provenance.tsv'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
COPIED_TREES = ('vendor', 'shim', 'glue')
POWER_LINK_HEADER = 'kexts/BigSurfPower/Link.hpp'
POWER_STANDBY_HEADER = 'kexts/BigSurfPower/BigSurfXeStandbyABI.h'
SIBLINGS = ('preflight-xe.py', 'vendor-xe.py', 'fork-xe.py', 'audit-xe.py')
FW_MAX_ENTRIES = 8          # Includes the sentinel. See kMaxEntries in glue/xnu/platform/bsxe_firmware.cpp.
FW_ENTRY_BYTES = 56
DIAGNOSTIC = re.compile(r'^(?P<file>[^:\n]+):(?P<line>\d+):(?P<col>\d+): (?P<kind>warning|error|fatal error): '
                        r'(?P<msg>.*?)(?: \[(?P<flag>-W[^\],]+)[^\]]*\])?$')
# Only --provisional-info-plist uses this fallback for diagnostic audits.
PLAN_INFO = {
    'CFBundleDevelopmentRegion': 'English', 'CFBundleExecutable': 'BigSurfXe',
    'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'CFBundleInfoDictionaryVersion': '6.0',
    'CFBundleName': 'BigSurfXe', 'CFBundlePackageType': 'KEXT', 'CFBundleShortVersionString': '0.1.0',
    'CFBundleVersion': '0.1.0', 'OSBundleCompatibleVersion': '0.1.0',
    'IOKitPersonalities': {'BigSurfXe': {'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'IOClass': 'BigSurfXe',
                                         'IOMatchCategory': 'BigSurfXe', 'IOProviderClass': 'IOResources',
                                         'IOResourceMatch': 'IOKit'}},
    'OSBundleLibraries': {'com.apple.iokit.IOPCIFamily': '2.9', 'com.apple.kpi.bsd': '8.0.0',
                          'com.apple.kpi.iokit': '8.0.0', 'com.apple.kpi.libkern': '8.0.0',
                          'com.apple.kpi.mach': '8.0.0', 'com.apple.kpi.unsupported': '8.0.0'},
    'OSBundleRequired': 'Root',
}


class StepFailed(Exception):
    """A step's verdicts failed or its input was unusable; the build stops before the next step."""


def sha256(path):
    hasher = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def verdict(check, passed, details=None, **extra):
    record = {'check': check, 'pass': bool(passed), 'details': details if details is not None else {}}
    record.update(extra)
    return record


def load_sibling(name):
    return runpy.run_path(str(TOOLS / name), run_name='build_xe_' + name.replace('-', '_').replace('.py', ''))


def kext_files():
    """Build inputs from the kext tree: sources, tables and locks; not README.md or host-test trees."""
    files = []
    for path in sorted(KEXT.rglob('*')):
        if not path.is_file() or path.name == '.DS_Store':
            continue
        rel = path.relative_to(KEXT)
        if rel.parts[0] == 'tests' and rel.parts[:2] != ('tests', 'abi'):
            continue
        if rel.as_posix() == 'README.md':
            continue
        files.append(path)
    return files


class Unit:
    def __init__(self, group, rel):
        self.group = group
        self.rel = rel                                          # kext-relative source path
        self.lang = group['lang']
        self.origin = group['origin']
        stem = str(PurePosixPath(rel).with_suffix(''))      # obj/<dir>/<name>.o: audit-xe finds objects by name
        self.obj = 'obj/' + stem + '.o'
        self.dep = 'obj/' + stem + '.d'
        self.log = 'logs/compile/' + rel + '.stderr'
        self.argv = None
        self.returncode = None
        self.diagnostics = []
        self.first_error = None


class Build:
    def __init__(self, args):
        self.args = args
        self.output = args.output.absolute()
        self.work = self.output.parent / (self.output.name + '.work')
        self.config = json.loads(CONFIG.read_text())
        self.verdicts = []
        self.steps = []
        self.commands = []
        self.facts = None
        self.env = None
        self.units = []
        self.landing = []
        self.generated = {}
        self.objects = []
        self.depfiles = []
        self.bundle = None
        self.all_object = None
        self.input_digest = None
        self.inputs = {}
        profiles = self.config['stage_profiles']
        # A Build made only for abi_flags() of a finished build (tools/test-gpu-xe.py DRIVER passes output and deps)
        # takes that build's profile from its build.json.
        self.stage_profile = getattr(args, 'stage_profile', None)
        finished = self.output / 'build.json'
        if self.stage_profile is None and finished.is_file():
            self.stage_profile = json.loads(finished.read_text()).get('stage_profile')
        self.stage_profile = self.stage_profile or self.config['stage_profile_default']
        if self.stage_profile not in profiles:
            raise SystemExit(f'build-xe: unknown stage profile {self.stage_profile!r} (have {sorted(profiles)})')
        self.profile = profiles[self.stage_profile]
        self.boot_replay_test = bool(getattr(args, 'boot_replay_test', False))
        if finished.is_file() and not self.boot_replay_test:
            self.boot_replay_test = bool(json.loads(finished.read_text()).get('boot_replay_test', False))
        if self.boot_replay_test and self.stage_profile != 'd2':
            raise SystemExit('build-xe: --boot-replay-test requires d2')
        self.max_stage = int(self.profile['BSXE_MAX_STAGE'])
        self.uapi = int(self.profile.get('BSXE_UAPI', 0))
        self.groups = self.profile_groups()
        # firmware table: build-config firmware.lock, or the profile's own (disp adds the display DMC, #107)
        self.fw_lock = KEXT / self.profile.get('firmware_lock', self.config['firmware']['lock'])
        self.provisional_plist = False

    # ------------------------------------------------------------ helpers

    def log(self, message):
        print(message, flush=True)

    def run(self, argv, *, log, cwd=None, check=True):
        argv = [str(a) for a in argv]
        self.commands.append({'log': log, 'cwd': str(cwd or self.work), 'argv': argv})
        result = subprocess.run(argv, cwd=cwd or self.work, env=self.env, capture_output=True, text=True)
        path = self.work / 'logs' / (log + '.log')
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('$ ' + ' '.join(argv) + '\n--- stdout\n' + result.stdout + '--- stderr\n' + result.stderr
                        + f'--- exit {result.returncode}\n')
        if check and result.returncode != 0:
            raise StepFailed(f'{log}: exit {result.returncode}: {result.stderr.strip()[-2000:]}')
        return result

    def add(self, results, *, relabel=None, audit=None):
        """Record verdicts. `audit` tags each with the S5/S7-S9 audit function that produced it, so
        tools/test-gpu-xe.py host reports those audits from build.json instead of running them again."""
        for item in results:
            item = dict(item)
            if relabel:
                item['check'] = relabel.get(item['check'], item['check'])
            if audit:
                item['audit'] = audit
            self.verdicts.append(item)
        return results

    def require(self, results, step):
        failed = [r['check'] for r in results if not r['pass']]
        if failed:
            raise StepFailed(f'{step}: failed {sorted(set(failed))}')

    def expand(self, word):
        facts = self.facts or {}
        mks = Path(self.args.deps).absolute() / 'MacKernelSDK'
        return (word.replace('@sdk', facts.get('sdk_path', ''))
                    .replace('@mksroot', str(mks))
                    .replace('@mks', str(mks / 'Headers'))
                    .replace('@cc_kext', facts.get('cc_kext', {}).get('path', ''))
                    .replace('@work', str(self.work.resolve()))
                    .replace('@gen', 'gen'))

    def src(self, rel):
        return 'src/' + rel

    # ------------------------------------------------------------ S0 inputs

    def s0_inputs(self):
        self.pre = load_sibling('preflight-xe.py')
        try:
            self.facts = self.pre['verify_inputs'](self.args.developer_dir, self.args.deps, self.args.kdk,
                                                   sdk=self.args.sdk)
        except Exception as error:
            self.add([verdict('T-INPUTS', False, {'error': f'{type(error).__name__}: {error}'})])
            raise StepFailed(f'S0 inputs: {error}')
        self.env = dict(self.facts['env'])
        self.env['ZERO_AR_DATE'] = '1'
        self.clang_major = self.facts['clang_major']
        self.warning_table = self.config['vendored_warning_tables'].get(str(self.clang_major))
        if self.warning_table is None:
            self.log(f'build-xe: no vendored-warning reference for Apple clang {self.clang_major} (build-config.json '
                     f'vendored_warning_tables has {sorted(self.config["vendored_warning_tables"], key=int)}): the glue '
                     'compiles without -Werror and the warning counts are reported, not compared')
        shown = {k: v for k, v in self.facts.items() if k not in ('env', 'profile')}
        shown['profile_target'] = self.facts['profile']['target']
        self.add([verdict('T-INPUTS', True, shown)])
        pins = self.add(self.pre['check_pins'](REFS_LOCK, REFS))
        self.require(pins, 'S0 pins')
        self.compute_input_digest()

    def compute_input_digest(self):
        names = {}
        for path in kext_files():
            names[str(path.relative_to(ROOT))] = sha256(path)
        for name in ('build-xe.py',) + SIBLINGS:
            names['tools/' + name] = sha256(TOOLS / name)
        names[POWER_LINK_HEADER] = sha256(ROOT / POWER_LINK_HEADER)
        names[POWER_STANDBY_HEADER] = sha256(ROOT / POWER_STANDBY_HEADER)
        for rel in self.config.get('repo_sources', []):
            names[rel] = sha256(ROOT / rel)
        names['drivers/TypeCover/build/validation.py'] = sha256(ROOT / 'drivers/TypeCover/build/validation.py')
        facts = self.facts
        identity = {'xcode': facts['xcode'], 'xcode_build': facts['xcode_build'], 'clang': facts['clang'],
                    'sdk_version': facts['sdk_version'], 'cc_kext_sha256': facts['cc_kext']['sha256'],
                    'mackernelsdk_commit': facts['mackernelsdk']['commit'],
                    'mackernelsdk_archive_sha256': facts['mackernelsdk']['archive_sha256'],
                    'libkmod_sha256': facts['mackernelsdk']['libkmod_sha256'],
                    'firmware_lock_sha256': sha256(self.fw_lock),
                    'stage_profile': self.stage_profile, 'max_stage': self.max_stage}
        hasher = hashlib.sha256()
        for name in sorted(names):
            hasher.update(name.encode() + b'\0' + bytes.fromhex(names[name]))
        if self.boot_replay_test:
            identity['boot_replay_test'] = True
        hasher.update(json.dumps(identity, sort_keys=True).encode())
        self.inputs = {'files': len(names), 'identity': identity}
        self.input_files = names
        self.input_digest = hasher.hexdigest()
        glue = hashlib.sha256()
        for name in sorted(n for n in names if n.startswith('kexts/BigSurfXe/glue/')):
            glue.update(name.encode() + b'\0' + bytes.fromhex(names[name]))
        self.identity_values = {'input_digest': self.input_digest, 'glue_sha256': glue.hexdigest(),
                                'fork_sha256': names['kexts/BigSurfXe/fork_edits.py']}

    # ------------------------------------------------------------ S1 provenance

    def s1_provenance(self):
        vendor = load_sibling('vendor-xe.py')
        results = self.add(vendor['verify'](ROOT))
        self.require(results, 'S1 T-PROV')

    # ------------------------------------------------------------ S2 work copy + fork edits

    def s2_fork(self):
        src = self.work / 'src'
        for tree in COPIED_TREES:
            shutil.copytree(KEXT / tree, src / tree, symlinks=True,
                            ignore=shutil.ignore_patterns('.DS_Store'))
        # Cross-kext calls use headers copied into the isolated source tree, so the build digest covers both ABI owners.
        shutil.copyfile(ROOT / POWER_LINK_HEADER, src / 'glue/include/BigSurfPowerLink.hpp')
        shutil.copyfile(ROOT / POWER_STANDBY_HEADER, src / 'glue/include/BigSurfPowerStandbyABI.h')
        for rel in self.config.get('repo_sources', []):
            origin = ROOT / rel
            if not origin.is_file() or origin.is_symlink() or rel.startswith(('/', 'refs/', 'kexts/')) or '..' in rel:
                raise StepFailed(f'repo_sources entry is not a plain repository file: {rel}')
            (src / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(origin, src / rel)
        links = [str(p) for p in src.rglob('*') if p.is_symlink()]
        if links:
            raise StepFailed('symlinks in the copied trees: ' + ', '.join(links[:5]))
        fork = load_sibling('fork-xe.py')
        try:
            applied = fork['apply'](EDITS, src)
        except Exception as error:   # ForkError: nothing was written
            self.add([verdict('T-FORK', False, {'action': 'apply', 'error': f'{type(error).__name__}: {error}'})])
            raise StepFailed(f'S2 fork apply: {error}')
        self.add([verdict('T-FORK-APPLY', all(r['pass'] for r in applied),
                          {'ids': [r['details']['id'] for r in applied]})])
        checked = self.add(fork['check'](EDITS, src))
        self.require(checked, 'S2 T-FORK')

    # ------------------------------------------------------------ S3 generation, firmware, fw blob

    def s3_generate(self):
        gen = self.work / 'gen'
        (gen / 'generated').mkdir(parents=True)
        wa = self.config['wa_oob']
        tool = 'gen/tools/xe_gen_wa_oob'
        (gen / 'tools').mkdir()
        self.run(['/usr/bin/xcrun', 'clang', '-isysroot', self.facts['sdk_path'], *wa['host_flags'],
                  self.src(wa['generator']), '-o', tool], log='s3/wa-generator-build')
        # One run (AUDIT-OV F-17). Determinism needs no second run here: the outputs must equal the hashes
        # pinned in build-config.json wa_oob.expected, and T-REPRO compares a second full build's binary.
        files = [f'gen/{o}' for o in wa['outputs']]
        self.run([tool, *[self.src(r) for r in wa['rules']], *files], log='s3/wa-generator-run1')
        outputs = {f: sha256(self.work / f) for f in files}
        self.generated.update(outputs)
        expected = wa['expected']
        hashes_ok = all(outputs.get(f'gen/{o}') == expected[o] for o in wa['outputs'])
        rules = set()
        for rule_file in wa['rules']:
            for line in (self.work / self.src(rule_file)).read_text().splitlines():
                if line and line[0] not in ' \t#':
                    rules.add(line.split()[0])
        header = (self.work / 'gen/generated/xe_wa_oob.h').read_text()
        entries = re.findall(r'^\s+XE_WA_OOB_\w+ = \d+,', header, re.M)
        count = re.search(r'_XE_WA_OOB_COUNT = (\d+)', header)
        counts_ok = (len(rules) == expected['rules'] == len(entries)
                     and count is not None and int(count.group(1)) == len(rules))
        self.add([verdict('T-WA-OOB', hashes_ok and counts_ok,
                          {'outputs': outputs, 'expected': expected,
                           'hashes_match_expected': hashes_ok, 'rule_names': len(rules),
                           'header_entries': len(entries), 'header_count': count and int(count.group(1))})])

        compat = self.work / 'src/glue/include/bsxe_build_compat.h'
        for header, spec in sorted(self.config.get('compat_headers', {}).items()):
            path = gen / 'compat' / header
            path.parent.mkdir(parents=True, exist_ok=True)
            section = spec['section']
            if not re.fullmatch(r'[A-Z0-9_]+', section):
                raise StepFailed(f'bad compat section name {section!r}')
            rel = os.path.relpath(compat, path.parent)
            lines = ['/* SPDX-License-Identifier: MIT */',
                     f'/* Generated by tools/build-xe.py (build-config.json compat_headers): {spec["reason"]}. */',
                     '/* The declarations are in glue/include/bsxe_build_compat.h, section ' + section + '. */']
            if spec.get('next'):
                lines += [f'#define BSXE_COMPAT_{section}_BEFORE', f'#include "{rel}"',
                          f'#include_next <{spec["next"]}>', f'#define BSXE_COMPAT_{section}_AFTER',
                          f'#include "{rel}"']
            else:
                lines += [f'#define BSXE_COMPAT_{section}', f'#include "{rel}"']
            path.write_text('\n'.join(lines) + '\n')
            self.generated[f'gen/compat/{header}'] = sha256(path)

        fw = self.add(self.pre['check_firmware'](self.fw_lock, REFS, self.work / 'fw', refs_lock=REFS_LOCK))
        self.require(fw, 'S3 firmware')
        self.write_fwblob()

    def write_fwblob(self):
        rows = self.pre['read_firmware_lock'](self.fw_lock)
        if len(rows) + 1 > FW_MAX_ENTRIES:
            raise StepFailed(f'firmware table has {len(rows)} entries; the lookup reads at most {FW_MAX_ENTRIES}')
        symbol = self.config['firmware']['table_symbol']
        lines = [f'/* Generated by tools/build-xe.py from {self.fw_lock.relative_to(ROOT).as_posix()}. Do not edit. */',
                 f'/* {symbol}: {{name, data, size, sha256[32]}} x {len(rows)}, then an all-zero (null-name) entry */',
                 '\t.section __DATA,__const', '\t.p2align 3', f'\t.globl {symbol}', f'\t.private_extern {symbol}',
                 f'{symbol}:']
        for index, row in enumerate(rows):
            digest = bytes.fromhex(row['sha256'])
            lines += [f'\t.quad Lbsxe_fw_name{index}', f'\t.quad Lbsxe_fw_data{index}', f'\t.quad {int(row["size"])}',
                      '\t.byte ' + ','.join(f'0x{b:02x}' for b in digest[:16]),
                      '\t.byte ' + ','.join(f'0x{b:02x}' for b in digest[16:])]
        lines += ['\t.quad 0', '\t.quad 0', '\t.quad 0', '\t.quad 0, 0, 0, 0']
        for index, row in enumerate(rows):
            name = row['name']
            if not re.fullmatch(r'[A-Za-z0-9_./-]+', name):
                raise StepFailed(f'firmware name not safe for the assembler: {name!r}')
            lines += [f'Lbsxe_fw_name{index}:', f'\t.asciz "{name}"']
        for index, row in enumerate(rows):
            lines += ['\t.p2align 6', f'Lbsxe_fw_data{index}:', f'\t.incbin "fw/{row["name"]}"']
        source = self.work / 'gen/bsxe_fwblob.S'
        source.write_text('\n'.join(lines) + '\n')
        self.generated['gen/bsxe_fwblob.S'] = sha256(source)
        obj = 'obj/gen/bsxe_fwblob.o'
        (self.work / 'obj/gen').mkdir(parents=True, exist_ok=True)
        result = self.run(['/usr/bin/xcrun', 'clang', *[self.expand(w) for w in self.config['asm_flags']],
                           'gen/bsxe_fwblob.S', '-o', obj], log='s3/fwblob-assemble')
        self.fwblob = obj
        self.add([verdict('T-FW-BLOB', not result.stderr.strip(),
                          {'source': 'gen/bsxe_fwblob.S', 'object': obj, 'entries': len(rows),
                           'stderr': result.stderr.strip()})])

    # ------------------------------------------------------------ S4 compile

    def profile_groups(self):
        """build-config groups as this stage profile compiles them. A profile may add groups (`groups`) and
        change keys of existing ones (`group_overrides`: {name: {key: value}}, e.g. includes, force_include_sets,
        defines); profiles without these keys (d0, d1, d2) get build-config `groups` unchanged."""
        overrides = self.profile.get('group_overrides', {})
        unknown = sorted(set(overrides) - {g['name'] for g in self.config['groups']})
        if unknown:
            raise SystemExit(f'build-xe: group_overrides for unknown groups {unknown}')
        groups = []
        for group in self.config['groups'] + list(self.profile.get('groups', [])):
            if group['name'] in overrides:
                group = {**group, **overrides[group['name']]}
            groups.append(group)
        return groups

    def profile_config(self):
        """CONFIG_ values: build-config `config`, then the profile's `config` additions, minus the names in the
        profile's `config_off` (disp only; d0/d1/d2 have neither key)."""
        off = set(self.profile.get('config_off', []))
        return {k: v for k, v in {**self.config['config'], **self.profile.get('config', {})}.items() if k not in off}

    def collect_units(self):
        import fnmatch
        src = self.work / 'src'
        seen, stems = {}, {}
        problems = []
        profile_exclude = list(self.profile.get('exclude', []))
        excluded_by_profile = {pattern: [] for pattern in profile_exclude}
        for group in self.groups:
            excluded = set(group.get('exclude', []))
            replaced_dir = group.get('replaced_by_dir')
            replacing = {p.name for p in (src / replaced_dir).glob('*.c')} if replaced_dir else set()
            for pattern in group['sources']:
                for path in sorted(src.glob(pattern)):
                    rel = path.relative_to(src).as_posix()
                    if rel in excluded:
                        continue
                    hits = [p for p in profile_exclude if fnmatch.fnmatchcase(rel, p)]
                    if hits:
                        for pattern in hits:
                            excluded_by_profile[pattern].append(rel)
                        continue
                    if replaced_dir and path.name in replacing and not rel.startswith(replaced_dir + '/'):
                        continue
                    if rel in seen:
                        problems.append(f'{rel} matched by groups {seen[rel]} and {group["name"]}')
                        continue
                    seen[rel] = group['name']
                    stem = PurePosixPath(rel).stem
                    if stem in stems:
                        problems.append(f'object name {stem}.o for {stems[stem]} and {rel}')
                    stems[stem] = rel
                    self.units.append(Unit(group, rel))
        stale = sorted(p for p, hits in excluded_by_profile.items() if not hits)
        if stale:
            problems.append(f'stage profile {self.stage_profile} exclude patterns match no source: {stale}')
        self.profile_excluded = {p: sorted(hits) for p, hits in excluded_by_profile.items()}
        listed = (set(self.config.get('replaced', [])) | set(self.config.get('excluded', []))
                  | set(self.profile.get('replaced', [])))
        compiled_listed = sorted(listed & set(seen))
        if compiled_listed:
            problems.append(f'replaced/excluded files would be compiled: {compiled_listed}')
        if problems:
            raise StepFailed('unit selection: ' + '; '.join(problems))

    def include_args(self, group):
        args = []
        src = self.work / 'src'
        for name in group['includes']:
            for entry in self.config['include_sets'][name]:
                directory = entry['dir']
                if directory.startswith('@'):
                    path = self.expand(directory)
                else:
                    if not (src / directory).is_dir():
                        if entry.get('optional'):
                            continue
                        raise StepFailed(f'include directory missing: {directory}')
                    path = self.src(directory)
                args += ['-isystem' if entry['system'] else '-I', path]
        return args

    def search_order(self, group):
        """Kext-relative include directories in clang's search order: every -I before any -isystem."""
        user, system = [], []
        for name in group['includes']:
            for entry in self.config['include_sets'][name]:
                if entry['dir'].startswith('@') or not (self.work / 'src' / entry['dir']).is_dir():
                    continue
                (system if entry['system'] else user).append(entry['dir'])
        return user + system

    def force_include_name(self, group, header):
        """The name under which `-include` finds `header` through the search path, so that a vendored header
        found in an -isystem directory is a system header (its diagnostics do not count against glue units).
        Refuses a name that the search path would resolve to a different file."""
        if header.startswith('@gen'):
            return self.expand(header)          # generated BigSurf header (gen/compat): a user header
        key = (group['name'], header)
        cache = self.__dict__.setdefault('_force_names', {})
        if key in cache:
            return cache[key]
        order = self.search_order(group)
        src = self.work / 'src'
        for directory in order:
            if header.startswith(directory + '/'):
                name = header[len(directory) + 1:]
                first = next((d for d in order if (src / d / name).is_file()), None)
                if first != directory:
                    raise StepFailed(f'force include {header}: {name} resolves to {first}/{name} first')
                cache[key] = name
                return name
        raise StepFailed(f'force include {header} is not under an include directory of group {group["name"]}')

    def unit_argv(self, unit):
        cfg = self.config
        group = unit.group
        name = group['name']
        if unit.lang == 'c':
            argv = ['/usr/bin/xcrun', 'clang', *[self.expand(w) for w in cfg['c_flags']]]
            argv += self.glue_flags(cfg['glue_warnings']) if unit.origin == 'glue' else cfg['vendored_warnings']
        else:
            argv = ['/usr/bin/xcrun', 'clang++', *[self.expand(w) for w in cfg['cxx_flags']]]
            argv += self.glue_flags(cfg['glue_cxx_warnings']) if unit.origin == 'glue' else cfg['vendored_cxx_warnings']
        if unit.origin != 'glue':
            argv += [s['flag'] for s in cfg['suppressions']
                     if s['scope'] == 'unit' and name in s['groups']]
            argv += [s['flag'] for s in cfg['suppressions']
                     if s['scope'] == 'file' and unit.rel in s.get('files', [])]
        if unit.origin == 'glue':
            for macro, source in sorted(cfg['glue_identity_defines'].items()):
                if macro != 'notes':
                    argv.append(f'-D{macro}="{self.identity_values[source]}"')
            if unit.lang == 'cxx':
                argv += self.stage_defines()
        if unit.lang == 'c':
            argv += cfg['defines']
            argv += self.uapi_defines()   # every C unit: the E-D2-* fork edits are written under #if BSXE_UAPI
            argv += cfg['units'][group['unit']]['defines']
            argv += group.get('defines', [])
            argv += [f'-DCONFIG_{k}={v}' for k, v in self.profile_config().items()]
            headers = list(cfg['force_includes']['c'])
            for extra in group.get('force_include_sets', []):
                headers += cfg['force_includes'][extra]
            for header in headers:
                argv += ['-include', self.force_include_name(group, header)]
        else:
            argv += cfg['cxx_defines']
        argv += self.include_args(group)
        argv += ['-MD', '-MF', unit.dep, '-c', self.src(unit.rel), '-o', unit.obj]
        return argv

    def glue_flags(self, warnings):
        """The glue warning flags: with -Werror only under an Apple clang major that has a warning table."""
        return list(warnings) if self.warning_table is not None else [w for w in warnings if w != '-Werror']

    def compile_one(self, unit):
        (self.work / unit.obj).parent.mkdir(parents=True, exist_ok=True)
        (self.work / unit.log).parent.mkdir(parents=True, exist_ok=True)
        result = subprocess.run(unit.argv, cwd=self.work, env=self.env, capture_output=True, text=True)
        unit.returncode = result.returncode
        (self.work / unit.log).write_text(result.stderr)
        for line in result.stderr.splitlines():
            match = DIAGNOSTIC.match(line)
            if match:
                unit.diagnostics.append({'file': match['file'], 'line': int(match['line']),
                                         'kind': match['kind'], 'flag': match['flag'], 'msg': match['msg']})
        unit.stderr_empty = not result.stderr.strip()
        unit.first_error = next((line.strip() for line in result.stderr.splitlines() if 'error:' in line), None)
        return unit

    def is_landing(self, unit):
        return any(unit.rel.startswith(d.rstrip('/') + '/') for d in self.config.get('landing_dirs', {}))

    def s4_compile(self):
        self.collect_units()
        for unit in self.units:
            unit.argv = self.unit_argv(unit)
            self.commands.append({'log': unit.log, 'cwd': str(self.work), 'argv': unit.argv})
        jobs = self.args.jobs or os.cpu_count() or 4
        self.log(f'S4: compiling {len(self.units)} units with {jobs} jobs')
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            list(pool.map(self.compile_one, self.units))
        failed = [u for u in self.units if u.returncode != 0]
        landing = [u for u in failed if self.is_landing(u)]
        hard = [u for u in failed if not self.is_landing(u)]
        self.landing = landing
        built = [u for u in self.units if u.returncode == 0]
        self.objects = [u.obj for u in built]
        self.depfiles = [u.dep for u in built]

        def errors(units):
            return {u.rel: [f'{d["file"]}:{d["line"]}: {d["msg"]}' for d in u.diagnostics
                            if d['kind'] != 'warning'][:12] for u in units}

        by_group = {}
        for unit in self.units:
            entry = by_group.setdefault(unit.group['name'], {'units': 0, 'ok': 0, 'failed': 0, 'landing': 0})
            entry['units'] += 1
            if unit.returncode == 0:
                entry['ok'] += 1
            elif self.is_landing(unit):
                entry['landing'] += 1
            else:
                entry['failed'] += 1
        self.add([verdict('T-COMPILE', not hard, {'units': len(self.units), 'compiled': len(built),
                                                  'by_group': by_group, 'failed': errors(hard)})])
        self.add([verdict('T-LANDING', True, {'dirs': self.config.get('landing_dirs', {}),
                                              'failed_units': errors(landing)}, report_only=True)])
        self.warn_verdicts()
        if hard:
            for line in compile_error_summary(hard):
                self.log(line)
            raise StepFailed(f'S4: {len(hard)} units failed to compile')

    def warn_verdicts(self):
        glue_dirty, landing_dirty = {}, {}
        vendored = {'by_flag': {}, 'by_file': {}, 'total': 0}
        for unit in self.units:
            if unit.returncode != 0 and self.is_landing(unit):
                continue
            if unit.origin == 'glue':
                if not unit.stderr_empty:
                    target = landing_dirty if self.is_landing(unit) else glue_dirty
                    target[unit.rel] = [f'{d["file"]}:{d["line"]}: {d["kind"]}: {d["msg"]}'
                                            + (f' [{d["flag"]}]' if d['flag'] else '')
                                            for d in unit.diagnostics][:20] or ['non-empty stderr']
                continue
            for d in unit.diagnostics:
                if d['kind'] != 'warning':
                    continue
                flag = d['flag'] or '(none)'
                vendored['total'] += 1
                vendored['by_flag'][flag] = vendored['by_flag'].get(flag, 0) + 1
                per = vendored['by_file'].setdefault(unit.rel, {})
                per[flag] = per.get(flag, 0) + 1
        vendored['by_flag'] = dict(sorted(vendored['by_flag'].items(), key=lambda kv: -kv[1]))
        vendored['by_file'] = dict(sorted(vendored['by_file'].items()))
        bad_suppressions = [s for s in self.config['suppressions']
                            if not s.get('reason') or not s.get('source') or not s.get('flag')]
        reference = self.warning_table is not None
        self.add([verdict('T-WARN', (not glue_dirty or not reference) and not bad_suppressions,
                          {'policy': self.config['warning_policy'], 'glue_units_with_diagnostics': glue_dirty,
                           'glue_werror': reference, 'clang_major': self.clang_major,
                           'suppressions_without_reason': bad_suppressions,
                           'landing_units_with_diagnostics': landing_dirty,
                           'vendored_warnings_total': vendored['total']})])
        if glue_dirty and not reference:
            self.log(f'build-xe: {len(glue_dirty)} glue units have diagnostics under Apple clang {self.clang_major} '
                     '(not fatal without a warning table; T-WARN details list them):')
            for rel, lines in sorted(glue_dirty.items()):
                self.log(f'  {rel}: {lines[0]}' + (f' (+{len(lines) - 1} more)' if len(lines) > 1 else ''))
        import fnmatch
        notes = self.config.get('vendored_warning_notes', []) + self.profile.get('vendored_warning_notes', [])
        major = str(self.clang_major)
        observed = {(unit, flag): n for unit, flags in vendored['by_file'].items() for flag, n in flags.items()}
        covered, uncovered, mismatched, not_compiled = {}, {}, [], []
        # A note for a unit this stage profile does not compile (stage_profiles.<p>.exclude, e.g. the vendored
        # nmx_devfs.cpp in d2) has nothing to count; it is reported, not matched.
        compiled = {u.rel for u in self.units}
        excluded_here = {rel for hits in getattr(self, 'profile_excluded', {}).values() for rel in hits}
        for (unit, flag), n in sorted(observed.items()):
            match = [i for i, note in enumerate(notes)
                     if note['flag'] == flag and fnmatch.fnmatchcase(unit, note['unit'])]
            if not match:
                uncovered[f'{unit} {flag}'] = n
            for i in match[:1]:
                covered[i] = covered.get(i, 0) + n
        for i, note in enumerate(notes):
            matching = [rel for rel in compiled | excluded_here if fnmatch.fnmatchcase(rel, note['unit'])]
            if matching and all(rel in excluded_here for rel in matching):
                not_compiled.append({k: note[k] for k in ('unit', 'flag', 'counts')})
                continue
            if not note.get('reason'):
                mismatched.append({'note': note, 'problem': 'no reason'})
            elif covered.get(i, 0) != note['counts'].get(major, 0):
                mismatched.append({'note': {'unit': note['unit'], 'flag': note['flag'],
                                            'count': note['counts'].get(major, 0)},
                                   'observed': covered.get(i, 0)})
        vendored.update(notes=len(notes), uncovered=uncovered, count_mismatch=mismatched,
                        notes_for_units_not_compiled=not_compiled, clang_major=self.clang_major,
                        reference=self.warning_table)
        if reference:
            self.add([verdict('T-WARN-VENDORED', not uncovered and not mismatched, vendored)])
        else:
            self.add([verdict('T-WARN-VENDORED', True, vendored, report_only=True)])
            self.log(f'build-xe: T-WARN-VENDORED has no reference for Apple clang {self.clang_major}: '
                     f'{vendored["total"]} vendored warnings, {len(uncovered)} (unit, flag) pairs without a note, '
                     f'{len(mismatched)} notes whose clang-{major} count (absent = 0) differs; counts are in '
                     'build.json warning_reference. To make them the reference, after this build passes: '
                     'python3 -I tools/build-xe.py --record-warning-counts <this output>')
        self.warning_reference = {'clang_major': self.clang_major, 'table': self.warning_table,
                                  'glue_werror': reference, 'glue_units_with_diagnostics': sorted(glue_dirty),
                                  'by_file': vendored['by_file'], 'uncovered': uncovered,
                                  'count_mismatch': mismatched}

    # ------------------------------------------------------------ S5 dependency gates

    def s5_dependencies(self):
        facts = self.facts
        allowed = [Path(facts['mackernelsdk']['tree']).absolute(), Path(facts['sdk_path']),
                   Path(facts['toolchain'])]
        results = self.add(self.pre['audit_dependencies'](
            self.work, [self.work / d for d in self.depfiles], self.config, PROVENANCE, allowed_roots=allowed,
            profile=self.profile),
            audit='audit_dependencies')
        headers = {}
        mks = Path(facts['mackernelsdk']['tree']).absolute() / 'Headers'
        for depfile in self.depfiles:
            for word in self.pre['parse_depfile']((self.work / depfile).read_text()):
                path = Path(word)
                if path.is_absolute() and self.pre['inside'](path, mks) and str(path) not in headers:
                    headers[str(path.relative_to(mks))] = None
        self.mks_headers = {rel: sha256(mks / rel) for rel in sorted(headers)}
        self.require(results, 'S5 dependency gates')

    # ------------------------------------------------------------ S6 link + bundle

    def s6_link(self):
        link = self.config['link']
        filelist = self.work / 'objects.txt'
        filelist.write_text('\n'.join(self.objects) + '\n')
        self.all_object = 'BigSurfXe_all.o'
        relocatable = self.run(['/usr/bin/xcrun', *[self.expand(w) for w in link['relocatable']],
                                '-filelist', 'objects.txt', '-o', self.all_object], log='s6/ld-r')
        bundle_cfg = self.config['bundle']
        bundle = self.work / bundle_cfg['name']
        macos = bundle / 'Contents/MacOS'
        macos.mkdir(parents=True)
        binary = f'{bundle_cfg["name"]}/Contents/MacOS/{bundle_cfg["executable"]}'
        result = self.run(['/usr/bin/xcrun', 'clang++', *[self.expand(w) for w in link['final']],
                           self.all_object, self.fwblob, *[self.expand(w) for w in link['libraries']],
                           '-o', binary], log='s6/link')
        quiet = not relocatable.stderr.strip() and not result.stderr.strip()
        self.add([verdict('T-LINK', quiet, {'all_object': self.all_object, 'binary': binary,
                                            'objects': len(self.objects) + 1,
                                            'ld_r_stderr': relocatable.stderr.strip().splitlines()[:40],
                                            'linker_stderr': result.stderr.strip().splitlines()[:40]})])
        self.run(['/usr/bin/lipo', binary, '-verify_arch', 'x86_64'], log='s6/lipo')
        load = self.run(['/usr/bin/xcrun', 'otool', '-l', binary], log='s6/otool-l')
        chained = 'LC_DYLD_CHAINED_FIXUPS' in load.stdout
        self.add([verdict('T-LINK-STATIC', not chained, {'chained_fixups': chained})])
        self.bundle = bundle
        plist = KEXT / bundle_cfg['info_plist']
        if plist.is_file():
            shutil.copyfile(plist, bundle / 'Contents/Info.plist')
            source = str(plist.relative_to(ROOT))
        elif self.args.provisional_info_plist:
            (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(PLAN_INFO, sort_keys=False))
            self.provisional_plist = True
            source = 'provisional (PLAN.md section 3 values written by --provisional-info-plist)'
        else:
            self.add([verdict('T-BUNDLE', False, {'error': 'no Info.plist yet: kexts/BigSurfXe/Info.plist (X6) '
                                                           'is missing; the bundle cannot be assembled'})])
            raise StepFailed('S6: no Info.plist yet')
        self.run(['/usr/bin/plutil', '-lint', bundle / 'Contents/Info.plist'], log='s6/plutil')
        self.add([verdict('T-BUNDLE', not self.provisional_plist,
                          {'bundle': bundle_cfg['name'], 'info_plist': source,
                           'binary_sha256': sha256(self.work / binary),
                           'note': 'diagnostic bundle: Info.plist is not the repository file'
                           if self.provisional_plist else None})])

    # ------------------------------------------------------------ S7-S9 audits

    def s7_s9_audits(self):
        audit = load_sibling('audit-xe.py')
        profile = self.facts['profile']
        kdk, env = self.args.kdk, self.env
        work = self.work
        c_objects = [work / u.obj for u in self.units if u.returncode == 0 and u.lang == 'c']
        objects = [work / o for o in self.objects] + [work / self.fwblob]
        problems = []
        for name, call in (
                ('audit_candidate', lambda: audit['audit_candidate'](
                    self.bundle, work / self.all_object, kdk, profile, env, c_objects=c_objects,
                    objects=objects, deps=self.args.deps)),
                ('audit_abi', lambda: audit['audit_abi'](
                    KEXT, kdk, profile, env, Path(self.facts['mackernelsdk']['tree']),
                    flags=self.abi_flags(), cxx_units=[work / self.src(u.rel) for u in self.units
                                                       if u.returncode == 0 and u.lang == 'cxx'])),
                ('audit_evidence', lambda: audit['audit_evidence'](
                    work, self.bundle, EDITS, self.fw_lock, all_object=work / self.all_object, env=env,
                    stage_profile=self.stage_profile))):
            try:
                self.add(call(), audit=name)
            except Exception as error:
                detail = getattr(error, 'stderr', None)
                self.add([verdict('T-' + name.upper().replace('_', '-'), False,
                                  {'error': f'{type(error).__name__}: {error}',
                                   'stderr': (detail or '')[-3000:]})], audit=name)
                problems.append(name)
        self.metaclass_check(audit, env)
        linked = set(self.objects)
        selftest = [u for u in self.units if u.group['name'] == 'selftest']
        missing = [u.rel for u in selftest if u.obj not in linked]
        self.add([verdict('T-SELFTEST-BUILD', bool(selftest) and not missing,
                          {'units': [u.rel for u in selftest], 'not_linked': missing,
                           'note': 'compiled with the kernel flags and linked into BigSurfXe_all.o; '
                                   'stage-1-only reachability is X11/X6 code, not checked here'})])

    def metaclass_check(self, audit, env):
        """T-METACLASS-IOCLASS: the Info.plist personalities' IOClass metaclasses are defined in the binary
        (REVIEW-1 C5). X9's audit_metaclass, when present, runs as well."""
        info = plistlib.loads((self.bundle / 'Contents/Info.plist').read_bytes())
        binary = self.bundle / 'Contents/MacOS' / info['CFBundleExecutable']
        classes = sorted({p.get('IOClass') for p in (info.get('IOKitPersonalities') or {}).values()
                          if p.get('IOClass')})
        defined = set(self.run(['/usr/bin/xcrun', 'nm', '-jU', binary], log='s9/nm-defined').stdout.split())
        wanted = {c: f'__ZN{len(c)}{c}10gMetaClassE' for c in classes}
        missing = sorted(c for c, sym in wanted.items() if sym not in defined)
        self.add([verdict('T-METACLASS-IOCLASS', bool(classes) and not missing,
                          {'ioclasses': classes, 'symbols': wanted, 'missing': missing})])
        function = audit.get('audit_metaclass')
        if callable(function):
            import inspect
            offered = {'bundle': self.bundle, 'binary': binary, 'all_object': self.work / self.all_object,
                       'kdk': self.args.kdk, 'profile': self.facts['profile'], 'env': env}
            params = inspect.signature(function).parameters
            try:
                self.add(function(**{k: v for k, v in offered.items() if k in params}))
            except Exception as error:
                self.add([verdict('T-METACLASS', False, {'error': f'{type(error).__name__}: {error}'})])

    def stage_defines(self):
        """-DBSXE_MAX_STAGE (and BSXE_UAPI in d2) for the selected stage profile (glue C++ units)."""
        return [f'-DBSXE_MAX_STAGE={self.max_stage}'] + self.uapi_defines() + (['-DBSXE_BOOT_REPLAY_TEST=1'] if self.boot_replay_test else [])

    def uapi_defines(self):
        """-DBSXE_UAPI=1 in a profile with the D2 window (d2); nothing otherwise, so d0/d1 flags are unchanged."""
        return ['-DBSXE_UAPI=1'] if self.uapi else []

    def abi_flags(self):
        """The glue C++ flags with absolute include paths, for audit-xe's -S / -ast-dump runs."""
        group = next(g for g in self.config['groups'] if g['name'] == 'glue-cxx')
        flags = [self.expand(w) for w in self.config['cxx_flags']] + self.config['cxx_defines'] + self.stage_defines()
        flags += [w for w in self.config['glue_cxx_warnings'] if w != '-Werror']
        for word in self.include_args(group):
            flags.append(str(self.work / word) if word.startswith(('src/', 'gen')) else word)
        return flags

    # ------------------------------------------------------------ S10 build.json

    def compare(self):
        earlier = self.args.compare.absolute()
        info = json.loads((earlier / 'build.json').read_text())
        mine = self.work / 'BigSurfXe.kext/Contents/MacOS/BigSurfXe'
        theirs = earlier / 'BigSurfXe.kext/Contents/MacOS/BigSurfXe'
        a, b = (sha256(mine) if mine.is_file() else None), (sha256(theirs) if theirs.is_file() else None)
        differing = []
        for obj in self.objects:
            other = earlier / obj
            if not other.is_file() or sha256(other) != sha256(self.work / obj):
                differing.append(obj)
        ok = info.get('input_digest') == self.input_digest and a is not None and a == b
        self.add([verdict('T-REPRO', ok, {'earlier': str(earlier), 'input_digest': [info.get('input_digest'),
                                                                                    self.input_digest],
                                          'binary_sha256': [b, a], 'objects_differing': differing[:50],
                                          'objects_differing_count': len(differing)})])

    def write_json(self, failure=None):
        final = self.output if failure is None else self.work
        def at(rel):
            return str(final / rel) if rel else None
        record = {
            'schema': 1, 'tool': 'tools/build-xe.py', 'tool_sha256': sha256(Path(__file__)),
            'candidate_only': True, 'hardware_qualified': False, 'installation_performed': False,
            'pass': failure is None and not self.landing and all(v['pass'] for v in self.verdicts),
            'failure': failure, 'provisional_info_plist': self.provisional_plist,
            'candidate_complete': not self.landing,
            'stage_profile': self.stage_profile, 'max_stage': self.max_stage, 'uapi': bool(self.uapi),
            'boot_replay_test': self.boot_replay_test,
            'profile_defines': self.stage_defines(),
            'profile_excluded': getattr(self, 'profile_excluded', {}),
            'input_digest': self.input_digest, 'inputs': self.inputs,
            'input_files': getattr(self, 'input_files', {}),
            'toolchain': {k: v for k, v in (self.facts or {}).items() if k not in ('env', 'profile')},
            'warning_reference': getattr(self, 'warning_reference', None),
            'generated': self.generated, 'mackernelsdk_headers': getattr(self, 'mks_headers', {}),
            'steps': self.steps, 'verdicts': self.verdicts,
            'units': [{'source': u.rel, 'group': u.group['name'], 'lang': u.lang, 'origin': u.origin,
                       'object': u.obj, 'exit': u.returncode,
                       'warnings': sum(1 for d in u.diagnostics if d['kind'] == 'warning'),
                       'errors': sum(1 for d in u.diagnostics if d['kind'] != 'warning'),
                       'object_sha256': sha256(self.work / u.obj) if u.returncode == 0 else None}
                      for u in self.units],
            'artifacts': {'bundle': at('BigSurfXe.kext') if self.bundle else None,
                          'all_object': at(self.all_object), 'work': str(final),
                          'depfiles': [str(final / d) for d in self.depfiles]},
            'commands': 'commands.json',
        }
        (self.work / 'commands.json').write_text(json.dumps(self.commands, indent=1) + '\n')
        (self.work / 'build.json').write_text(json.dumps(record, indent=2) + '\n')
        return record

    # ------------------------------------------------------------ driver

    def main(self):
        if self.output.exists() or self.work.exists():
            raise SystemExit(f'build-xe: output or work directory already exists: {self.output}')
        self.work.mkdir(parents=True)
        plan = [('S0', self.s0_inputs), ('S1', self.s1_provenance), ('S2', self.s2_fork), ('S3', self.s3_generate),
                ('S4', self.s4_compile), ('S5', self.s5_dependencies), ('S6', self.s6_link),
                ('S7-S9', self.s7_s9_audits)]
        failure = None
        for name, step in plan:
            started = time.monotonic()
            self.log(f'== {name}')
            try:
                step()
                status = 'ok'
            except StepFailed as error:
                status, failure = 'failed', f'{name}: {error}'
            except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
                # A sibling's fatal input error (ValueError) or a tool failure: recorded, never a traceback
                # without build.json (REVIEW-1 C15).
                status, failure = 'failed', f'{name}: {type(error).__name__}: {error}'
                self.add([verdict('T-STEP-' + name, False, {'error': f'{type(error).__name__}: {error}',
                                                            'stderr': (getattr(error, 'stderr', None) or '')[-3000:]})])
            self.steps.append({'step': name, 'status': status, 'seconds': round(time.monotonic() - started, 1)})
            if failure:
                self.log(f'build-xe: {failure}')
                if not (self.args.keep_going and name in ('S5',)):
                    break
                failure_kept, failure = failure, None
                self.kept_failure = failure_kept
            if self.args.stop_after == name:
                failure = failure or f'stopped after {name} (--stop-after)'
                break
        failure = failure or getattr(self, 'kept_failure', None)
        if self.args.compare and self.bundle:
            self.compare()
        record = self.write_json(failure)
        failed = sorted({v['check'] for v in self.verdicts if not v['pass']})
        self.log(f'build-xe: verdicts {len(self.verdicts)}, failed {failed}')
        if record['pass']:
            self.work.rename(self.output)
            self.write_json_final()
            self.log(f'Built unsigned, unloaded candidate: {self.output / "BigSurfXe.kext"}')
            return 0
        self.log(f'build-xe: FAILED ({failure or "verdicts failed"}); work kept in {self.work}')
        return 1

    def write_json_final(self):
        path = self.output / 'build.json'
        record = json.loads(path.read_text())
        record['artifacts']['work'] = str(self.output)
        path.write_text(json.dumps(record, indent=2) + '\n')


def compile_error_summary(units, shown=6):
    """S4 failure lines a reader can act on: the distinct first error of the failed units, most frequent first,
    each with the first unit showing it and its log (a flag the compiler rejects fails every unit the same way)."""
    groups = {}
    for unit in units:
        message = re.sub(r'^[^:\s]+:\d+:\d+: ', '', unit.first_error or f'exit {unit.returncode}, no error line')
        groups.setdefault(message, []).append(unit)
    ranked = sorted(groups.items(), key=lambda kv: (-len(kv[1]), kv[0]))
    lines = [f'S4: {len(units)} units failed; {len(groups)} distinct first errors:']
    for message, hit in ranked[:shown]:
        lines.append(f'  {len(hit)} units: {message}  (first: {hit[0].rel}; log: {hit[0].log})')
    if len(ranked) > shown:
        lines.append(f'  ... {len(ranked) - shown} more in build.json T-COMPILE and logs/compile/')
    return lines


class RecordRefused(Exception):
    pass


def record_warning_counts(build, config_path=CONFIG, root=ROOT):
    """Write the vendored-warning counts of the finished build BUILD into CONFIG_PATH as the table of its Apple clang
    major (R5a). Every input file must be as the build saw it; returns a one-paragraph summary."""
    import fnmatch
    path = Path(build) / 'build.json'
    if not path.is_file():
        raise RecordRefused(f'no build.json in {build}')
    record = json.loads(path.read_text())
    if not record.get('pass'):
        raise RecordRefused(f'{build} did not pass ({record.get("failure") or "verdicts failed"}); '
                            'record only from a finished build')
    ref = record.get('warning_reference')
    if not ref:
        raise RecordRefused('build.json has no warning_reference (a build from before R5a)')
    major = str(ref['clang_major'])
    if ref['table'] is not None:
        raise RecordRefused(f'Apple clang {major} already has a table; a count change there is a note edited by hand')
    if ref['glue_units_with_diagnostics']:
        raise RecordRefused(f'{len(ref["glue_units_with_diagnostics"])} glue units had diagnostics under Apple clang '
                            f'{major} (first: {ref["glue_units_with_diagnostics"][0]}); a table makes the glue '
                            '-Werror, so make the glue clean first')
    changed = sorted(name for name, digest in record['input_files'].items()
                     if not (root / name).is_file() or sha256(root / name) != digest)
    if changed:
        raise RecordRefused(f'{len(changed)} input files differ from the build (first: {changed[0]}); '
                            'rebuild and record that build')
    config = json.loads(Path(config_path).read_text())
    if major in config['vendored_warning_tables']:
        raise RecordRefused(f'build-config.json already has a table for Apple clang {major}')
    profile = config['stage_profiles'][record['stage_profile']]
    profile_groups = {g['name'] for g in profile.get('groups', [])}
    lists = [config['vendored_warning_notes'], profile.setdefault('vendored_warning_notes', [])]
    notes = [(lst, note) for lst in lists for note in lst]
    compiled = {u['source'] for u in record['units']}
    excluded = {rel for hits in record.get('profile_excluded', {}).values() for rel in hits}
    group_of = {u['source']: u['group'] for u in record['units']}
    covered, added = {}, []
    for unit, flags in sorted(ref['by_file'].items()):
        for flag, n in sorted(flags.items()):
            match = [i for i, (_, note) in enumerate(notes)
                     if note['flag'] == flag and fnmatch.fnmatchcase(unit, note['unit'])]
            if match:
                covered[match[0]] = covered.get(match[0], 0) + n
                continue
            target = lists[1] if group_of.get(unit) in profile_groups else lists[0]
            added.append({'unit': unit, 'flag': flag, 'counts': {major: n},
                          'reason': f'unreviewed: first counted under {record["toolchain"]["clang"]} by '
                                    f'build-xe.py --record-warning-counts'})
            target.append(added[-1])
    written = 0
    for i, (_, note) in enumerate(notes):
        matching = [rel for rel in compiled | excluded if fnmatch.fnmatchcase(rel, note['unit'])]
        if matching and not all(rel in excluded for rel in matching):
            note['counts'][major] = covered.get(i, 0)
            written += 1
    toolchain = record['toolchain']
    config['vendored_warning_tables'][major] = {
        'clang': toolchain['clang'], 'developer_dir': toolchain.get('xcode'), 'sdk_version': toolchain['sdk_version'],
        'stage_profile': record['stage_profile'], 'build': Path(build).name,
        'recorded_by': 'build-xe.py --record-warning-counts'}
    Path(config_path).write_text(json.dumps(config, indent=2, ensure_ascii=False) + '\n')
    return (f'recorded the Apple clang {major} table into {Path(config_path).name}: {written} notes counted, '
            f'{len(added)} new notes marked unreviewed ({", ".join(n["unit"] + " " + n["flag"] for n in added[:5])}'
            f'{" ..." if len(added) > 5 else ""}); review the new reasons and commit')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--developer-dir', type=Path, default=None,
                        help='Xcode or the Command Line Tools with Apple clang 17 or newer (default: DEVELOPER_DIR, '
                             'else xcode-select -p; config/toolchain.json xe, tools/preflight-xe.py)')
    parser.add_argument('--sdk', default='macosx',
                        help='xcrun SDK name (default: macosx; use macosx26.5 for the macOS 26 floor)')
    parser.add_argument('--deps', type=Path, default=DEFAULT_DEPS, help='MacKernelSDK.tar.gz + extracted tree')
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    parser.add_argument('--output', type=Path, help='new directory (must not exist); required to build')
    parser.add_argument('--record-warning-counts', type=Path, metavar='BUILD',
                        help='write the vendored-warning counts of this finished build into '
                             'kexts/BigSurfXe/build-config.json as the table for its Apple clang major; builds nothing')
    parser.add_argument('--jobs', type=int, default=0, help='parallel compiles (default: CPU count)')
    parser.add_argument('--compare', type=Path, help='earlier build output: adds T-REPRO')
    parser.add_argument('--stop-after', choices=('S0', 'S1', 'S2', 'S3', 'S4', 'S5', 'S6'))
    parser.add_argument('--stage-profile', choices=('d0', 'd1', 'd2', 'disp'),
                        help='highest stage the service accepts: d0 = 1 (armed idle), d1 = 6, d2 = 6 plus the '
                             'D2 userspace window (sub-stage U), disp = d2 plus xe display (#107 compile probe); '
                             'default: build-config.json stage_profile_default')
    parser.add_argument('--boot-replay-test', action='store_true',
                        help='build an explicitly identified opt-in S5 terminal replay candidate (d2 only)')
    parser.add_argument('--keep-going', action='store_true',
                        help='continue past failed S5 dependency gates to link and audit (build still fails)')
    parser.add_argument('--provisional-info-plist', action='store_true',
                        help='diagnostic only: without kexts/BigSurfXe/Info.plist, bundle with the PLAN.md section 3 '
                             'values so the audits can run; the build is marked failed (T-BUNDLE)')
    args = parser.parse_args(argv)
    if args.record_warning_counts:
        try:
            print(record_warning_counts(args.record_warning_counts))
        except RecordRefused as e:
            raise SystemExit(f'build-xe --record-warning-counts: refused: {e}')
        return 0
    if args.output is None:
        parser.error('--output is required to build')
    return Build(args).main()


if __name__ == '__main__':
    sys.exit(main())
