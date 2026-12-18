#!/usr/bin/env python3
"""Build and host-test BigSurf Ace (userspace/BigSurfAce) into a fresh output
directory, with a manifest; never installs or starts anything.

  build --output DIR   aced, BigSurf Ace.app, and its embedded WidgetKit extension
                       (Contents/PlugIns/BigSurfAceWidgets.appex), x86_64, signed
                       with the hardened runtime and App Group entitlements using an
                       Apple Development identity when present in the keychain (or
                       ad-hoc with --adhoc), and both launchd plists:
                         DIR/package/ace/bin/aced
                         DIR/package/ui/BigSurf Ace.app
                         DIR/package/ui/BigSurf Ace.app/Contents/PlugIns/BigSurfAceWidgets.appex
                         DIR/package/launchd/org.bigsurf.aced.plist   (LaunchDaemon)
                         DIR/package/launchd/org.bigsurf.ace.plist    (LaunchAgent)
                         DIR/build.json
  test [--output DIR]  S1 daemon tests (Engine, store, handlers, XPC server and
                       client against the IOKit doubles), S6 status collector
                       tests (driver, sysctl, NVRAM and record doubles), S2/S6
                       view-model, telemetry history, widget snapshot and S7
                       display-test model tests, and Stage 3 WidgetKit provider /
                       AppIntent / standby-guard tests, compiled natively for the
                       host architecture with ASan (never executed under Rosetta).
  dev --output DIR     aced-dev (the daemon with the SAMTelemetry double and
                       the status pane's driver and sysctl doubles), the
                       app + widget extension with -D ACE_DEV, aced (its client),
                       and a LaunchAgent plist for aced-dev in the caller's own
                       launchd domain; prints the commands that run the round trip.

Reads nothing from refs/.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
ACE = ROOT/'userspace/BigSurfAce'
DEFAULT_XCODE = Path('/Applications/Xcode.app/Contents/Developer')
MINIMUM_MACOS = '26.0'
MINIMUM_CLANG_MAJOR = 17
MINIMUM_SDK_MAJOR = 26
TARGET = 'x86_64-apple-macos' + MINIMUM_MACOS
HOST_TARGET = platform.machine() + '-apple-macos' + MINIMUM_MACOS
APP = 'BigSurf Ace.app'
EXECUTABLE = 'BigSurfAce'
APP_ID = 'org.bigsurf.ace'
WIDGETS_APPEX = 'BigSurfAceWidgets.appex'
WIDGETS_EXECUTABLE = 'BigSurfAceWidgets'
WIDGETS_ID = 'org.bigsurf.ace.widgets'
WIDGETS_MODULE = 'BigSurfAceWidgets'
APP_GROUP = 'U7M9B93AP8.org.bigsurf.ace'
TEAM_ID_HINT = 'U7M9B93AP8'
DAEMON_ID = 'org.bigsurf.aced'
DAEMON_INSTALLED = '/Library/Application Support/BigSurf/Ace/bin/aced'
APP_INSTALLED = '/Applications/' + APP + '/Contents/MacOS/' + EXECUTABLE
WIDGETS_INSTALLED = ('/Applications/' + APP + '/Contents/PlugIns/' + WIDGETS_APPEX +
                     '/Contents/MacOS/' + WIDGETS_EXECUTABLE)
DEV_SERVICE = 'org.bigsurf.aced.dev'
# Compiled `identifier "org.bigsurf.ace"` blob used by tools/provision.py ACE_CSREQ
# for kTCCServiceBluetoothAlways; must match both Apple Development and ad-hoc builds.
ACE_CSREQ_HEX = 'fade0c000000002400000001000000020000000f6f72672e626967737572662e61636500'

SHARED = sorted((ACE/'Shared').glob('*.swift'))
WIDGET_SHARED = [p for p in SHARED if p.name != 'Client.swift']
DAEMON_LIB = sorted(p for p in (ACE/'Daemon').glob('*.swift') if p.name != 'main.swift')
DAEMON_MAIN = ACE/'Daemon/main.swift'
APP_SOURCES = sorted((ACE/'App').glob('*.swift'))
APP_ENTITLEMENTS = ACE/'App/AceApp.entitlements'
WIDGET_LIB = sorted(p for p in (ACE/'Widgets').glob('*.swift') if p.name != 'WidgetBundleMain.swift')
WIDGET_MAIN = ACE/'Widgets/WidgetBundleMain.swift'
WIDGETS_ENTITLEMENTS = ACE/'Widgets/Widgets.entitlements'
WIDGET_TESTS = sorted((ACE/'Widgets/Tests').glob('*.swift'))
APP_MODEL = [ACE/'App/AppModel.swift', ACE/'App/DisplayTestModel.swift', ACE/'App/GestureModel.swift',
             ACE/'App/FieldMarkModel.swift', ACE/'App/PaneLayout.swift', ACE/'App/ControlModels.swift',
             ACE/'App/KeyMapModel.swift', ACE/'App/ActionCatalogue.swift', ACE/'App/PenModel.swift',
             ACE/'App/QuickPanel.swift', ACE/'App/SystemControls.swift', ACE/'App/HecateControls.swift',
             ACE/'App/HecateControlsLive.swift',
             ACE/'App/TelemetryHistoryModel.swift', ACE/'App/TileCatalog.swift', ACE/'App/ZoneTouch.swift',
             ACE/'App/ControllerModel.swift']
DAEMON_TESTS = sorted((ACE/'tests/daemon').glob('*.swift'))
APP_TESTS = sorted((ACE/'tests/app').glob('*.swift'))
DEV_MAIN = ACE/'tests/dev/main.swift'
FRAMEWORKS = ['-framework', 'IOKit', '-framework', 'SystemConfiguration']
APP_FRAMEWORKS = ['-framework', 'SwiftUI', '-framework', 'AppKit', '-framework', 'AVFoundation',
                  '-framework', 'WidgetKit', '-framework', 'IOKit']
WIDGET_FRAMEWORKS = ['-framework', 'WidgetKit', '-framework', 'SwiftUI', '-framework', 'AppIntents']


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def inputs():
    files = sorted(p for p in ACE.rglob('*') if p.is_file()) + [Path(__file__).resolve()]
    return {str(p.relative_to(ROOT)): digest(p) for p in files}


def tool_env(tmp_dir, developer_dir=None):
    """Build environment using full Xcode when installed or Command Line Tools otherwise
    (matching config/toolchain.json: Apple clang >= 17, macOS SDK >= 26), while stripping
    ambient SDKROOT / LIBRARY_PATH so shell variables never override the selected macOS 26 SDK
    and keeping clang/XDG module caches under tmp_dir so restricted sandboxes never touch ~/.cache."""
    clang_cache = tmp_dir/'clang-module-cache'
    xdg_cache = tmp_dir/'xdg-cache'
    clang_cache.mkdir(parents=True, exist_ok=True)
    xdg_cache.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMPDIR=str(tmp_dir))
    env.setdefault('CLANG_MODULE_CACHE_PATH', str(clang_cache))
    env.setdefault('XDG_CACHE_HOME', str(xdg_cache))
    env.pop('SDKROOT', None)
    env.pop('LIBRARY_PATH', None)
    if developer_dir:
        env['DEVELOPER_DIR'] = str(Path(developer_dir).resolve())
    elif 'DEVELOPER_DIR' not in env and DEFAULT_XCODE.is_dir():
        env['DEVELOPER_DIR'] = str(DEFAULT_XCODE)
    return env


def check_toolchain(sdk, env):
    """Verifies Apple clang >= 17 and macOS SDK >= 26 (the macOS 26 Command Line Tools floor)."""
    clang_line = subprocess.check_output(['xcrun', 'clang', '--version'], text=True, env=env).splitlines()[0].strip()
    match = re.match(r'Apple clang version (\d+)\.', clang_line)
    if not match or int(match.group(1)) < MINIMUM_CLANG_MAJOR:
        raise SystemExit(f'Apple clang >= {MINIMUM_CLANG_MAJOR} required, found: {clang_line}')
    ver = sdk_version(sdk)
    sdk_match = re.match(r'(\d+)', ver)
    if not sdk_match or int(sdk_match.group(1)) < MINIMUM_SDK_MAJOR:
        raise SystemExit(f'macOS SDK >= {MINIMUM_SDK_MAJOR} required, found: {ver} ({sdk})')
    return clang_line


def choose_sdk(requested, env):
    """A macOS 26 SDK when one is installed (the Surface runs 26), else the default."""
    if requested:
        return Path(requested).resolve()
    for name in ('macosx26.5', 'macosx26'):
        try:
            return Path(subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True,
                                                stderr=subprocess.DEVNULL, env=env).strip()).resolve()
        except subprocess.CalledProcessError:
            pass
    tools = sorted(Path('/Library/Developer/CommandLineTools/SDKs').glob('MacOSX26*.sdk'), reverse=True)
    if tools:
        return tools[0].resolve()
    return Path(subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True,
                                        env=env).strip()).resolve()


def sdk_version(sdk):
    return plistlib.loads((sdk/'SDKSettings.plist').read_bytes())['Version']


def swiftc(sdk, output, sources, extra, env, frameworks=FRAMEWORKS, target=TARGET):
    swift_cache = Path(env['TMPDIR'])/'swift-module-cache'
    swift_cache.mkdir(parents=True, exist_ok=True)
    command = ['xcrun', 'swiftc', '-sdk', str(sdk), '-target', target, '-swift-version', '5',
               '-module-cache-path', str(swift_cache),
               '-warnings-as-errors', *extra, *map(str, sources), *frameworks, '-o', str(output)]
    subprocess.run(command, env=env, check=True)
    # Swift stamps the host toolchain's default SDK in LC_BUILD_VERSION even
    # when -sdk selects an older installed SDK. Record the selected SDK that
    # supplied the headers, libraries and Swift runtime stubs for this binary.
    staged = output.with_name(output.name + '.vtool')
    subprocess.run(['xcrun', 'vtool', '-set-build-version', 'macos', MINIMUM_MACOS,
                    sdk_version(sdk), '-replace', '-output', str(staged), str(output)],
                   env=env, check=True)
    staged.chmod(output.stat().st_mode)
    staged.replace(output)


def check_binary(binary, sdk, env):
    """x86_64, deployment/SDK targets, system libraries and Swift runtime availability."""
    subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], env=env, check=True)
    build = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(binary)], text=True, env=env)
    if not re.search(r'^\s*minos ' + re.escape(MINIMUM_MACOS) + r'\s*$', build, re.M):
        raise SystemExit(str(binary) + ' has an unexpected deployment target')
    if not re.search(r'^\s*sdk ' + re.escape(sdk_version(sdk)) + r'\s*$', build, re.M):
        raise SystemExit(str(binary) + ' has an unexpected SDK load command')
    rows = subprocess.check_output(['otool', '-L', str(binary)], text=True, env=env).splitlines()[1:]
    dependencies = [r.strip().split(' (compatibility version')[0] for r in rows]
    weak = {r.strip().split(' (compatibility version')[0] for r in rows if r.rstrip().endswith('weak)')}
    for dep in dependencies:
        if not dep.startswith(('/usr/lib/', '/System/Library/')):
            raise SystemExit(str(binary) + ' imports a non-system library: ' + dep)
        if dep.startswith('/usr/lib/swift/') and dep not in weak:
            stub = sdk/('usr/lib/swift/' + Path(dep).stem + '.tbd')
            if not stub.is_file() or 'x86_64-macos' not in stub.read_text():
                raise SystemExit('Swift runtime library absent from the deployment SDK: ' + dep)
    return dependencies


def find_signing_identity(env, adhoc=False):
    """Selects the Apple Development keychain identity matching U7M9B93AP8 when available,
    falling back to ad-hoc ('-') when --adhoc is requested or no keychain identity exists."""
    if adhoc:
        return '-', 'adhoc'
    run = subprocess.run(['security', 'find-identity', '-v', '-p', 'codesigning'],
                         capture_output=True, text=True, env=env)
    if run.returncode == 0:
        preferred = re.search(r'^\s*\d+\)\s+([0-9A-F]{40})\s+"(Apple Development:[^"]*' +
                              re.escape(TEAM_ID_HINT) + r'[^"]*)"', run.stdout, re.M)
        if preferred:
            return preferred.group(1), preferred.group(2)
        any_dev = re.search(r'^\s*\d+\)\s+([0-9A-F]{40})\s+"(Apple Development:[^"]+)"',
                            run.stdout, re.M)
        if any_dev:
            return any_dev.group(1), any_dev.group(2)
    return '-', 'adhoc'


def sign(path, identifier, env, identity='-', entitlements=None, deep_verify=False):
    cmd = ['codesign', '--force', '--sign', identity, '--timestamp=none', '--options', 'runtime',
           '--identifier', identifier]
    if entitlements is not None:
        cmd += ['--entitlements', str(entitlements)]
    cmd.append(str(path))
    subprocess.run(cmd, env=env, check=True)
    verify = ['codesign', '--verify', '--strict'] + (['--deep'] if deep_verify else []) + [str(path)]
    subprocess.run(verify, env=env, check=True)
    info = subprocess.run(['codesign', '-dvvv', str(path)], capture_output=True, text=True,
                          env=env, check=True).stderr
    if identity == '-':
        if 'Signature=adhoc' not in info or 'flags=0x10002(adhoc,runtime)' not in info:
            raise SystemExit('Unexpected ad-hoc code signature on ' + str(path))
    else:
        if 'flags=0x10000(runtime)' not in info or 'Authority=Apple Development:' not in info:
            raise SystemExit('Unexpected Apple Development code signature on ' + str(path))
    return re.search(r'^CDHash=([0-9a-f]+)$', info, re.M).group(1)


def verify_csreq(app, tmp_dir, env):
    """Ensures the signed app bundle satisfies tools/provision.py ACE_CSREQ (`identifier "org.bigsurf.ace"`)."""
    req_file = tmp_dir/'ace.csreq'
    req_file.write_bytes(bytes.fromhex(ACE_CSREQ_HEX))
    subprocess.run(['codesign', '--verify', '-R', str(req_file), str(app)], env=env, check=True)


def check_entitlements():
    app_ent = plistlib.loads(APP_ENTITLEMENTS.read_bytes())
    if (app_ent.get('com.apple.security.application-groups') != [APP_GROUP] or
            app_ent.get('com.apple.security.app-sandbox') is not None):
        raise SystemExit('AceApp.entitlements must declare only the shared App Group (no app-sandbox)')
    wid_ent = plistlib.loads(WIDGETS_ENTITLEMENTS.read_bytes())
    if (wid_ent.get('com.apple.security.app-sandbox') is not True or
            wid_ent.get('com.apple.security.application-groups') != [APP_GROUP]):
        raise SystemExit('Widgets.entitlements must enable app-sandbox and the shared App Group')


def toolchain_info(env):
    swiftc_bin = Path(subprocess.check_output(['xcrun', '--find', 'swiftc'], text=True, env=env).strip()).resolve()
    toolchain_dir = swiftc_bin.parents[2]
    version_plist = toolchain_dir.parents[1]/'version.plist'
    xcode_build = '26A000'
    if version_plist.is_file():
        xcode_build = plistlib.loads(version_plist.read_bytes()).get('ProductBuildVersion', xcode_build)
    return toolchain_dir, xcode_build


APPINTENTS_CONST_PROTOCOLS = [
    '_AssistantIntentsProvider', '_GenerativeFunctionExtractable', '_IntentValueRepresentable',
    'AnyResolverProviding', 'AppEntity', 'AppEnum', 'AppIntent', 'AppIntentsPackage',
    'AppShortcutProviding', 'AppShortcutsProvider', 'AppUnionValue', 'AppUnionValueCasesProviding',
    'DynamicMigration_v1', 'DynamicOptionsProvider', 'EntityQuery', 'IntentValueQuery',
    'Resolver', 'StaticMigration_v1', 'TransientEntity',
]
_UNSUPPORTED_CLT_PROTOCOLS = {
    'AppIntents.AppEntity', 'AppIntents.AppEnum', 'AppIntents.AppShortcutsProvider',
    'AppIntents.EntityQuery', 'AppIntents.TransientEntity', 'AppIntents.WidgetConfigurationIntent',
}


def _const_string(node):
    if isinstance(node, dict) and node.get('valueKind') == 'RawLiteral' and isinstance(node.get('value'), str):
        return node['value']
    return None


def _const_bool(node, default):
    raw = _const_string(node)
    if raw in ('true', 'false'):
        return raw == 'true'
    return default


def _const_description(prop):
    text = _const_string(prop)
    if text is not None:
        return {'descriptionText': {'alternatives': [], 'key': text}, 'searchKeywords': []}
    val = prop.get('value') if isinstance(prop, dict) and prop.get('valueKind') == 'InitCall' else None
    if not isinstance(val, dict):
        return None
    desc_text = None
    category = None
    keywords = []
    for arg in val.get('arguments', []):
        label = arg.get('label', '')
        if label in ('', 'descriptionText'):
            desc_text = _const_string(arg)
        elif label == 'categoryName':
            category = _const_string(arg)
        elif label == 'searchKeywords' and arg.get('valueKind') == 'Array' and isinstance(arg.get('value'), list):
            keywords = [{'alternatives': [], 'key': s}
                        for elem in arg['value']
                        if (s := _const_string(elem)) is not None]
    if desc_text is None:
        return None
    meta = {'descriptionText': {'alternatives': [], 'key': desc_text}, 'searchKeywords': keywords}
    if category is not None:
        meta['categoryName'] = {'title': {'alternatives': [], 'key': category}}
    return meta


def synthesize_appintents_metadata(const_files, tools_version):
    """Builds Metadata.appintents JSON from swiftc's constant-value extraction (.swiftconstvalues)
    so Command Line Tools builds (which have swiftc -emit-const-values but lack Xcode's
    appintentsmetadataprocessor) package identical interactive widget metadata regardless of Swift
    declaration order, initializers, extensions, or extra protocol conformances. When Xcode's
    appintentsmetadataprocessor is present, make_widgets cross-checks extract.actionsdata and
    version.json for exact equality and validates parsing with appintentsnltrainingprocessor."""
    actions = {}
    for const_file in const_files:
        if not const_file.is_file():
            continue
        entries = json.loads(const_file.read_text())
        for entry in entries:
            conformances = set(entry.get('conformances', []))
            unsupported = sorted(conformances & _UNSUPPORTED_CLT_PROTOCOLS)
            if unsupported:
                raise SystemExit(f"{entry.get('typeName')} conforms to {', '.join(unsupported)}, "
                                 f"which requires Xcode appintentsmetadataprocessor")
            if 'AppIntents.AppIntent' not in conformances:
                continue
            fq_name = entry['typeName']
            prefix = WIDGETS_MODULE + '.'
            identifier = fq_name[len(prefix):] if fq_name.startswith(prefix) else fq_name
            mangled = entry['mangledTypeName']
            static_props = {}
            for prop in entry.get('properties', []):
                if 'AppIntents.IntentParameter' in prop.get('type', ''):
                    raise SystemExit(f"{fq_name} uses @Parameter, which requires Xcode appintentsmetadataprocessor")
                if prop.get('isStatic') == 'true' and 'label' in prop:
                    static_props[prop['label']] = prop
            title_str = _const_string(static_props.get('title'))
            desc_meta = _const_description(static_props.get('description'))
            if title_str is None or desc_meta is None:
                raise SystemExit(f"Cannot extract static AppIntent title/description from {fq_name}")
            open_app = _const_bool(static_props.get('openAppWhenRun'), default=False)
            discoverable = _const_bool(static_props.get('isDiscoverable'), default=True)
            actions[identifier] = {
                'assistantDefinedSchemaTraits': [],
                'assistantDefinedSchemas': [],
                'authenticationPolicy': 0,
                'availabilityAnnotations': {'LNPlatformNameWildcard': {'introducedVersion': '*'}},
                'descriptionMetadata': desc_meta,
                'effectiveBundleIdentifiers': [],
                'fullyQualifiedTypeName': fq_name,
                'identifier': identifier,
                'isAuthPolExplicit': False,
                'isDiscoverable': discoverable,
                'mangledTypeName': mangled,
                'mangledTypeNameByBundleIdentifier': {},
                'mangledTypeNameByBundleIdentifierV2': {},
                'mangledTypeNameV2': mangled,
                'openAppWhenRun': open_app,
                'outputFlags': 0,
                'parameters': [],
                'presentationStyle': 0,
                'requiredCapabilities': [],
                'supportedModes': 2 if open_app else 1,
                'systemProtocolMetadata': [],
                'systemProtocolMetadataV2': [],
                'systemProtocols': [],
                'title': {'alternatives': [], 'key': title_str},
                'typeSpecificMetadata': [],
                'visibilityMetadata': {'assistantOnly': False, 'isDiscoverable': discoverable},
            }
    if not actions:
        raise SystemExit('No AppIntent conformances found in swiftconstvalues output')
    extract_payload = {
        'actions': dict(sorted(actions.items())),
        'assistantEntities': [],
        'assistantIntentNegativePhrases': [],
        'assistantIntents': [],
        'autoShortcuts': [],
        'entities': {},
        'enums': [],
        'generator': {'name': 'xcode-tools', 'version': tools_version},
        'negativePhrases': [],
        'queries': {},
        'shortcutTileColor': 14,
        'version': 1,
    }
    version_payload = {'toolsVersion': tools_version, 'version': '3.0'}
    return extract_payload, version_payload


def make_widgets(sdk, app, tmp_dir, env, dev, target=TARGET):
    appex = app/'Contents/PlugIns'/WIDGETS_APPEX
    (appex/'Contents/MacOS').mkdir(parents=True)
    resources = appex/'Contents/Resources'
    resources.mkdir(parents=True)
    binary = appex/'Contents/MacOS'/WIDGETS_EXECUTABLE

    toolchain_dir, xcode_build = toolchain_info(env)
    appintents_json = toolchain_dir/'usr/share/swift/SwiftConstantValues/AppIntents.json'
    processor = None
    nl_processor = None
    if appintents_json.is_file():
        try:
            processor = subprocess.check_output(['xcrun', '--find', 'appintentsmetadataprocessor'],
                                                text=True, stderr=subprocess.DEVNULL, env=env).strip()
        except subprocess.CalledProcessError:
            processor = None
        try:
            nl_processor = subprocess.check_output(['xcrun', '--find', 'appintentsnltrainingprocessor'],
                                                   text=True, stderr=subprocess.DEVNULL, env=env).strip()
        except subprocess.CalledProcessError:
            nl_processor = None

    sources = WIDGET_SHARED + WIDGET_LIB + [WIDGET_MAIN]
    work = tmp_dir/('widgets-' + target)
    work.mkdir(parents=True, exist_ok=True)
    protocols = (json.loads(appintents_json.read_text())['constValueProtocols']
                 if appintents_json.is_file() else APPINTENTS_CONST_PROTOCOLS)
    protocols_file = work/'appintents-protocols.json'
    protocols_file.write_text(json.dumps(protocols))

    output_file_map = {}
    const_files = []
    for idx, src in enumerate(sources):
        cv = work/('f%d.swiftconstvalues' % idx)
        output_file_map[str(src)] = {'object': str(work/('f%d.o' % idx)), 'const-values': str(cv)}
        const_files.append(cv)
    ofm_path = work/'output-file-map.json'
    ofm_path.write_text(json.dumps(output_file_map))

    # Swift @main WidgetBundle extensions must keep _main as LC_MAIN so Swift calls
    # WidgetBundle.main() before entering ExtensionFoundation/_NSExtensionMain
    # (verified against CalculatorWidget.appex and RemindersWidgetExtension.appex);
    # -Xlinker -u -Xlinker _NSExtensionMain retains _NSExtensionMain in the symbol
    # table without bypassing WidgetBundle registration. Both Xcode and Command Line
    # Tools swiftc emit .swiftconstvalues via -emit-const-values.
    extra = (['-parse-as-library', '-application-extension', '-module-name', WIDGETS_MODULE, '-O'] +
             (['-DACE_DEV'] if dev else []) +
             ['-emit-const-values', '-output-file-map', str(ofm_path),
              '-Xfrontend', '-const-gather-protocols-file', '-Xfrontend', str(protocols_file),
              '-Xlinker', '-u', '-Xlinker', '_NSExtensionMain'])
    swiftc(sdk, binary, sources, extra, env, frameworks=WIDGET_FRAMEWORKS, target=target)
    synthesized_extract, synthesized_version = synthesize_appintents_metadata(const_files, xcode_build)

    if processor is not None:
        sources_list = work/'widget-sources.txt'
        sources_list.write_text('\n'.join(str(s) for s in sources) + '\n')
        const_list = work/'widget-constvals.txt'
        const_list.write_text('\n'.join(str(c) for c in const_files if c.is_file()) + '\n')
        proc = subprocess.run([processor,
                               '--output', str(resources),
                               '--toolchain-dir', str(toolchain_dir),
                               '--module-name', WIDGETS_MODULE,
                               '--sdk-root', str(sdk),
                               '--xcode-version', xcode_build,
                               '--platform-family', 'macOS',
                               '--deployment-target', MINIMUM_MACOS,
                               '--target-triple', target,
                               '--binary-file', str(binary),
                               '--source-file-list', str(sources_list),
                               '--swift-const-vals-list', str(const_list),
                               '--compile-time-extraction'],
                              env=env, capture_output=True, text=True)
        actions_file = resources/'Metadata.appintents/extract.actionsdata'
        version_file = resources/'Metadata.appintents/version.json'
        if proc.returncode != 0 or not actions_file.is_file() or not version_file.is_file():
            raise SystemExit('appintentsmetadataprocessor failed:\n' + (proc.stderr or proc.stdout).strip())
        extracted_payload = json.loads(actions_file.read_text())
        extracted_version = json.loads(version_file.read_text())
        if extracted_payload != synthesized_extract or extracted_version != synthesized_version:
            raise SystemExit('Command Line Tools AppIntents synthesizer drifted from appintentsmetadataprocessor')
        if nl_processor is not None:
            nl_dir = work/'nl-validate/Metadata.appintents'
            nl_tmp = work/'nl-tmp'
            nl_product = work/'nl-product'
            nl_dir.mkdir(parents=True, exist_ok=True)
            nl_tmp.mkdir(parents=True, exist_ok=True)
            nl_product.mkdir(parents=True, exist_ok=True)
            (nl_dir/'extract.actionsdata').write_text(json.dumps(synthesized_extract, separators=(',', ':'), sort_keys=True))
            (nl_dir/'version.json').write_text(json.dumps(synthesized_version, indent=2, sort_keys=True))
            nl = subprocess.run([nl_processor, '--extracted-metadata-path', str(nl_dir),
                                 '--infoplist-path', str(ACE/'Widgets/Info.plist'),
                                 '--temp-dir-path', str(nl_tmp), '--bundle-id', WIDGETS_ID,
                                 '--product-path', str(nl_product)],
                                env=env, capture_output=True, text=True)
            nl_out = (nl.stdout or '') + (nl.stderr or '')
            if nl.returncode != 0 or 'error:' in nl_out.lower():
                raise SystemExit('appintentsnltrainingprocessor rejected synthesized metadata:\n' + nl_out.strip())
    else:
        meta_dir = resources/'Metadata.appintents'
        meta_dir.mkdir(parents=True, exist_ok=True)
        (meta_dir/'extract.actionsdata').write_text(json.dumps(synthesized_extract, separators=(',', ':'), sort_keys=True))
        (meta_dir/'version.json').write_text(json.dumps(synthesized_version, indent=2, sort_keys=True))

    info = plistlib.loads((ACE/'Widgets/Info.plist').read_bytes())
    ext = info.get('NSExtension') or {}
    if (info.get('CFBundleIdentifier') != WIDGETS_ID or
            info.get('CFBundleExecutable') != WIDGETS_EXECUTABLE or
            info.get('CFBundlePackageType') != 'XPC!' or
            info.get('LSMinimumSystemVersion') != MINIMUM_MACOS or
            ext.get('NSExtensionPointIdentifier') != 'com.apple.widgetkit-extension'):
        raise SystemExit('Widgets/Info.plist does not describe the WidgetKit app extension')
    shutil.copyfile(ACE/'Widgets/Info.plist', appex/'Contents/Info.plist')
    return appex, binary


def make_app(sdk, package, tmp_dir, env, dev, target=TARGET):
    app = package/APP
    (app/'Contents/MacOS').mkdir(parents=True)
    binary = app/'Contents/MacOS'/EXECUTABLE
    swiftc(sdk, binary, SHARED + APP_SOURCES,
           ['-parse-as-library', '-O'] + (['-DACE_DEV'] if dev else []),
           env, frameworks=APP_FRAMEWORKS, target=target)
    info = plistlib.loads((ACE/'App/Info.plist').read_bytes())
    if (info.get('CFBundleIdentifier') != APP_ID or info.get('CFBundleExecutable') != EXECUTABLE or
            info.get('LSUIElement') is not True or info.get('LSMinimumSystemVersion') != MINIMUM_MACOS):
        raise SystemExit('Info.plist does not describe the menu-bar app')
    shutil.copyfile(ACE/'App/Info.plist', app/'Contents/Info.plist')
    (app/'Contents/PkgInfo').write_bytes(b'APPL????')
    appex, widgets_binary = make_widgets(sdk, app, tmp_dir, env, dev=dev, target=target)
    return app, binary, appex, widgets_binary


def check_launchd():
    daemon = plistlib.loads((ACE/'Daemon/org.bigsurf.aced.plist').read_bytes())
    if (daemon.get('Label') != DAEMON_ID or daemon.get('ProgramArguments') != [DAEMON_INSTALLED] or
            daemon.get('UserName') != 'root' or daemon.get('MachServices') != {DAEMON_ID: True} or
            daemon.get('RunAtLoad') is not True):
        raise SystemExit('LaunchDaemon does not start aced as root with its Mach service at load')
    agent = plistlib.loads((ACE/'App/org.bigsurf.ace.plist').read_bytes())
    if (agent.get('Label') != APP_ID or agent.get('ProgramArguments') != [APP_INSTALLED] or
            agent.get('LimitLoadToSessionType') != 'Aqua' or
            'UserName' in agent or 'MachServices' in agent):
        raise SystemExit('LaunchAgent does not start the installed app for the console user only')
    if agent.get('KeepAlive') is not True or agent.get('ThrottleInterval') != 2:
        raise SystemExit('Ace requires unconditional KeepAlive and a two-second launch throttle')


def fresh(output):
    output = output.resolve()
    if output == ROOT/'refs' or ROOT/'refs' in output.parents:
        raise SystemExit('Output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh output directory')
    output.mkdir(parents=True, mode=0o700)
    return output


def build(args):
    output = fresh(args.output)
    before = inputs()
    check_launchd()
    check_entitlements()
    with tempfile.TemporaryDirectory(prefix='ace-build-tmp-') as tmp_raw:
        tmp_dir = Path(tmp_raw).resolve()
        env = tool_env(tmp_dir, args.developer_dir)
        sdk = choose_sdk(args.sdk, env)
        clang_version = check_toolchain(sdk, env)
        identity, identity_label = find_signing_identity(env, adhoc=args.adhoc)
        package = output/'package'
        (package/'ace/bin').mkdir(parents=True)
        aced = package/'ace/bin/aced'
        swiftc(sdk, aced, SHARED + DAEMON_LIB + [DAEMON_MAIN], ['-O'], env)
        daemon_deps = check_binary(aced, sdk, env)
        daemon_cdhash = sign(aced, DAEMON_ID, env, identity=identity)
        app, binary, appex, widgets_binary = make_app(sdk, package/'ui', tmp_dir, env, dev=False)
        app_deps = check_binary(binary, sdk, env)
        widgets_deps = check_binary(widgets_binary, sdk, env)
        # Sign the inner WidgetKit extension first with its App Sandbox + App Group entitlements,
        # then sign the outer app bundle with its App Group entitlement and verify deep + CSREQ.
        widgets_cdhash = sign(appex, WIDGETS_ID, env, identity=identity,
                              entitlements=WIDGETS_ENTITLEMENTS)
        app_cdhash = sign(app, APP_ID, env, identity=identity,
                          entitlements=APP_ENTITLEMENTS, deep_verify=True)
        verify_csreq(app, tmp_dir, env)
        (package/'launchd').mkdir()
        shutil.copyfile(ACE/'Daemon/org.bigsurf.aced.plist', package/'launchd/org.bigsurf.aced.plist')
        shutil.copyfile(ACE/'App/org.bigsurf.ace.plist', package/'launchd/org.bigsurf.ace.plist')
        subprocess.run(['plutil', '-lint', *map(str, (package/'launchd').iterdir()),
                        str(app/'Contents/Info.plist'), str(appex/'Contents/Info.plist'),
                        str(APP_ENTITLEMENTS), str(WIDGETS_ENTITLEMENTS)],
                       env=env, check=True, stdout=subprocess.DEVNULL)
        swift_version = subprocess.check_output(['xcrun', 'swiftc', '--version'], text=True,
                                                stderr=subprocess.STDOUT, env=env).strip()
    files = {}
    for p in sorted(package.rglob('*')):
        if p.is_symlink():
            raise SystemExit('Package contains a link: ' + str(p))
        if p.is_file():
            relative = str(p.relative_to(package))
            if not re.fullmatch(r'[A-Za-z0-9._/ -]+', relative):
                raise SystemExit('Unsupported package file name: ' + relative)
            files[relative] = digest(p)
    if inputs() != before:
        raise SystemExit('An input changed while building')
    sdk_ver = sdk_version(sdk)
    manifest = {'component': 'BigSurf Ace (aced, app, and widgets)', 'architecture': 'x86_64',
                'minimum_macos': MINIMUM_MACOS, 'sdk': str(sdk), 'sdk_version': sdk_ver,
                'clang': clang_version, 'swiftc': swift_version, 'signing_identity': identity_label,
                'aced': {'installed': DAEMON_INSTALLED, 'cdhash': daemon_cdhash, 'dynamic_dependencies': daemon_deps},
                'app': {'installed': APP_INSTALLED, 'cdhash': app_cdhash, 'dynamic_dependencies': app_deps},
                'widgets': {'installed': WIDGETS_INSTALLED, 'cdhash': widgets_cdhash,
                            'dynamic_dependencies': widgets_deps},
                'protocol_version': 1, 'package_files': files, 'inputs': before, 'hardware_tested': False}
    (output/'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(package)


def run_tests(binary, argv, env, log):
    # Host tests always execute as native binaries (arm64 on Apple Silicon, x86_64 on Intel);
    # newly compiled x86_64 binaries are never run under Rosetta on an arm64 host.
    run = subprocess.run([str(binary), *argv], capture_output=True, text=True, timeout=600,
                         env=dict(env, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1'))
    log.write_text(run.stdout + run.stderr)
    if run.returncode != 0 or not run.stdout.startswith('PASS'):
        detail = (run.stderr or run.stdout).strip()
        raise SystemExit(('Tests failed; see ' + str(log)) + (('\n' + detail) if detail else ''))
    return run.stdout.strip()


def run_test_suite(output, requested_sdk, developer_dir=None):
    if os.geteuid() == 0:
        raise SystemExit('Run without root')
    before = inputs()
    env = tool_env(output, developer_dir)
    sdk = choose_sdk(requested_sdk, env)
    clang_version = check_toolchain(sdk, env)
    flags = ['-g', '-sanitize=address']
    daemon_tests = output/'ace-daemon-tests'
    swiftc(sdk, daemon_tests, SHARED + DAEMON_LIB + DAEMON_TESTS, flags, env, target=HOST_TARGET)
    app_tests = output/'ace-app-tests'
    swiftc(sdk, app_tests, SHARED + APP_MODEL + APP_TESTS, flags, env, frameworks=['-framework', 'AppKit'], target=HOST_TARGET)
    widget_tests = output/'ace-widget-tests'
    swiftc(sdk, widget_tests, WIDGET_SHARED + WIDGET_LIB + WIDGET_TESTS,
           ['-parse-as-library', *flags], env, frameworks=WIDGET_FRAMEWORKS, target=HOST_TARGET)
    fixtures = output/'fx'
    fixtures.mkdir(mode=0o700)
    results = [run_tests(daemon_tests, [str(fixtures)], env, output/'daemon-tests.log'),
               run_tests(app_tests, [], env, output/'app-tests.log'),
               run_tests(widget_tests, [], env, output/'widget-tests.log')]
    if inputs() != before:
        raise SystemExit('An input changed during the run')
    record = {'verdict': 'pass', 'results': results, 'sdk': str(sdk), 'clang': clang_version, 'target': HOST_TARGET,
              'scope': 'host only: Engine, SettingsStore, Handlers, StatusCollector, AceServer/AceClient over anonymous '
                       'XPC against IOKit, sysctl and NVRAM doubles; AppModel and TelemetryHistoryModel against a fake '
                       'daemon; WidgetSnapshot wire round-trip; SurfaceWidgetProvider 300s standby guard and interactive '
                       'AppIntents over notifyd and temporary App Group storage; no IOKit, launchd or root',
              'inputs': before, 'hardware_tested': False}
    (output/'tests.json').write_text(json.dumps(record, indent=2) + '\n')
    for r in results:
        print(r)


def test(args):
    if args.output is not None:
        run_test_suite(fresh(args.output), args.sdk, args.developer_dir)
        return
    with tempfile.TemporaryDirectory(prefix='ace-test-') as tmp:
        run_test_suite(Path(tmp).resolve(), args.sdk, args.developer_dir)


def dev(args):
    output = fresh(args.output)
    with tempfile.TemporaryDirectory(prefix='ace-dev-tmp-') as tmp_raw:
        tmp_dir = Path(tmp_raw).resolve()
        env = tool_env(tmp_dir, args.developer_dir)
        sdk = choose_sdk(args.sdk, env)
        check_toolchain(sdk, env)
        identity, _ = find_signing_identity(env, adhoc=args.adhoc)
        swiftc(sdk, output/'aced-dev', SHARED + DAEMON_LIB + [ACE/'tests/daemon/FakeBus.swift', DEV_MAIN],
               ['-O'], env, target=HOST_TARGET)
        swiftc(sdk, output/'aced', SHARED + DAEMON_LIB + [DAEMON_MAIN], ['-O'], env, target=HOST_TARGET)
        app, _, appex, _ = make_app(sdk, output, tmp_dir, env, dev=True, target=HOST_TARGET)
        sign(appex, WIDGETS_ID, env, identity=identity, entitlements=WIDGETS_ENTITLEMENTS)
        sign(app, APP_ID, env, identity=identity, entitlements=APP_ENTITLEMENTS, deep_verify=True)
    state = output/'state'
    state.mkdir(mode=0o700)
    agent = {'Label': DEV_SERVICE, 'ProgramArguments': [str(output/'aced-dev'), '--service', DEV_SERVICE,
                                                        '--dir', str(state)] + (['--refuse', args.refuse] if args.refuse else []),
             'MachServices': {DEV_SERVICE: True}, 'RunAtLoad': True, 'StandardErrorPath': str(output/'aced-dev.log')}
    plist = output/(DEV_SERVICE + '.plist')
    plist.write_bytes(plistlib.dumps(agent))
    domain = 'gui/%d' % os.getuid()
    executable = app/'Contents/MacOS'/EXECUTABLE
    print('launchctl bootstrap %s %s' % (domain, plist))
    print('%s/aced --service %s get' % (output, DEV_SERVICE))
    print('%s/aced --service %s status' % (output, DEV_SERVICE))
    print("'%s' --service %s --open-settings" % (executable, DEV_SERVICE))
    print('launchctl kill SIGUSR1 %s/%s   # SAMTelemetry reload: reapply' % (domain, DEV_SERVICE))
    print('launchctl bootout %s/%s' % (domain, DEV_SERVICE))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    for name in ('build', 'test', 'dev'):
        p = sub.add_parser(name)
        p.add_argument('--output', type=Path, required=(name != 'test'))
        p.add_argument('--sdk', help='SDK path (default: a macOS 26 SDK when installed)')
        p.add_argument('--developer-dir', help='Developer directory (Xcode or Command Line Tools)')
        if name in ('build', 'dev'):
            p.add_argument('--adhoc', action='store_true',
                           help='sign with ad-hoc identity (-) instead of an Apple Development keychain identity')
        if name == 'dev':
            p.add_argument('--refuse', help='a platform-profile choice the SAMTelemetry double refuses')
    args = parser.parse_args()
    {'build': build, 'test': test, 'dev': dev}[args.command](args)


if __name__ == '__main__':
    main()
