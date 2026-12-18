#!/usr/bin/env python3
"""BigSurfXe input, firmware and dependency gates (run with python3 -I).

Nothing here builds, loads or installs anything, and nothing from refs/ is executed: reference trees are read as
data (Git HEAD files, sparse-checkout lists, the firmware blob, license headers).

Functions loaded by tools/build-xe.py with runpy:
  verify_inputs(developer_dir, deps, kdk) -> dict     step S0: toolchain, MacKernelSDK, KDK identity, child env
  check_pins(refs_lock, refs_root) -> list            T-PINS: refs.lock rows checked out at the pinned commit
  check_firmware(lock, refs_root, dest) -> list       step S3: T-FW-SRC/T-FW-COPY/T-FW-LICENSE/T-FW-NOBLOB
  audit_dependencies(work, depfiles, build_config, provenance) -> list   step S5: T-NOREFS, T-GPL, T-CONFIG(-OFF)
  check_tree_licenses(kext_root, provenance) -> list  T-GPL over vendor/ and shim/ (before any compile)
Check functions return [{"check", "pass", "details"}] and raise ValueError on a fatal input error.
"""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / 'kexts/BigSurfXe'
REFS = ROOT / 'refs'
REFS_LOCK = ROOT / 'refs.lock'
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
DEFAULT_DEPS = ROOT / 'build/typecover-deps'

# T-PINS checks both the commit and the checkout layout for each build input.
PINNED_REFS = ('linux-6.14', 'drm-kmod', 'freebsd-src', 'nullmoth-gpuport', 'nullmoth-xe', 'linux-firmware',
               'mackernelsdk')
# The xe profile in config/toolchain.json accepts Xcode or Command Line Tools (#831).
# build-xe.py selects warning thresholds and glue -Werror by Apple clang major and
# links libclang_rt.cc_kext.a from that compiler's resource directory.
# The recorded xcode field holds the package version when xcodebuild is absent.
TOOLCHAIN_PROFILE = 'xe'
CLT_PACKAGE = 'com.apple.pkg.CLTools_Executables'
# Inherited search paths and flags can bypass the audited include roots or override
# the selected SDK. Record only the names of the variables stripped from the child environment.
SCRUBBED_ENV = ('SDKROOT', 'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'OBJC_INCLUDE_PATH', 'LIBRARY_PATH',
                'TOOLCHAINS', 'MACOSX_DEPLOYMENT_TARGET', 'CCC_OVERRIDE_OPTIONS')
# The target profile must match the OSBundleLibraries keys checked by audit-xe.py.
LIBRARIES = {'com.apple.iokit.IOPCIFamily', 'com.apple.kpi.bsd', 'com.apple.kpi.iokit', 'com.apple.kpi.libkern',
             'com.apple.kpi.mach', 'com.apple.kpi.unsupported'}
FIRMWARE_COLUMNS = ['name', 'ref', 'commit', 'path', 'size', 'sha256', 'version', 'license']
# A provenance row takes precedence over this basename fallback. Only gpl_allowed=yes
# permits a GPL-only file with a row to enter the compile closure.
GPL_ALLOWLIST = frozenset({'xe_pt_walk.c', 'xe_pt_walk.h', 'drm_gem_ttm_helper.h', 'drm_format_helper.h'})
# Each name must be in config_off and undefined unless the profile passes its admission check.
REQUIRED_OFF = ('DRM_XE_DISPLAY', 'PCI_IOV', 'HMM_MIRROR', 'HWMON', 'DEBUG_FS', 'DRM_XE_KUNIT_TEST', 'DRM_XE_DEBUG',
                'DRM_XE_DEBUG_VM', 'DRM_XE_DEBUG_MEM', 'DRM_XE_DEBUG_SRIOV', 'DRM_XE_LARGE_GUC_BUFFER',
                'DRM_XE_USERPTR_INVAL_INJECT', 'DRM_XE_WERROR', 'APERTURE_HELPERS')
# These names and prefixes are forbidden even when absent from config_off.
FORBIDDEN_ON_PREFIXES = ('DRM_AMD', 'DRM_I915_')
FORBIDDEN_ON = ('AMD_PMC',)
SPDX_SCAN_BYTES = 4096
SYSTEM_PLUGINS = 'System/Library/Extensions/System.kext/PlugIns'


def digest(path):
    with Path(path).open('rb') as stream:
        hasher = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            hasher.update(block)
    return hasher.hexdigest()


def record(check, passed, details):
    return {'check': check, 'pass': bool(passed), 'details': details}


def inside(path, root):
    try:
        Path(path).relative_to(root)
        return True
    except ValueError:
        return False


# ---------------------------------------------------------------- refs.lock pins (T-PINS)

def read_refs_lock(refs_lock):
    rows = {}
    for number, line in enumerate(Path(refs_lock).read_text().splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        fields = line.split('\t')
        if len(fields) != 5:
            raise ValueError(f'{refs_lock}:{number}: expected 5 tab-separated columns')
        name, url, ref, commit, paths = fields
        if name in rows:
            raise ValueError(f'{refs_lock}:{number}: duplicate entry {name}')
        rows[name] = {'url': url, 'ref': ref, 'commit': commit, 'paths': paths}
    return rows


def git_dir(checkout):
    dot_git = Path(checkout) / '.git'
    if dot_git.is_file():
        text = dot_git.read_text().strip()
        if not text.startswith('gitdir:'):
            raise ValueError(f'unrecognised .git file in {checkout}')
        target = Path(text[len('gitdir:'):].strip())
        return target if target.is_absolute() else (Path(checkout) / target)
    return dot_git


def git_head(checkout):
    """HEAD commit read from Git's files; runs no git process inside refs/."""
    directory = git_dir(checkout)
    head = (directory / 'HEAD').read_text().strip()
    if re.fullmatch(r'[0-9a-f]{40}', head):
        return head
    if not head.startswith('ref: '):
        raise ValueError(f'unrecognised HEAD in {checkout}')
    name = head[len('ref: '):]
    loose = directory / name
    if loose.is_file():
        return loose.read_text().strip()
    packed = directory / 'packed-refs'
    if packed.is_file():
        for line in packed.read_text().splitlines():
            fields = line.split(' ')
            if len(fields) == 2 and fields[1] == name:
                return fields[0]
    raise ValueError(f'cannot resolve {name} in {checkout}')


def check_pins(refs_lock=REFS_LOCK, refs_root=REFS, names=PINNED_REFS):
    rows = read_refs_lock(refs_lock)
    results = []
    for name in names:
        row = rows.get(name)
        if row is None:
            results.append(record('T-PINS', False, {'ref': name, 'error': 'missing from refs.lock'}))
            continue
        details = {'ref': name, 'tag': row['ref'], 'commit': row['commit']}
        if not re.fullmatch(r'[0-9a-f]{40}', row['commit']):
            results.append(record('T-PINS', False, dict(details, error='refs.lock commit is not a full hash')))
            continue
        checkout = Path(refs_root) / name
        try:
            head = git_head(checkout)
        except (OSError, ValueError) as error:
            results.append(record('T-PINS', False, dict(details, error=f'not checked out: {error}')))
            continue
        details['head'] = head
        if head != row['commit']:
            results.append(record('T-PINS', False, dict(details, error='HEAD differs from refs.lock')))
            continue
        sparse = git_dir(checkout) / 'info/sparse-checkout'
        expected = [] if row['paths'] == '-' else row['paths'].split(',')
        actual = [line for line in sparse.read_text().splitlines() if line.strip()] if sparse.is_file() else []
        if expected and actual != expected:
            results.append(record('T-PINS', False, dict(details, error='sparse-checkout differs from refs.lock',
                                                        sparse=actual)))
            continue
        if not expected and actual and actual != ['/*']:
            results.append(record('T-PINS', False, dict(details, error='whole-tree ref has a sparse checkout',
                                                        sparse=actual)))
            continue
        details['sparse'] = 'whole tree' if not expected else f'{len(expected)} patterns match'
        results.append(record('T-PINS', True, details))
    return results


# ---------------------------------------------------------------- toolchain and inputs (step S0)

def load_toolchain():
    """tools/toolchain.py (the shared toolchain profiles, config/toolchain.json)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def child_env(developer_dir, base=None):
    env = dict(os.environ if base is None else base)
    for name in SCRUBBED_ENV:
        env.pop(name, None)
    env['DEVELOPER_DIR'] = str(developer_dir)
    return env


def read_kv_lock(path):
    """kexts/*/dependencies.lock format: '<Name> <key>=<value>' lines."""
    values = {}
    for line in Path(path).read_text().splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        name, _, rest = line.partition(' ')
        key, _, value = rest.partition('=')
        values[(name, key)] = value
    return values


def check_shadow_sets(profile, kdk):
    """profile['shadow_sets'] (name -> KDK-relative path, the format tools/audit-xe.py reads) must name every
    System.kext/PlugIns symbolset binary of the KDK, located as audit-xe.py `derive` enumerates them
    (<PlugIns>/<Name>.kext/<Name>), and each path must be hash-pinned in kdk_files (hashed by verify_inputs)."""
    sets = profile.get('shadow_sets')
    if not isinstance(sets, dict) or not sets:
        raise ValueError('target-profile has no shadow_sets map')
    for name, relative in sets.items():
        if relative != f'{SYSTEM_PLUGINS}/{name}.kext/{name}':
            raise ValueError(f'shadow set {name} has unexpected path {relative}')
        if relative not in profile['kdk_files']:
            raise ValueError(f'shadow set {name} is not hash-pinned in kdk_files')
    plugins = Path(kdk) / SYSTEM_PLUGINS
    present = {kext.stem for kext in plugins.glob('*.kext') if (kext / kext.stem).is_file()}
    if present != set(sets):
        raise ValueError('shadow_sets differ from the KDK symbolsets: missing '
                         f'{sorted(present - set(sets))}, extra {sorted(set(sets) - present)}')
    return sorted(sets)


def verify_inputs(developer_dir, deps, kdk, *, sdk='macosx', profile_path=None, refs_lock=REFS_LOCK, base_env=None):
    """Raises ValueError (or OSError/CalledProcessError) on any identity mismatch; returns the verified facts.

    The returned 'env' is the child environment every later build step must use (SDKROOT and the include/flag
    variables of SCRUBBED_ENV removed, DEVELOPER_DIR set). The SDK is selected by xcrun name so a build can pin
    an installed floor SDK without changing the host's active developer directory.
    """
    toolchain_tool = load_toolchain()
    developer_dir = Path(toolchain_tool.developer_dir(developer_dir, environ=base_env)).resolve()
    deps, kdk = Path(deps), Path(kdk)
    if not (developer_dir / 'usr/bin').is_dir():
        raise ValueError(f'no developer directory (Xcode or the Command Line Tools) at {developer_dir}')
    env = child_env(developer_dir, base_env)

    def run(*argv):
        return subprocess.check_output(list(argv), text=True, env=env, stderr=subprocess.STDOUT).strip()

    if (developer_dir / 'usr/bin/xcodebuild').is_file():
        xcode = run('/usr/bin/xcodebuild', '-version').splitlines()
    else:
        package = run('/usr/sbin/pkgutil', f'--pkg-info={CLT_PACKAGE}')
        version = next((l.split(':', 1)[1].strip() for l in package.splitlines() if l.startswith('version:')), None)
        if not version:
            raise ValueError(f'{developer_dir} has no xcodebuild and pkgutil names no {CLT_PACKAGE} version')
        xcode = [f'Command Line Tools {version}']
    sdk_version = run('/usr/bin/xcrun', '--sdk', sdk, '--show-sdk-version')
    sdk_path = Path(run('/usr/bin/xcrun', '--sdk', sdk, '--show-sdk-path'))
    clang_line = run('/usr/bin/xcrun', 'clang', '--version').splitlines()[0]
    profile_text = json.loads(toolchain_tool.PROFILE.read_text())[TOOLCHAIN_PROFILE]
    refused = toolchain_tool.check({'clang': clang_line, 'sdk_version': sdk_version, 'sdk_path': str(sdk_path)},
                                   profile_text)
    if refused:
        raise ValueError(f'toolchain refused ({developer_dir}, config/toolchain.json {TOOLCHAIN_PROFILE}): {refused}')
    clang = Path(run('/usr/bin/xcrun', '-f', 'clang'))
    toolchain = clang.parents[2]
    cc_kext = Path(run('/usr/bin/xcrun', 'clang', '-print-resource-dir')) / 'lib/darwin/libclang_rt.cc_kext.a'
    if not cc_kext.is_file():
        raise ValueError(f'compiler runtime missing: {cc_kext}')
    cc_kext_archs = run('/usr/bin/xcrun', 'lipo', '-archs', str(cc_kext)).split()
    if 'x86_64' not in cc_kext_archs:
        raise ValueError('libclang_rt.cc_kext.a has no x86_64 slice')
    child_names = {line.partition('=')[0] for line in run('/usr/bin/printenv').splitlines()}
    leaked = sorted(child_names & set(SCRUBBED_ENV))
    if leaked:
        raise ValueError('scrubbed variables reached the child environment: ' + ', '.join(leaked))

    profile_path = Path(profile_path) if profile_path else KEXT / 'target-profile.json'
    profile = json.loads(profile_path.read_text())
    if profile.get('schema') != 1:
        raise ValueError('unexpected target-profile schema')
    if set(profile['libraries']) != LIBRARIES:
        raise ValueError('target-profile libraries differ from PLAN.md D3')
    for library, relative in profile['libraries'].items():
        if relative not in profile['kdk_files']:
            raise ValueError(f'library {library} is not a hash-pinned KDK file')
    check_shadow_sets(profile, kdk)

    # MacKernelSDK: one commit and archive hash across refs.lock, the profile and the kext lock files.
    refs_rows = read_refs_lock(refs_lock)
    commit, archive_sha = profile['sdk']['commit'], profile['sdk']['archive_sha256']
    if refs_rows.get('mackernelsdk', {}).get('commit') != commit:
        raise ValueError('target-profile MacKernelSDK commit differs from refs.lock')
    lock_files = [ROOT / 'kexts/BigSurfPower/dependencies.lock']
    if (KEXT / 'dependencies.lock').is_file():
        lock_files.append(KEXT / 'dependencies.lock')
    for lock_file in lock_files:
        values = read_kv_lock(lock_file)
        if (values.get(('MacKernelSDK', 'commit')) != commit
                or values.get(('MacKernelSDK', 'archive_sha256')) != archive_sha):
            raise ValueError(f'MacKernelSDK pin in {lock_file.relative_to(ROOT)} differs from target-profile')
    archive = deps / 'MacKernelSDK.tar.gz'
    if digest(archive) != archive_sha:
        raise ValueError('pinned MacKernelSDK archive hash mismatch')
    # Repository-owned verifier (as tools/preflight-display.py): every extracted file equals the archive member.
    verify_tree = runpy.run_path(str(ROOT / 'drivers/TypeCover/build/validation.py'))['verify_tree']
    verify_tree(archive, deps / 'MacKernelSDK')
    for relative, expected in profile['sdk']['headers'].items():
        if digest(deps / 'MacKernelSDK/Headers' / relative) != expected:
            raise ValueError('qualified header hash mismatch: ' + relative)
    libkmod = deps / 'MacKernelSDK/Library/x86_64/libkmod.a'
    if not libkmod.is_file():
        raise ValueError(f'pinned MacKernelSDK libkmod is missing: {libkmod}')
    for relative, expected in profile['kdk_files'].items():
        if digest(kdk / relative) != expected:
            raise ValueError('25G241 KDK identity mismatch: ' + relative)
    return {
        'xcode': xcode[0].strip(), 'xcode_build': xcode[1].strip() if len(xcode) > 1 else None,
        'developer_dir': str(developer_dir), 'sdk': sdk, 'sdk_version': sdk_version, 'sdk_path': str(sdk_path),
        'clang': clang_line, 'clang_major': toolchain_tool.clang_major(clang_line), 'toolchain': str(toolchain),
        'cc_kext': {'path': str(cc_kext), 'sha256': digest(cc_kext), 'archs': cc_kext_archs},
        'mackernelsdk': {'commit': commit, 'archive_sha256': archive_sha, 'tree': str(deps / 'MacKernelSDK'),
                         'tree_verified': True, 'libkmod_sha256': digest(libkmod),
                         'lock_files': [str(p.relative_to(ROOT)) for p in lock_files]},
        'kdk': str(kdk), 'kdk_files_verified': len(profile['kdk_files']), 'target': profile['target'],
        'shadow_sets_verified': sorted(profile['shadow_sets']),
        'scrubbed_env': [name for name in SCRUBBED_ENV], 'child_env_sdkroot': None,
        'profile': profile, 'env': env,
    }


# ---------------------------------------------------------------- firmware (step S3)

def read_firmware_lock(lock):
    with Path(lock).open(newline='') as stream:
        reader = csv.DictReader(stream, delimiter='\t')
        if reader.fieldnames != FIRMWARE_COLUMNS:
            raise ValueError(f'{lock}: columns must be {FIRMWARE_COLUMNS}')
        rows = list(reader)
    if not rows:
        raise ValueError(f'{lock}: no firmware rows')
    for row in rows:
        if not row['size'].isdigit() or not re.fullmatch(r'[0-9a-f]{64}', row['sha256']):
            raise ValueError(f'{lock}: malformed size or sha256 for {row["name"]}')
        for key in ('name', 'path', 'license'):
            if Path(row[key]).is_absolute() or '..' in Path(row[key]).parts:
                raise ValueError(f'{lock}: unsafe {key} for {row["name"]}')
    return rows


def git_ignored(path):
    result = subprocess.run(['git', '-C', str(ROOT), 'check-ignore', '-q', '--no-index', str(path)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return result.returncode == 0


def check_firmware(lock, refs_root, dest, *, refs_lock=REFS_LOCK):
    """Copy each locked blob from refs/<ref>/<path> to <dest>/<name>, verify it, and check its license notice.

    dest is the build work directory's firmware root (build-plan.md 5: <work>/fw). A copy that fails a check is
    removed so that no later step can embed it."""
    lock, refs_root, dest = Path(lock), Path(refs_root), Path(dest).absolute()
    rows = read_firmware_lock(lock)
    refs_rows = read_refs_lock(refs_lock)
    firmware_dir = lock.parent
    if inside(dest, refs_root.absolute()):
        raise ValueError('firmware destination is inside refs/')
    if inside(dest, ROOT) and not git_ignored(dest):
        raise ValueError(f'firmware destination {dest} is inside the repository and not Git-ignored')
    results = []
    for row in rows:
        name = row['name']
        source_details = {'name': name, 'ref': row['ref'], 'commit': row['commit']}
        pinned = refs_rows.get(row['ref'], {}).get('commit')
        checkout = refs_root / row['ref']
        try:
            head = git_head(checkout)
        except (OSError, ValueError) as error:
            head = f'unavailable: {error}'
        source = checkout / row['path']
        source_ok = pinned == row['commit'] == head
        source_details.update(refs_lock_commit=pinned, head=head, source=str(source))
        if source_ok and (source.is_symlink() or not source.is_file()
                          or not inside(source.resolve(), checkout.resolve())):
            source_ok = False
            source_details['error'] = 'source is missing, a symlink, or outside its checkout'
        whence = checkout / 'WHENCE'
        if source_ok:
            entry = f'File: {row["path"]}\nVersion: {row["version"]}\n'
            source_details['whence_version'] = whence.is_file() and entry in whence.read_text(errors='replace')
            source_ok = source_details['whence_version']
        results.append(record('T-FW-SRC', source_ok, source_details))

        target = dest / name
        copy_details = {'name': name, 'dest': str(target), 'expected_size': int(row['size']),
                        'expected_sha256': row['sha256']}
        if not source_ok:
            results.append(record('T-FW-COPY', False, dict(copy_details, error='source check failed; not copied')))
        elif target.exists() or target.is_symlink():
            results.append(record('T-FW-COPY', False, dict(copy_details, error='destination already exists')))
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, target)
            size, sha = target.stat().st_size, digest(target)
            copy_details.update(size=size, sha256=sha)
            ok = size == int(row['size']) and sha == row['sha256']
            if not ok:
                target.unlink()
                copy_details['error'] = 'size or SHA-256 differs from firmware.lock; copy removed'
            results.append(record('T-FW-COPY', ok, copy_details))

        license_path = firmware_dir / row['license']
        upstream = [checkout / 'LICENSES' / row['license'], checkout / row['license']]
        upstream = next((p for p in upstream if p.is_file()), None)
        license_details = {'name': name, 'license': str(license_path), 'upstream': str(upstream)}
        license_ok = (license_path.is_file() and upstream is not None
                      and license_path.read_bytes() == upstream.read_bytes())
        if license_ok:
            license_details['sha256'] = digest(license_path)
        else:
            license_details['error'] = 'license notice missing or differs from the ref'
        results.append(record('T-FW-LICENSE', license_ok, license_details))

    allowed = {lock.name, 'README.md'} | {row['license'] for row in rows}
    extra = sorted(str(p.relative_to(firmware_dir)) for p in firmware_dir.rglob('*')
                   if p.is_file() and p.name not in allowed)
    results.append(record('T-FW-NOBLOB', not extra, {'dir': str(firmware_dir), 'unexpected_files': extra}))
    return results


# ---------------------------------------------------------------- SPDX and license classification (T-GPL)

_SPDX_LINE = re.compile(rb'SPDX-License-Identifier:[ \t]*([^\r\n]*)')
_SPDX_TOKEN = re.compile(r'\s*(\(|\)|[A-Za-z0-9.+\-]+)')


def spdx_tokens(text):
    tokens, position = [], 0
    text = text.strip()
    while position < len(text):
        match = _SPDX_TOKEN.match(text, position)
        if not match:
            raise ValueError(f'unparseable SPDX expression: {text!r}')
        tokens.append(match.group(1))
        position = match.end()
        while position < len(text) and text[position].isspace():
            position += 1
    return tokens


def is_copyleft_id(identifier):
    return re.match(r'(A|L)?GPL-', identifier, re.IGNORECASE) is not None


def spdx_copyleft(expression):
    """True if every way of satisfying the SPDX expression needs a GPL-family license.

    OR is satisfied by its least restrictive operand; AND needs both (so 'GPL-2.0 AND MIT' is GPL, unlike WTL's
    keyword test); 'X WITH Linux-syscall-note' is the uapi exception and counts as permissive."""
    tokens = spdx_tokens(expression)
    position = 0

    def peek():
        return tokens[position].upper() if position < len(tokens) else None

    def take():
        nonlocal position
        if position >= len(tokens):
            raise ValueError(f'truncated SPDX expression: {expression!r}')
        position += 1
        return tokens[position - 1]

    def atom():
        token = take()
        if token == '(':
            value = disjunction()
            if take() != ')':
                raise ValueError(f'unbalanced SPDX expression: {expression!r}')
            return value
        if token == ')' or token.upper() in ('AND', 'OR', 'WITH'):
            raise ValueError(f'unexpected {token!r} in SPDX expression: {expression!r}')
        value = is_copyleft_id(token)
        if peek() == 'WITH':
            take()
            exception = take()
            if exception in ('(', ')'):
                raise ValueError(f'bad WITH exception in SPDX expression: {expression!r}')
            if exception.lower() == 'linux-syscall-note':
                value = False
        return value

    def conjunction():
        value = atom()
        while peek() == 'AND':
            take()
            value = atom() or value
        return value

    def disjunction():
        value = conjunction()
        while peek() == 'OR':
            take()
            value = conjunction() and value
        return value

    result = disjunction()
    if position != len(tokens):
        raise ValueError(f'trailing tokens in SPDX expression: {expression!r}')
    return result


def spdx_expression(head):
    """SPDX expression from the first bytes of a file, without comment closers, or None."""
    match = _SPDX_LINE.search(head)
    if not match:
        return None
    text = match.group(1).decode('utf-8', 'replace')
    text = text.split('*/')[0]
    # Stop at the first character no SPDX expression can contain (string escapes, trailing code).
    text = re.split(r'[^A-Za-z0-9.+\-() \t]', text)[0]
    return text.strip() or None


def read_provenance(path):
    if path is None:
        return {}
    with Path(path).open(newline='') as stream:
        reader = csv.DictReader(stream, delimiter='\t')
        for column in ('path', 'license', 'gpl_allowed'):
            if column not in (reader.fieldnames or []):
                raise ValueError(f'{path}: provenance has no {column} column')
        return {row['path']: row for row in reader}


def classify(path, provenance_key, provenance):
    """One file's license verdict: (pass, details)."""
    path = Path(path)
    posix = path.as_posix()
    details = {'path': posix}
    if provenance_key:
        details['provenance'] = provenance_key
    if '/linuxkpi/gplv2/' in posix or posix.startswith('linuxkpi/gplv2/'):
        return False, dict(details, error='path from linuxkpi/gplv2')
    with path.open('rb') as stream:
        head = stream.read(SPDX_SCAN_BYTES)
    row = provenance.get(provenance_key) if provenance_key else None
    expression = spdx_expression(head)
    if expression:
        details['spdx'] = expression
    elif row is not None and row['license'] not in ('', '-', 'none'):
        expression = row['license']
        details['provenance_license'] = expression
    if expression and expression.strip().upper() == 'NOASSERTION':
        # Coordinator decision 2026-11-03: no asserted license passes; the project keeps notices only.
        return True, dict(details, **{'class': 'noassertion'})
    if expression:
        try:
            copyleft = spdx_copyleft(expression)
        except ValueError as error:
            return False, dict(details, error=str(error))
    else:
        text = head.decode('utf-8', 'replace')
        if 'Permission is hereby granted, free of charge' in text:
            details['boilerplate'], copyleft = 'MIT', False
        elif 'Redistribution and use in source and binary forms' in text:
            details['boilerplate'], copyleft = 'BSD', False
        elif re.search(r'GNU (Lesser |Library )?General Public License', text):
            details['boilerplate'], copyleft = 'GPL', True
        else:
            details['license'], copyleft = 'none', False
    details['class'] = 'gpl' if copyleft else 'ok'
    if not copyleft:
        return True, details
    if row is not None:
        allowed = row.get('gpl_allowed') == 'yes'
        details['allowed_by'] = 'provenance gpl_allowed=yes' if allowed else None
    else:
        allowed = path.name in GPL_ALLOWLIST
        details['allowed_by'] = 'fallback basename list (no provenance row)' if allowed else None
    if allowed:
        return True, details
    error = (f'GPL-only file with provenance gpl_allowed={row.get("gpl_allowed")!r}' if row is not None
             else 'GPL-only file with no provenance row and not in the fallback list')
    return False, dict(details, error=error)


def provenance_key_for(path, work, kext_root):
    """Kext-relative provenance path (PLAN.md D8) for a work-tree or repository file, else None."""
    for base in ([Path(work) / 'src'] if work else []) + [Path(kext_root)]:
        if inside(path, base):
            return Path(path).relative_to(base).as_posix()
    return None


def license_gate(paths, provenance, *, work=None, kext_root=KEXT):
    failures, counts = [], {}
    for path in paths:
        ok, details = classify(path, provenance_key_for(path, work, kext_root), provenance)
        label = details.get('spdx') or details.get('provenance_license') or details.get('boilerplate') or 'none'
        counts[label] = counts.get(label, 0) + 1
        if not ok:
            failures.append(details)
    from_provenance = sorted(key for key, row in provenance.items() if row.get('gpl_allowed') == 'yes')
    return record('T-GPL', not failures, {'files': len(paths), 'by_license': dict(sorted(counts.items())),
                                          'gpl_allowed_provenance': from_provenance,
                                          'gpl_fallback_basenames': sorted(GPL_ALLOWLIST),
                                          'failures': failures})


def check_tree_licenses(kext_root=KEXT, provenance=None):
    kext_root = Path(kext_root)
    trees = [kext_root / 'vendor', kext_root / 'shim']
    missing = [str(tree) for tree in trees if not tree.is_dir()]
    if missing:
        raise ValueError('vendored trees missing: ' + ', '.join(missing))
    provenance = read_provenance(provenance if provenance else kext_root / 'provenance.tsv')
    files = sorted(p for tree in trees for p in tree.rglob('*') if p.is_file())
    return [license_gate(files, provenance, kext_root=kext_root)]


# ---------------------------------------------------------------- dependency audit (step S5)

def parse_depfile(text):
    """Prerequisites of a make-format .d file (clang -MD), in order, escapes resolved."""
    text = text.replace('\\\r\n', ' ').replace('\\\n', ' ')
    prerequisites = []
    for line in text.splitlines():
        if not line.strip():
            continue
        words, current, index, colon = [], '', 0, None
        while index < len(line):
            char = line[index]
            if char == '\\' and index + 1 < len(line) and line[index + 1] in ' #\\':
                current += line[index + 1]
                index += 2
                continue
            if char == '$' and line[index + 1:index + 2] == '$':
                current += '$'
                index += 2
                continue
            if char.isspace():
                if current:
                    words.append(current)
                current = ''
            else:
                current += char
            index += 1
        if current:
            words.append(current)
        # Target list ends at the first word that ends with ':' (or is ':').
        for position, word in enumerate(words):
            if word.endswith(':'):
                colon = position
                break
        if colon is None:
            raise ValueError(f'depfile line without target: {line[:80]!r}')
        prerequisites.extend(words[colon + 1:])
    return prerequisites


def config_names(text):
    return set(re.findall(r'\bCONFIG_([A-Z0-9_]+)', text))


def defined_config(build_config):
    config = build_config.get('config', {})
    names = set()
    for entry in (config.items() if isinstance(config, dict) else ((name, None) for name in config)):
        name = entry[0]
        names.add(name[len('CONFIG_'):] if name.startswith('CONFIG_') else name)
    for define in build_config.get('defines', []):
        word = define[2:] if define.startswith('-D') else define
        word = word.split('=', 1)[0]
        if word.startswith('CONFIG_'):
            names.add(word[len('CONFIG_'):])
    return names


def config_off(build_config):
    return {name[len('CONFIG_'):] if name.startswith('CONFIG_') else name
            for name in build_config.get('config_off', [])}


def profile_on(profile):
    """CONFIG names a stage profile turns on (build-config stage_profiles.<p>.config; disp only)."""
    return {name[len('CONFIG_'):] if name.startswith('CONFIG_') else name
            for name in ((profile or {}).get('config') or {})}


def profile_off(profile):
    """CONFIG names a stage profile turns off although build-config `config` defines them (stage_profiles.<p>.
    config_off; disp only)."""
    return {name[len('CONFIG_'):] if name.startswith('CONFIG_') else name
            for name in ((profile or {}).get('config_off') or [])}


# A REQUIRED_OFF name a stage profile may turn on, with the admission check that must then hold. DRM_XE_DISPLAY is
# compiled and linked only in the display profile; the stage-2 hardware prechecks decide whether this boot probes it.
PROFILE_MAY_ENABLE = ('DRM_XE_DISPLAY',)
DISP_PROBE_GATED = ('\txe->info.probe_display = IS_ENABLED(CONFIG_DRM_XE_DISPLAY) && xe_modparam.probe_display && '
                    'desc->has_display;\n')
DISP_PROBE_PRISTINE = 'xe_modparam.probe_display &&\n'
DISP_MODPARAM_OFF = '.probe_display = false,'
DISP_ADMIT_UNIT = 'glue/xnu/display/bsxe_display_xnu.cpp'
DISP_ADMIT_RUN = 'Decline d = runPrechecks();'
DISP_ADMIT_EXACT_ARG = 'PE_parse_boot_argn("bigsurf-xe-display",'
DISP_ADMIT_SET = 'bsxe_display_set_probe(d == Decline::None);'


def display_probe_gated(work, profile):
    """A profile that compiles xe display probes it only through stage 2's hardware admission. The profile declares
    display_probe "pre-checks"; xe_pci.c takes probe_display from the module parameter in the E-DISP-1 form; the
    module default remains false; and bsxe_display_xnu.cpp runs the prechecks unconditionally, then sets the parameter
    exactly once from their verdict. A failed guard or hardware check leaves display probing disabled."""
    problems = []
    if (profile or {}).get('display_probe') != 'pre-checks':
        problems.append('profile does not declare display_probe: "pre-checks"')
    if work is None:
        return problems + ['no work directory: the fork-edited sources cannot be read']
    src = Path(work) / 'src'
    pci = src / 'vendor/linux-6.14/drivers/gpu/drm/xe/xe_pci.c'
    module = src / 'glue/xe/bsxe_xe_module.c'
    admit = src / DISP_ADMIT_UNIT
    pci_text = pci.read_text() if pci.is_file() else ''
    if pci_text.count(DISP_PROBE_GATED) != 1 or DISP_PROBE_PRISTINE in pci_text or '/* BigSurf E-DISP-1:' not in pci_text:
        problems.append(f'{pci.relative_to(src) if pci_text else pci}: E-DISP-1 gated form not in force')
    if DISP_MODPARAM_OFF not in (module.read_text() if module.is_file() else ''):
        problems.append('glue/xe/bsxe_xe_module.c: xe_modparam.probe_display default is not false')
    admit_text = admit.read_text() if admit.is_file() else ''
    if (DISP_ADMIT_RUN not in admit_text or DISP_ADMIT_EXACT_ARG in admit_text or
            admit_text.count('bsxe_display_set_probe(') != 1 or DISP_ADMIT_SET not in admit_text):
        problems.append(f'{DISP_ADMIT_UNIT}: unconditional pre-check admission of probe_display not in force')
    return problems


def config_gates(build_config, profile=None, work=None):
    """T-CONFIG-OFF: build-plan.md 3.3 decisions present in the build config (independent of any scan). With a
    stage profile that turns CONFIG names on (disp), those names count as defined and not off; a REQUIRED_OFF name
    may be on only if it is in PROFILE_MAY_ENABLE and its guard holds (display_probe_gated)."""
    on, dropped = profile_on(profile), profile_off(profile)
    defined = (defined_config(build_config) | on) - dropped
    off = (config_off(build_config) - on) | dropped
    enabled = sorted(set(REQUIRED_OFF) & on)
    permitted = {name for name in enabled if name in PROFILE_MAY_ENABLE}
    missing_off = sorted(set(REQUIRED_OFF) - off - permitted)
    turned_on = sorted((((set(REQUIRED_OFF) | set(FORBIDDEN_ON)) & defined) - permitted)
                       | {name for name in defined if name.startswith(FORBIDDEN_ON_PREFIXES)})
    both = sorted(defined & off)
    guard = display_probe_gated(work, profile) if 'DRM_XE_DISPLAY' in permitted else []
    ok = not missing_off and not turned_on and not both and not guard
    details = {'required_off': list(REQUIRED_OFF), 'missing_from_config_off': missing_off,
               'forbidden_but_defined': turned_on, 'defined_and_off': both}
    if on or dropped:
        details.update(profile_on=sorted(on), profile_off=sorted(dropped), enabled_by_profile=enabled,
                       display_probe_problems=guard)
    return record('T-CONFIG-OFF', ok, details)


def audit_dependencies(work, depfiles, build_config, provenance, *, allowed_roots=(), kext_root=KEXT,
                       refs_root=REFS, profile=None):
    """T-NOREFS, T-GPL, T-CONFIG and T-CONFIG-OFF over the .d files of one build.

    profile: the build's stage profile entry (build-config stage_profiles.<p>); its `config` names count as decided
    and on (config_gates). None or a profile without `config` (d0/d1/d2) checks the global config only.

    work: the build work directory (relative .d paths resolve against it). depfiles: .d paths. build_config:
    dict (kexts/BigSurfXe/build-config.json) or a path to it. provenance: provenance.tsv path or None.
    allowed_roots: the pinned MacKernelSDK, the SDK and the toolchain (verify_inputs facts), besides work and
    kexts/BigSurfXe. Files outside work and kexts/BigSurfXe (Apple/MacKernelSDK headers) take part in T-NOREFS
    only: their CONFIG_ names are XNU build switches, not Kconfig, and they carry no Linux license headers."""
    work = Path(work).absolute()
    if not depfiles:
        raise ValueError('no .d files given: the dependency gates need a compiled build')
    if not isinstance(build_config, dict):
        build_config = json.loads(Path(build_config).read_text())
    provenance = read_provenance(provenance)
    refs_root = Path(refs_root).absolute()
    roots = [work, Path(kext_root).absolute()] + [Path(root).absolute() for root in allowed_roots]
    resolved_roots = [root.resolve() for root in roots]
    seen, outside, into_refs, missing = {}, [], [], []
    for depfile in depfiles:
        for word in parse_depfile(Path(depfile).read_text()):
            literal = Path(word) if Path(word).is_absolute() else work / word
            literal = Path(os.path.normpath(literal))
            if literal in seen:
                continue
            if not literal.exists():
                missing.append(str(literal))
                seen[literal] = None
                continue
            real = literal.resolve()
            seen[literal] = real
            if inside(literal, refs_root) or inside(real, refs_root.resolve()):
                into_refs.append(str(literal) if real == literal else f'{literal} -> {real}')
            elif not any(inside(literal, root) for root in roots) or \
                    not any(inside(real, root) for root in resolved_roots):
                outside.append(str(literal) if real == literal else f'{literal} -> {real}')
    norefs = record('T-NOREFS', not (outside or into_refs or missing),
                    {'depfiles': len(depfiles), 'paths': len(seen), 'into_refs': sorted(into_refs),
                     'outside_allowed_roots': sorted(outside), 'missing': sorted(missing),
                     'allowed_roots': [str(root) for root in roots]})
    ours = sorted(path for path, real in seen.items()
                  if real is not None and (inside(path, work) or inside(path, Path(kext_root).absolute())))
    gpl = license_gate(ours, provenance, work=work, kext_root=kext_root)
    decided = defined_config(build_config) | config_off(build_config) | profile_on(profile)
    undecided = {}
    for path in ours:
        for name in config_names(path.read_text(errors='replace')):
            base = name[:-len('_MODULE')] if name.endswith('_MODULE') else None
            if name in decided or (base and base in decided):
                continue
            undecided.setdefault(name, str(path))
    config = record('T-CONFIG', not undecided, {'files_scanned': len(ours), 'decided': len(decided),
                                                 'undecided': dict(sorted(undecided.items()))})
    return [norefs, gpl, config, config_gates(build_config, profile, work)]


# ---------------------------------------------------------------- CLI

def skip(check, reason):
    return {'check': check, 'pass': True, 'skipped': True, 'details': reason}


def cli_pins(args):
    return check_pins(args.refs_lock, args.refs)


def cli_inputs(args):
    facts = verify_inputs(args.developer_dir, args.deps, args.kdk, refs_lock=args.refs_lock)
    facts.pop('env')
    facts['profile'] = {'target': facts['profile']['target'], 'linux_commit': facts['profile']['linux_commit'],
                        'libraries': sorted(facts['profile']['libraries'])}
    return [record('T-INPUTS', True, facts)]


def cli_firmware(args):
    if args.work is None:
        raise ValueError('--work <new directory> is required for the firmware gate')
    return check_firmware(KEXT / 'firmware/firmware.lock', args.refs, Path(args.work) / 'fw',
                          refs_lock=args.refs_lock)


def cli_licenses(args):
    if not ((KEXT / 'vendor').is_dir() and (KEXT / 'shim').is_dir()):
        return [skip('T-GPL', 'no vendored trees yet: kexts/BigSurfXe/vendor and shim/ land with X1')]
    return check_tree_licenses(KEXT, args.provenance)


def cli_deps(args):
    build_config = Path(args.build_config)
    reason = None
    if not build_config.is_file():
        reason = f'no build config yet: {build_config} lands with X4'
    elif args.work is None or not Path(args.work).is_dir():
        reason = 'no build work directory given (--work): the dependency gates run on a compiled build'
    depfiles = sorted(Path(args.work).rglob('*.d')) if reason is None else []
    if reason is None and not depfiles:
        reason = f'no .d files under {args.work}: nothing compiled yet'
    if reason:
        return [skip(check, reason) for check in ('T-NOREFS', 'T-GPL', 'T-CONFIG', 'T-CONFIG-OFF')]
    provenance = args.provenance if args.provenance else (KEXT / 'provenance.tsv')
    return audit_dependencies(args.work, depfiles, build_config, provenance if Path(provenance).is_file() else None,
                              allowed_roots=args.allowed_root)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', nargs='?', default='all',
                        choices=['all', 'pins', 'inputs', 'firmware', 'licenses', 'deps'])
    parser.add_argument('--developer-dir', type=Path, default=None,
                        help='Xcode or the Command Line Tools (default: DEVELOPER_DIR, else xcode-select -p); '
                             'config/toolchain.json xe')
    parser.add_argument('--deps', type=Path, default=DEFAULT_DEPS, help='MacKernelSDK.tar.gz + extracted tree')
    parser.add_argument('--kdk', type=Path, default=DEFAULT_KDK)
    parser.add_argument('--refs', type=Path, default=REFS)
    parser.add_argument('--refs-lock', type=Path, default=REFS_LOCK)
    parser.add_argument('--work', type=Path, help='build work directory (firmware is copied to <work>/fw)')
    parser.add_argument('--build-config', type=Path, default=KEXT / 'build-config.json')
    parser.add_argument('--provenance', type=Path)
    parser.add_argument('--allowed-root', type=Path, action='append', default=[],
                        help='extra root for T-NOREFS (MacKernelSDK, SDK, toolchain); repeatable')
    args = parser.parse_args(argv)
    steps = {'pins': cli_pins, 'inputs': cli_inputs, 'firmware': cli_firmware, 'licenses': cli_licenses,
             'deps': cli_deps}
    selected = list(steps) if args.command == 'all' else [args.command]
    results, fatal = [], []
    for name in selected:
        try:
            results.extend(steps[name](args))
        except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
            fatal.append({'step': name, 'error': f'{type(error).__name__}: {error}'})
    failed = [entry['check'] for entry in results if not entry['pass']]
    skipped = [entry['check'] for entry in results if entry.get('skipped')]
    report = {'command': args.command, 'results': results, 'fatal': fatal, 'failed': failed,
              'skipped': skipped, 'pass': not failed and not fatal,
              'hardware_qualified': False, 'installation_performed': False}
    json.dump(report, sys.stdout, indent=2)
    sys.stdout.write('\n')
    return 0 if report['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
