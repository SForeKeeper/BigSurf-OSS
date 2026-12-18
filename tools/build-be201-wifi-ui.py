#!/usr/bin/env python3
"""Build the BigSurf WiFi menu-bar app (an ad-hoc signed x86_64 .app) and its
LaunchAgent into a fresh output directory, with a manifest; never installs or
runs it.

The app links the broker's own typed client (ControlClient.c with
ControlPolicy.c, ServiceConfig.c and SecretStore.c, exactly the CLI's units)
and talks ControlProtocol version 2 to org.bigsurf.wifi.control. Output:

  OUTPUT/package/ui/BigSurfWiFi.app            signed bundle
  OUTPUT/package/launchd/org.bigsurf.wifi.ui.plist
  OUTPUT/build.json                            inputs, toolchain, SDK, hashes

tools/build-be201-supplicant.py --ui-build OUTPUT folds the package into the
WiFi package, whose installer installs it. Reads nothing from refs/.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent.parent
MINIMUM_MACOS = '26.0'
BUNDLE_ID = 'org.bigsurf.wifi.ui'
APP = 'BigSurfWiFi.app'
EXECUTABLE = 'BigSurfWiFi'
AGENT = 'org.bigsurf.wifi.ui.plist'
INSTALLED_EXECUTABLE = '/Library/Application Support/BigSurf/Apps/' + APP + '/Contents/MacOS/' + EXECUTABLE
SUPPLICANT = 'userspace/BigSurfSupplicant'
UI = 'userspace/BigSurfWiFiUI'
C_UNITS = ('ControlClient.c', 'ControlPolicy.c', 'ServiceConfig.c', 'SecretStore.c')
C_HEADERS = ('ControlClient.h', 'ControlProtocol.h', 'ControlPolicy.h', 'ControlServer.h', 'ServiceConfig.h',
             'SecretStore.h')
SWIFT = ('Sources/Model.swift', 'Sources/Messages.swift', 'Sources/Broker.swift', 'Sources/Controller.swift',
         'Sources/NetworkAddress.swift', 'Sources/CaptiveProbe.swift', 'App/Dialogs.swift', 'App/main.swift')
UI_FILES = SWIFT + ('Bridge/BigSurfControl.h', 'Bridge/module.modulemap', 'App/Info.plist', AGENT)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def sdk_path(name):
    return subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True).strip()


def choose_sdk(requested):
    """The macOS 26 SDK when present (the deployment OS), else the default."""
    if requested:
        return Path(requested).resolve()
    for name in ('macosx26.5', 'macosx26'):
        try:
            return Path(sdk_path(name)).resolve()
        except subprocess.CalledProcessError:
            continue
    return Path(sdk_path('macosx')).resolve()


def inputs():
    paths = [ROOT/SUPPLICANT/n for n in C_UNITS+C_HEADERS] + [ROOT/UI/n for n in UI_FILES] + [Path(__file__).resolve()]
    return {str(p.relative_to(ROOT)): digest(p.read_bytes()) for p in paths}


def check_binary(binary, arch, sdk):
    subprocess.run(['lipo', str(binary), '-verify_arch', arch], check=True)
    build = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(binary)], text=True)
    if not re.search(r'^\s*minos '+re.escape(MINIMUM_MACOS)+r'\s*$', build, re.M):
        raise SystemExit('App binary has an unexpected deployment target')
    rows = subprocess.check_output(['otool', '-L', str(binary)], text=True).splitlines()[1:]
    dependencies = [r.strip().split(' (compatibility version')[0] for r in rows]
    weak = {r.strip().split(' (compatibility version')[0] for r in rows if r.rstrip().endswith('weak)')}
    for dep in dependencies:
        if not dep.startswith(('/usr/lib/', '/System/Library/')):
            raise SystemExit('App binary imports a non-system library: '+dep)
        # Every strong Swift runtime library must exist in the deployment SDK.
        if dep.startswith('/usr/lib/swift/') and dep not in weak:
            stub = sdk/('usr/lib/swift/'+Path(dep).stem+'.tbd')
            if not stub.is_file() or ('x86_64-macos' not in stub.read_text()):
                raise SystemExit('Swift runtime library absent from the deployment SDK: '+dep)
    return build, dependencies


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--arch', choices=('x86_64',), default='x86_64')
    parser.add_argument('--sdk', help='SDK path (default: the macOS 26 SDK when installed)')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT/'refs' or ROOT/'refs' in output.parents:
        raise SystemExit('Build output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh build output')
    output.mkdir(parents=True)
    before = inputs()
    sdk = choose_sdk(args.sdk)
    sdk_version = subprocess.check_output(['xcrun', '--sdk', str(sdk), '--show-sdk-version'], text=True).strip()
    target = args.arch+'-apple-macos'+MINIMUM_MACOS
    env = dict(os.environ, TMPDIR=str(output))
    objects = output/'objects'; objects.mkdir()
    linked = []
    for unit in C_UNITS:
        obj = objects/(Path(unit).stem+'.o')
        subprocess.run(['xcrun', 'clang', '-isysroot', str(sdk), '-target', target, '-std=c11', '-O2', '-Wall',
                        '-Wextra', '-Werror', '-fblocks', '-c', str(ROOT/SUPPLICANT/unit), '-o', str(obj)],
                       env=env, check=True)
        linked.append(str(obj))
    package = output/'package'
    app = package/'ui'/APP
    (app/'Contents/MacOS').mkdir(parents=True)
    binary = app/'Contents/MacOS'/EXECUTABLE
    swift = ['xcrun', 'swiftc', '-sdk', str(sdk), '-target', target, '-swift-version', '5', '-O',
             '-warnings-as-errors', '-I', str(ROOT/UI/'Bridge'), *[str(ROOT/UI/n) for n in SWIFT], *linked,
             '-framework', 'AppKit', '-framework', 'SystemConfiguration', '-o', str(binary)]
    subprocess.run(swift, env=env, check=True)
    load_commands, dependencies = check_binary(binary, args.arch, sdk)
    info = plistlib.loads((ROOT/UI/'App/Info.plist').read_bytes())
    if (info.get('CFBundleIdentifier') != BUNDLE_ID or info.get('CFBundleExecutable') != EXECUTABLE or
            info.get('LSUIElement') is not True or info.get('LSMinimumSystemVersion') != MINIMUM_MACOS):
        raise SystemExit('Info.plist does not describe the menu-bar agent app')
    shutil.copyfile(ROOT/UI/'App/Info.plist', app/'Contents/Info.plist')
    (app/'Contents/PkgInfo').write_bytes(b'APPL????')
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', '--options', 'runtime',
                    '--identifier', BUNDLE_ID, str(app)], env=env, check=True)
    subprocess.run(['codesign', '--verify', '--strict', '--deep', str(app)], check=True)
    signature = subprocess.run(['codesign', '-dvvv', str(app)], capture_output=True, text=True, check=True).stderr
    cdhash = re.search(r'^CDHash=([0-9a-f]+)$', signature, re.M).group(1)
    if 'Signature=adhoc' not in signature or 'flags=0x10002(adhoc,runtime)' not in signature:
        raise SystemExit('Unexpected code signature: '+signature)
    agent = plistlib.loads((ROOT/UI/AGENT).read_bytes())
    if (agent.get('Label') != BUNDLE_ID or agent.get('ProgramArguments') != [INSTALLED_EXECUTABLE] or
            agent.get('LimitLoadToSessionType') != 'Aqua' or agent.get('KeepAlive') != {'SuccessfulExit': False} or
            agent.get('RunAtLoad') is not True or 'UserName' in agent or 'MachServices' in agent):
        raise SystemExit('LaunchAgent does not start the installed app for the console user only')
    (package/'launchd').mkdir()
    shutil.copyfile(ROOT/UI/AGENT, package/'launchd'/AGENT)
    subprocess.run(['plutil', '-lint', str(package/'launchd'/AGENT), str(app/'Contents/Info.plist')], check=True)
    files = {}
    for p in sorted(package.rglob('*')):
        if p.is_symlink():
            raise SystemExit('Package contains a link: '+str(p))
        if p.is_file():
            relative = str(p.relative_to(package))
            if not re.fullmatch(r'[A-Za-z0-9._/-]+', relative):
                raise SystemExit('Unsupported package file name: '+relative)
            files[relative] = digest(p.read_bytes())
    if inputs() != before:
        raise SystemExit('An input changed while building')
    swift_version = subprocess.check_output(['xcrun', 'swiftc', '--version'], text=True, stderr=subprocess.STDOUT).strip()
    clang_version = subprocess.check_output(['xcrun', 'clang', '--version'], text=True).splitlines()[0]
    manifest = {'component': 'BigSurf WiFi menu-bar app', 'bundle_identifier': BUNDLE_ID,
                'architecture': args.arch, 'minimum_macos': MINIMUM_MACOS,
                'sdk': str(sdk), 'sdk_version': sdk_version, 'swiftc': swift_version, 'clang': clang_version,
                'load_commands': load_commands, 'dynamic_dependencies': dependencies,
                'code_signature': {'kind': 'ad hoc, hardened runtime', 'cdhash': cdhash},
                'installed_executable': INSTALLED_EXECUTABLE,
                'package_files': files, 'binary_sha256': files['ui/'+APP+'/Contents/MacOS/'+EXECUTABLE],
                'inputs': before, 'tool_sha256': before[str(Path(__file__).resolve().relative_to(ROOT))],
                'protocol_version': 2, 'hardware_tested': False, 'console_session_tested': False}
    (output/'build.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(app)


if __name__ == '__main__':
    main()
