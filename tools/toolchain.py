"""The toolchain profile the x86_64 kext builds take (Repo R2, #828), shared by build-watchdog.py, build-btskip.py,
build-sched.py, build-power.py and (#829) the input stack: build-lpss-gpio.py, build-lpss-i2c.py, build-lpss-hid.py,
build-lpss-buttons.py, build-typecover.py, build-sam-clients.py and build-sam-wake.py; and (#831) the display and
accelerator builds (build-display.py, preflight-display.py, test-display.py, build-accel.py) and, under the
'xe' profile, tools/preflight-xe.py for build-xe.py; and (#864 R5b) build-package-diag.py,
build-be201-wifi-runtime.py, build-be201-bluetooth-runtime.py and the build-be201.py diagnostics.

The builds used to require `xcodebuild -version` to print "Xcode 27.2", which refuses a machine with only the
Command Line Tools. They now take any developer directory (full Xcode or the Command Line Tools) whose Apple clang
and macOS SDK meet config/toolchain.json, and record the exact facts (developer directory, clang version line,
SDK path, version and build) in toolchain.json beside the build. The pins on dependency archives and the KDK are
unchanged. Import with importlib from a script run as python3 -I.

The developer directory is --developer-dir when given, else DEVELOPER_DIR (as xcrun reads it, so a script started by
another under a chosen toolchain, such as test-display.py running build-display.py, keeps it), else xcode-select -p.

Profiles (config/toolchain.json): 'kext', 'xe' and 'tool' (userspace run helpers: build-tcc-probe.py) take Apple
clang and the macOS SDK at least at the given majors,
the floor being what macOS 26 offers (Command Line Tools 26: Apple clang 17, SDK 26; owner, 2026-11-20). #831 had
pinned 'xe' to exactly Apple clang 21; build-xe.py now keys its vendored-warning counts and the glue's -Werror by
the Apple clang major (kexts/BigSurfXe/build-config.json vendored_warning_tables) and links the
libclang_rt.cc_kext.a of the clang in use (R5a)."""
import json
import os
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parent.parent
PROFILE = ROOT / 'config/toolchain.json'
XCRUN = '/usr/bin/xcrun'
KEXT_FRAME_FLAGS = ('-Wframe-larger-than=4000', '-Werror=frame-larger-than')
DENIED_KEXT_IMPORTS = {'____chkstk_darwin'}


def check_kext_imports(binary, env):
    """The kext link permits dynamic lookup, but XNU cannot resolve clang's stack probe."""
    names = subprocess.check_output([XCRUN, 'nm', '-ju', binary], env=env, text=True)
    denied = DENIED_KEXT_IMPORTS.intersection(names.splitlines())
    if denied:
        raise SystemExit(f'{binary}: denied kext imports: {", ".join(sorted(denied))}')


class ToolchainError(Exception):
    pass


def developer_dir(given=None, run=subprocess.check_output, environ=None):
    if given:
        return str(pathlib.Path(given).resolve())
    chosen = (os.environ if environ is None else environ).get('DEVELOPER_DIR')
    if chosen:
        return str(pathlib.Path(chosen).resolve())
    try:
        return run(['/usr/bin/xcode-select', '-p'], text=True).strip()
    except (OSError, subprocess.CalledProcessError) as e:
        raise ToolchainError(f'no developer directory: pass --developer-dir or install the Command Line Tools ({e})')


def facts(given=None, run=subprocess.check_output, environ=None, sdk='macosx'):
    """(env, facts) for the developer directory GIVEN and named SDK, or the chosen defaults."""
    env = (os.environ if environ is None else environ).copy()
    env['DEVELOPER_DIR'] = developer_dir(given, run, env)

    def ask(*argv):
        try:
            return run([XCRUN, *argv], text=True, env=env, stderr=subprocess.DEVNULL).strip()
        except (OSError, subprocess.CalledProcessError) as e:
            raise ToolchainError(f'xcrun {" ".join(argv)} failed under {env["DEVELOPER_DIR"]}: {e}')
    clang = ask('clang', '--version').splitlines()[0]
    found = {
        'developer_dir': env['DEVELOPER_DIR'],
        'kind': 'xcode' if pathlib.Path(env['DEVELOPER_DIR'], 'usr/bin/xcodebuild').is_file() else
                'command-line-tools',
        'clang': clang,
        'sdk': sdk,
        'sdk_path': ask('--sdk', sdk, '--show-sdk-path'),
        'sdk_version': ask('--sdk', sdk, '--show-sdk-version'),
        'sdk_build': ask('--sdk', sdk, '--show-sdk-build-version'),
    }
    return env, found


def clang_major(line):
    """The Apple clang major of a `clang --version` first line, or None for another compiler."""
    match = re.match(r'Apple clang version (\d+)\.', line)
    return int(match.group(1)) if match else None


def check(found, profile):
    """Refusal text when FOUND does not meet PROFILE (a config/toolchain.json profile), else None."""
    match = re.match(r'Apple clang version (\d+)\.', found['clang'])
    if not match:
        return f'not Apple clang: {found["clang"]!r}'
    if int(match.group(1)) < profile.get('clang_major_min', 0):
        return f'Apple clang {match.group(1)} is older than {profile["clang_major_min"]}: {found["clang"]!r}'
    sdk = re.match(r'(\d+)', found['sdk_version'])
    if not sdk or int(sdk.group(1)) < profile['sdk_major_min']:
        return f'macOS SDK {found["sdk_version"]!r} is older than {profile["sdk_major_min"]}'
    if not pathlib.Path(found['sdk_path']).is_dir():
        return f'macOS SDK path is not a directory: {found["sdk_path"]}'
    return None


def require(parser, given=None, run=subprocess.check_output, profile_path=PROFILE, profile='kext', sdk='macosx'):
    """(env, sdkroot, facts) for a kext build, or parser.error with the reason."""
    try:
        env, found = facts(given, run, sdk=sdk)
    except ToolchainError as e:
        parser.error(str(e))
    reason = check(found, json.loads(profile_path.read_text())[profile])
    if reason:
        parser.error(f'toolchain refused ({found["developer_dir"]}): {reason}')
    return env, found['sdk_path'], found


def record(directory, found):
    (pathlib.Path(directory) / 'toolchain.json').write_text(json.dumps(found, indent=2, sort_keys=True) + '\n')
