#!/usr/bin/env python3
"""Provision the BigSurf components on a macOS system volume over ssh (#651 Platform M4a). Run with python3 -I.

  provision.py --plan [--manifest M]          print the steps, reboots and owner actions; contacts nothing
  provision.py --host ALIAS [--manifest M]    apply every component in dependency order, resuming a previous run
  provision.py --check-running --host ALIAS   read every component back from the running system and apply nothing

Everything BigSurf adds outside the ESP is listed in a manifest (default private/platform/provision-manifest.json):
AuxKC kexts, the Wi-Fi and Bluetooth packages, BigSurf Ace (aced and its menu-bar app; `--ace-entry BUILD` prints
the entry for a build-ace.py build), the touch user agents (`--touch-keyboard-entry BINARY`, `--pen-session-entry
BINARY`), the on-demand touch tools (`--touch-receiver-entry APP`, `--contact-probe-entry BINARY`: installed
and signature-checked, no job), the Metal plugin kit (a `vtdec` N on it requires the kit's video decoder and
bigsurf-metal-vtdec=N in the everyday boot-args), the heartbeat daemon, the scheduler
daemon bigsurf-schedd (`--sched-entry BUILD`: bootout, wait, bootstrap; read back running, socket and `bigsurf-sched
status`) and its boot guard (kind `sched-guard`: clean:0 only when the NVRAM record does not exist), display overrides, pmset, automatic macOS updates off (kind `updates`: the kernel patches are pinned to the
installed build), the root helper
and its sudoers rule, and boot-args; an app for /Applications (`--chrome-launcher-entry APP`: never replaces a
bundle with another identifier), /opt trees with an optional per-user LaunchAgent (`--hecate-entry KIT`,
`--va-entry BUILD`; an entry with "enabled": false is skipped by a run, --check-running and --plan), and the ESP
kit's kext UUIDs that final reads back (`--esp-uuids KIT [--esp-tree PULL]` fills final.esp_uuids; the ESP kit
itself is installed by tools/surface.py install, never here; the everyday boot-args, which carry no
amfi_get_out_of_my_way, come after the amfi read-back of that kit's BigSurfAMFI in the running boot). Each
component is applied with the installer that already exists for it (tools/surface.py, tools/stage-auxkc.py, tools/stage-metal-plugin.py, the package's own
bigsurf-wifi-install / bigsurf-bluetooth-install); only plain files without an installer (the heartbeat daemon, the
display overrides) are placed here with install(1).

Per component: read back first (already in place: nothing is done), apply, read back again (version, hash, CDHash,
loaded UUID). A read-back that does not match after applying stops the run (exit 1). Every finished step is recorded
in private/platform/provision/<alias>-<user>/state.json; a rerun skips finished steps whose manifest entry is
unchanged and resumes at the failed one.

The user name, uid and home are never taken from the manifest: the manifest may only say {user}, {uid} and {home},
filled from the target (`id -un`, `id -u`, `$HOME`); a literal /Users/<name> in the manifest is refused. The target
is user@host from private/surface-access.json (the file every tool follows); --host must name its host, so set
`host`, `user` and `sudo_password` there for the new account first.

Reboots are batched: one into the inert boot (no bigsurf-display=2; do_auxkc installs the display kext only there)
after every package is in place, one back into the everyday boot-args after both AuxKC kexts and the plugin. A reboot
runs only when a step it depends on changed something. Exit codes: 0 done, 1 failed or read-back mismatch, 2 bad
manifest or arguments.

--rebuild-manifest OUT --base M --name N --esp-kit KIT --esp-tree PULL --sched-build B --bt-build B --touch-build B
--va-build B (#657 M4a) regenerates final.esp_uuids and the sched, Bluetooth, touch and VA entries with the generators
above, keeps every other component of the base, fills derived_from from the arguments, checks the result as --plan
does and writes it, keeping the previous OUT as OUT.<its name>-<date>; a missing source is exit 2. Rerun it after the
last kit change: the ESP kit names the kexts final reads back. With --heartbeat-build, --overrides and
--chrome-launcher-build it regenerates those entries too. --metal-recipes TAR (with --metal-kit, #867) gives the metal
entry a recipe set from a warm system's shader store (`tar -C /Library/GPUBundles/BigSurfShaderStore -cf TAR
recipes`, kept under private/): after the kit, the step puts it hash-checked into the store's spool and marks the store
seeded, so the fill replays it before first use and regardless of the power source.

From the template (#830 Repo R4: config/provision-manifest.template.json, the default --base) every build argument is
optional: a component is generated from the build named for it or left out with every reference to it, and so is a
component that requires one left out (inert-args, the reboots, everyday-args and metal need accel and display);
--overrides and --everyday-args default to config/display-overrides and config/everyday-args.txt, and opencore's
builds come from tools/surface.py. --lease-holder H names the caller's lease and drops the release step.
tools/bigsurf.py install writes such a manifest to private/platform/provision-manifest.local.json, the default
--manifest where private/platform/provision-manifest.json does not exist (as on the Surface).

provision.py seed --volume V [--authorized-key PUB] [--host ALIAS]   first boot of a fresh installation: build the payload
provision.py seed --payload-out DIR [--authorized-key PUB]           the same payload as a folder (Install BigSurf.command)
provision.py seed --remove --volume V [--host ALIAS]                 undo the seed on V
seed (fresh installation) builds the payload on this host: the steps a root LaunchDaemon can run before anyone logs
in (kinds updates, pmset, files: every file hash-checked), tools/provision-firstboot.sh and its LaunchDaemon, and an
optional authorized key; everything else is listed as "remaining over ssh" for the normal run. With --volume it copies
the payload to the running macOS named by private/surface-access.json (another system than the one on V) and runs
tools/provision-seed.sh there as root against V, the mount point of the unbooted system's Data volume. At its next
boots that system enables Remote Login, runs the steps, installs the key for the first account once Setup Assistant
has made it, writes provision.status and removes the daemon. The later ssh run reads those steps back as done. AuxKC
kexts, the Wi-Fi and Bluetooth packages, user agents and boot-args stay in the ssh run.

--check-running is the pin check before a fresh install: run against the external system that is in everyday use,
it reads every component back exactly as a provisioning run does (hashes, CDHash, AuxKC content, loaded UUIDs,
running jobs, everyday boot-args, pmset, automatic updates) and also checks the host-side sources, so exit 0 means the manifest holds
the running system's versions and a provisioning run will bring the new system to them. Its host passes on only
read-back commands (ReadOnlyHost); it takes no lease, reboots nothing and records no state. Exit 0 every component
matches, 1 one or more differ (each named with what was read).
"""
import argparse
import datetime
import hashlib
import io
import json
from pathlib import Path
import plistlib
import re
import runpy
import shlex
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parent.parent
ACCESS = ROOT / 'private/surface-access.json'
MANIFEST = ROOT / 'private/platform/provision-manifest.json'
LOCAL_MANIFEST = ROOT / 'private/platform/provision-manifest.local.json'   # tools/bigsurf.py install writes it
STATE_BASE = ROOT / 'private/platform/provision'
REMOTE_STAGE = '/Users/Shared/bigsurf-provision'
AUX_KC = '/Library/KernelCollections/AuxiliaryKernelExtensions.kc'   # tools/stage-auxkc.py AUX_KC
GPU_BUNDLE = '/Library/GPUBundles/BigSurfMTLDriver.bundle'           # tools/stage-metal-plugin.py TARGET
FILL_PLIST = '/Library/LaunchDaemons/org.bigsurf.shaderfill.plist'   # tools/stage-metal-plugin.py FILL_PLIST
# #867: a fresh installation's shader store starts with the previous system's recipes (the metal entry's `recipes`)
SHADER_STORE = '/Library/GPUBundles/BigSurfShaderStore'             # tools/stage-metal-plugin.py STORE
FILL_LABEL = 'org.bigsurf.shaderfill'                               # tools/stage-metal-plugin.py FILL_LABEL
RECIPE_MEMBER = re.compile(r'recipes/[0-9a-f]{64}\.json')          # nvmtl_recipe_load: <id>.json
RECIPE_FILE_MAX = 131072                                            # nvmtl_recipe.h NVMTL_RECIPE_FILE_MAX
LEASE = '/Users/Shared/bigsurf-lease.json'                           # tools/surface.py LEASE
FB_ARM = 'bigsurf-display=2'                                         # tools/stage-display.py FB_ARM
# While `surface.py hibernate arm` holds this file (#681), the pmset block and the S4 boot-args are its: a pmset
# apply would put sleep back to disabled under an armed record, and disarm restores the block it saved.
HIBERNATE_STATE = '/Users/Shared/bigsurf-hibernate-pmset.json'       # tools/surface.py HIBERNATE_STATE
HIBERNATE_ARGS = ('bigsurf-s4=1', '-hbfxdbg', 'acpi=0x1000000',     # tools/surface.py S4_ARG, HibernationFixup debug, ACPI_S0_ARG (#940)
                  'darkwake=2')                                   # tools/surface.py DARKWAKE_ARG (#965)
# Automatic macOS updates off (#657 M4a): a macOS update replaces the kernel the kernel patches are pinned to. Downloads
# stay as Setup Assistant set them; the read-back is the installing key.
SWU_PREF = '/Library/Preferences/com.apple.SoftwareUpdate'
SWU_KEY = 'AutomaticallyInstallMacOSUpdates'
KINDS = ('probe', 'lease', 'helper', 'pmset', 'updates', 'files', 'wifi', 'bluetooth', 'ace', 'agent', 'tool', 'opt', 'sched',
         'sched-guard', 'boot-args', 'reboot', 'auxkc', 'metal', 'opencore', 'amfi', 'final', 'release')
# BigSurfAMFI (#1073, kexts/BigSurfAMFI): the everyday boot-args carry no amfi_get_out_of_my_way, so AMFI stamps the
# Metal bundle and the Bluetooth helpers as platform binaries only through this ESP plugin's gate. The amfi step reads
# the dictionary the plugin publishes on the IORegistry root in the running boot (one text line, "State"="..." among
# its keys). Every state but `off` and `waiting` leaves our files stamped: `scoped` (the gate accepts our files),
# `global` (the gate accepts every file) and `failsafe-global` (the plugin set AMFI's own bypass globals).
AMFI_PROPERTY = 'BigSurfAMFI'
AMFI_READBACK = f"ioreg -d 1 -w0 -k {AMFI_PROPERTY} | grep -F '\"{AMFI_PROPERTY}\" ='; true"
AMFI_STAMPING = ('scoped', 'global', 'failsafe-global')
# The mount point of tools/surface-esp-helper.sh (MOUNT): the opencore read-back mounts the booted ESP there read-only.
ESP_MOUNT = '/Volumes/BIGSURF-ESP'
# bigsurf-schedd (#361, #644; tools/build-sched.py): a root LaunchDaemon in the system domain. The paths are the
# daemon's built-in defaults (bigsurf-schedd.cpp Options) and Ace's (PerformanceModes.swift schedulerPath/Socket).
SCHED_DIR = '/Library/Application Support/BigSurf/sched'
SCHED_LABEL = 'org.bigsurf.schedd'
SCHED_PLIST = f'/Library/LaunchDaemons/{SCHED_LABEL}.plist'
SCHED_SOCKET = '/var/run/bigsurf-schedd.sock'
SCHED_RULES_DIR = 'private/platform/sched'                           # sched_component writes the derived rules here
# BigSurf Ace (tools/build-ace.py build): aced is a LaunchDaemon in the system domain (it must run as root:
# Daemon/main.swift refuses any other euid, the driver setters go through IORegistryEntrySetCFProperties and the store
# is /Library/Preferences/org.bigsurf.ace.plist; clients are authorised against SCDynamicStoreCopyConsoleUser, which
# needs no per-user domain). The app is a LaunchAgent in /Library/LaunchAgents (LimitLoadToSessionType Aqua), loaded
# in gui/<console uid> by launchd at every login; an install bootstraps it into the console user's domain when
# someone is logged in (uid from /dev/console, as bigsurf-wifi-install does). Paths are build-ace.py's
# DAEMON_INSTALLED and APP_INSTALLED.
ACE_SUPPORT = '/Library/Application Support/BigSurf'
ACE_DESTS = {'ace/': ACE_SUPPORT + '/Ace/', 'ui/': '/Applications/'}
ACE_LEGACY_APP = ACE_SUPPORT + '/Apps/BigSurf Ace.app'
ACE_WIDGETS_REL = 'Contents/PlugIns/BigSurfAceWidgets.appex'
LSREGISTER = '/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister'
ACE_DAEMON, ACE_AGENT = 'org.bigsurf.aced', 'org.bigsurf.ace'
ACE_BUNDLE = 'org.bigsurf.ace'                                       # App/Info.plist CFBundleIdentifier
# The code requirement `identifier "org.bigsurf.ace"`, compiled: the bytes of FILE after
#   csreq -r='identifier "org.bigsurf.ace"' -b FILE          (xxd -p FILE; macOS 27.0.1)
# and `csreq -r FILE -t` prints the requirement back. It names no cdhash or certificate anchor, so both Apple
# Development and ad-hoc builds of Ace meet it.
ACE_CSREQ = 'fade0c000000002400000001000000020000000f6f72672e626967737572662e61636500'
ACE_LOGS = '/Library/Logs/BigSurf'                                   # org.bigsurf.aced.plist StandardErrorPath
VTDEC_DYLIB = 'Contents/MacOS/libbsvdec_vt.dylib'                   # NVMTLDevice.m nvmtl_vtdec_load: beside the plugin
VTDEC_ARG = 'bigsurf-metal-vtdec='                                  # plugin/nvmtl_vtdec.h
HOME_LITERAL = re.compile(r'/Users/(?!Shared(?:/|$))[^/\s"\']+')
TOUCH_KEYBOARD_PLIST = 'userspace/BigSurfTouch/org.bigsurf.touch-keyboard.plist'
PEN_SESSION_PLIST = 'userspace/BigSurfTouch/org.bigsurf.pen-session.plist'
TOOL_BIN = ACE_SUPPORT + '/bin'                                      # beside the touch agents' binaries
TOOL_APPS = ACE_SUPPORT + '/Apps'                                    # internal helper app bundles (e.g. touch receiver)
# Where a tool's application bundle may go: the internal BigSurf Apps folder, or /Applications for an app the owner
# opens directly or whose extensions pluginkit indexes (BigSurf Ace #1053, Chrome GPU launcher #691). /Applications
# already exists and is not provision's: the script never creates, chowns or chmods it, and never replaces a bundle
# there whose identifier is not the entry's.
APPS_DIRS = (TOOL_APPS, '/Applications')
PLACEHOLDER = re.compile(r'\{(user|uid|home)\}')

# Steps no tool can take: printed by --plan and at the end of a run.
OWNER_BEFORE = (
    'Setup Assistant on the new system: create the account (any name); skip Wi-Fi (it needs the BigSurf package).',
    'System Settings > General > Sharing: turn on Remote Login.',
    'Plug in the USB Ethernet adapter (the target alias must be surface-macos-lan until Wi-Fi is provisioned).',
)
OPERATOR_BEFORE = (
    'While the external system still runs: rebuild the manifest from the kits it runs, then '
    'provision.py --check-running --host <alias> must exit 0 (the manifest holds the running versions).',
    'private/surface-access.json: set user (the new account), sudo_password (its password) and host (the LAN alias).',
    '~/.ssh/config.d/surface.conf: set User to the new account on both aliases.',
    'ssh-copy-id -i ~/.ssh/<key>.pub <user>@surface-macos-lan (types the account password once).',
)
OWNER_AFTER = (
    'BigSurf WiFi menu: join the home network once (types its password; profiles never migrate).',
    'System Settings > Bluetooth: pair the M720 and the Flex Keyboard again (bonds stayed with the old system).',
    'System Settings > Users & Groups: Automatic login for the account, if wanted (the tools never change it).',
    'Apple ID / iCloud sign-in, if wanted.',
)


class ProvisionError(Exception):
    pass


class OwnerReboot(ProvisionError):
    """On the Surface itself the reboot step is left to the owner: surface.py reboot recorded it and exited 3. The
    step stays pending with its old boot session, so the rerun after the reboot resumes past it."""


class Mismatch(ProvisionError):
    pass


def q(value):
    return shlex.quote(str(value))


def sha256_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def now():
    return datetime.datetime.now().isoformat(timespec='seconds')


# ---------------------------------------------------------------------------
# Manifest

def check_home_literals(obj, where='manifest'):
    """A literal home path ties the manifest to one account; only {home} may name it."""
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k != 'derived_from':
                check_home_literals(v, f'{where}.{k}')
    elif isinstance(obj, list):
        for i, v in enumerate(obj):
            check_home_literals(v, f'{where}[{i}]')
    elif isinstance(obj, str):
        m = HOME_LITERAL.search(obj)
        if m:
            raise ProvisionError(f'{where} names {m.group(0)}; write {{home}} instead')


def order(components):
    """Topological order by `after`; the listed order breaks ties. Unknown names and cycles are errors."""
    by_id = {}
    for c in components:
        if c.get('id') in by_id:
            raise ProvisionError(f'duplicate component id {c.get("id")}')
        by_id[c['id']] = c
    for c in components:
        for key in ('after', 'unless_done', 'if_changed', 'loaded'):
            for dep in c.get(key, []):
                if dep not in by_id:
                    raise ProvisionError(f'{c["id"]}.{key} names unknown component {dep}')
    # Implicit: the lease comes before every step but the probe, its release after every other step.
    leases = [c['id'] for c in components if c['kind'] == 'lease']
    releases = {c['id'] for c in components if c['kind'] == 'release'}

    def deps(c):
        extra = []
        if c['kind'] not in ('probe', 'lease'):
            extra += leases
        if c['id'] in releases:
            extra += [o['id'] for o in components if o['id'] not in releases]
        return list(c.get('after', [])) + [d for d in extra if d != c['id']]
    done, out, active = set(), [], set()

    def visit(cid):
        if cid in done:
            return
        if cid in active:
            raise ProvisionError(f'dependency cycle through {cid}')
        active.add(cid)
        for dep in deps(by_id[cid]):
            visit(dep)
        active.discard(cid)
        done.add(cid)
        out.append(by_id[cid])

    for c in components:
        visit(c['id'])
    return out


def load_manifest(path):
    try:
        manifest = json.loads(Path(path).read_text())
    except (OSError, ValueError) as e:
        raise ProvisionError(f'{path}: {e}') from None
    if manifest.get('schema') != 1 or not isinstance(manifest.get('components'), list):
        raise ProvisionError(f'{path}: not a schema 1 provision manifest')
    for c in manifest['components']:
        if c.get('kind') not in KINDS:
            raise ProvisionError(f'{c.get("id")}: unknown kind {c.get("kind")}')
        if c['kind'] == 'tool':
            check_tool(c)
        if c['kind'] == 'opt':
            check_opt(c)
        if c['kind'] == 'sched':
            check_sched(c)
        if c['kind'] == 'opencore':
            check_opencore(c)
        if not isinstance(c.get('enabled', True), bool) or (c.get('enabled') is False and c['kind'] in
                                                              ('probe', 'lease', 'release', 'final')):
            raise ProvisionError(f'{c.get("id")}.enabled must be true or false (and probe, lease, release and '
                                 'final cannot be disabled)')
    disabled = {c['id'] for c in manifest['components'] if c.get('enabled') is False}
    for c in manifest['components']:
        needs = sorted(disabled & set(c.get('after', []) + c.get('loaded', []) + c.get('unless_done', [])))
        if needs and c['id'] not in disabled:
            raise ProvisionError(f'{c["id"]} depends on the disabled {", ".join(needs)}')
    check_home_literals(manifest)
    manifest['ordered'] = order(manifest['components'])
    check_vtdec(manifest)
    return manifest


def check_vtdec(manifest):
    """The decoder registers itself in every process that loads the plugin when kern.bootargs carries
    bigsurf-metal-vtdec=N (nvmtl_vtdec_decide); a metal step with `vtdec` N needs that token in the everyday args."""
    everyday = [c['value'].split() for c in manifest['components']
                if c['kind'] == 'boot-args' and FB_ARM in c['value'].split()]
    for c in manifest['components']:
        if c['kind'] == 'metal' and 'vtdec' in c:
            token = f'{VTDEC_ARG}{c["vtdec"]}'
            if str(c['vtdec']) not in '1234' or len(str(c['vtdec'])) != 1:
                raise ProvisionError(f'{c["id"]}.vtdec must be 1-4 (nvmtl_vtdec.h), not {c["vtdec"]!r}')
            if not everyday or any(token not in args for args in everyday):
                raise ProvisionError(f'{c["id"]}.vtdec {c["vtdec"]}: the everyday boot-args must carry {token}')


def ace_dest(rel):
    """Installed path of a file of a build-ace.py package (DIR/package/<rel>)."""
    for prefix, dest in ACE_DESTS.items():
        if rel.startswith(prefix):
            return dest + rel[len(prefix):]
    if rel == f'launchd/{ACE_DAEMON}.plist':
        return f'/Library/LaunchDaemons/{ACE_DAEMON}.plist'
    if rel == f'launchd/{ACE_AGENT}.plist':
        return f'/Library/LaunchAgents/{ACE_AGENT}.plist'
    raise ProvisionError(f'no install location for Ace package file {rel}')


def ace_component(build, root=ROOT, after=('bluetooth',)):
    """The manifest entry for a tools/build-ace.py build directory (relative to root): every package file with its
    installed path, hash and mode."""
    meta = json.loads((root / build / 'build.json').read_text())
    pkg = root / build / 'package'
    files = []
    for rel in meta['package_files']:
        files.append({'src': f'{build}/package/{rel}', 'dest': ace_dest(rel), 'sha256': sha256_file(pkg / rel),
                      'mode': '755' if (pkg / rel).stat().st_mode & 0o111 else '644'})
    app = next(f['dest'] for f in files if f['src'].endswith('/Contents/Info.plist'))[:-len('/Contents/Info.plist')]
    return {'id': 'ace', 'kind': 'ace', 'after': list(after), 'build': str(build),
            'cdhash': {'aced': meta['aced']['cdhash'], 'app': meta['app']['cdhash']},
            'daemon': ACE_DAEMON, 'agent': ACE_AGENT, 'app': app,
            'aced': next(f['dest'] for f in files if f['dest'].endswith('/bin/aced')), 'files': files}


def files_script(c, stage):
    """Root shell lines (under set -e) that place a files component staged as stage/<index> and (re)start its
    launchd job. A component with `replaces` (the label of a system job it takes over, whose plist stays) installs
    every file first; only then is the old job booted out and disabled, so a failed copy leaves it running. When the
    new job does not come up, the old one is enabled and bootstrapped again and the script fails. A component with
    `agent` (a LaunchAgent label among its files) stops that agent for the console user before the files change and
    loads it again only once the daemon is running. `retire_agent` removes a LaunchAgent of earlier installs."""
    script = ['set -e']
    if c.get('retire_agent'):   # #876: the filing agent of earlier installs is gone; clean a leftover one
        script += retire_sync_agent()
    agent = c.get('agent')
    if agent:
        agent_plist = next(f['dest'] for f in c['files'] if f['dest'].endswith(f'/Library/LaunchAgents/{agent}.plist'))
        agent_stop, agent_start = console_agent(agent, agent_plist, 'AGENT_CONSOLE')
        script += agent_stop
    for i, f in enumerate(c['files']):
        d = f['dest'].rsplit('/', 1)[0]
        script += [f'install -d -o root -g wheel -m 755 {q(d)}',
                   f'install -o root -g wheel -m {f["mode"]} {q(f"{stage}/{i}")} {q(f["dest"])}']
    label = c.get('launchd')
    if label:
        plist = next(f['dest'] for f in c['files'] if f['dest'].endswith(f'/{label}.plist'))
        script += [f'launchctl bootout system/{q(label)} 2>/dev/null || true']
        old = c.get('replaces')
        if old:
            back = (f'launchctl enable system/{q(old)}; launchctl bootstrap system '
                    f'{q(f"/Library/LaunchDaemons/{old}.plist")} 2>/dev/null || true')
            script += [gone('system', label),
                       f'launchctl bootout system/{q(old)} 2>/dev/null || true', gone('system', old),
                       f'launchctl disable system/{q(old)}',
                       f'if ! launchctl bootstrap system {q(plist)}; then {back}; exit 1; fi',
                       'sleep 2',
                       f'if ! launchctl print system/{q(label)} | grep -q "state = running"; then '
                       f'launchctl bootout system/{q(label)} 2>/dev/null || true; {back}; exit 1; fi']
        else:
            script += [f'launchctl bootstrap system {q(plist)}']
    if agent:
        script.append(agent_start)
    return script


def gone(domain, label):
    """Wait, at most 5 s, until launchd no longer has the job: `launchctl bootstrap` straight after `bootout` fails
    with an I/O error while the old job is still exiting. Gives up quietly (bootstrap then reports the failure)."""
    return (f'for _w in 1 2 3 4 5 6 7 8 9 10; do launchctl print {domain}/{label} >/dev/null 2>&1 || break; '
            'sleep 0.5; done')


def retire_sync_agent(prefix=''):
    """Root shell lines that boot out and delete the old filing LaunchAgent org.bigsurf.field-sync (#876), which
    filed the outbox on a schedule until the owner chose to ask an agent for `field file RUN` instead. Also run by
    every install (files_script) so a Surface that still has it is cleaned."""
    return ['AGENT_CONSOLE=$(stat -f %u /dev/console 2>/dev/null || echo 0)',
            'if [ "$AGENT_CONSOLE" != 0 ]; then launchctl bootout "gui/$AGENT_CONSOLE/org.bigsurf.field-sync" '
            '2>/dev/null || true; fi',
            f'rm -f {prefix}/Library/LaunchAgents/org.bigsurf.field-sync.plist']


def console_agent(label, plist, var):
    """(stop lines, start line) for a LaunchAgent of the console user: the uid is read from /dev/console when the
    script runs, 0 (nobody logged in) leaves the agent to launchd at the next login."""
    stop = [f'{var}=$(stat -f %u /dev/console 2>/dev/null || echo 0)',
            f'if [ "${var}" != 0 ]; then launchctl bootout "gui/${var}/{label}" 2>/dev/null || true; '
            + gone(f'"gui/${var}"', label) + '; fi']
    start = f'if [ "${var}" != 0 ]; then launchctl bootstrap "gui/${var}" {q(plist)} || true; fi'
    return stop, start


def bluetooth_grant(var, bundle, csreq):
    """One shell line (root) that gives the app `bundle` macOS's Bluetooth permission for the console user whose uid
    is in the shell variable `var`, so the quick panel's Bluetooth switch (#1049) works without macOS asking the
    owner. It writes an allowed kTCCServiceBluetoothAlways row for the bundle id (client_type 0) into that user's
    TCC database, with the compiled code requirement `csreq` (hex), then restarts that user's tccd so it answers
    from the row. The Surface runs with csr-active-config 0x27f (build-efi.py), under which root may write the
    database. The access table has the columns named here and the key (service, client, client_type,
    indirect_object_identifier), read from the system database on macOS 26.7.1
    (tools/tests/fixtures/surface/sqlite-tcc-access-schema-v4.txt), so a repeated install replaces the one row.
    Known limit: with nobody logged in (uid 0: the login window, the first boot of a fresh installation) nothing
    is written, and the app has no Bluetooth switch until an install made while the owner is logged in.
    A write that does not happen (no database, a locked or protected file) is said and does not stop the install:
    the app then has no Bluetooth reading and the panel no Bluetooth switch."""
    row = ("INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, "
           f"flags, last_modified) VALUES ('kTCCServiceBluetoothAlways', '{bundle}', 0, 2, 3, 1, X'{csreq}', 0, "
           "CAST(strftime('%s','now') AS INTEGER))")
    user, db = f'{var}_USER', f'{var}_TCC'
    # sqlite3's own wait for a lock is 0: tccd holding the database for a moment must not lose the write.
    return (f'if [ "${var}" != 0 ]; then {user}=$(id -un "${var}") && '
            f'{db}=$(dscl . -read "/Users/${user}" NFSHomeDirectory) && '
            f'{db}="${{{db}#NFSHomeDirectory: }}/Library/Application Support/com.apple.TCC/TCC.db" && '
            f'[ -f "${db}" ] && /usr/bin/sqlite3 -cmd \'.timeout 3000\' "${db}" "{row}" && '
            f'(/usr/bin/killall -u "${user}" tccd 2>/dev/null || true) '
            f"|| echo '{bundle}: Bluetooth permission not written'; fi")


SYSTEM_TCC = '/Library/Application Support/com.apple.TCC/TCC.db'
REPLAYD_APPROVALS = 'Library/Group Containers/group.com.apple.replayd/ScreenCaptureApprovals.plist'


def screen_capture_grant(var, bundle, csreq):
    """One shell line (root) that gives the app `bundle` macOS's Screen Recording permission, so its controller
    screenshot (#1071, ScreenCaptureKit) works without macOS asking the owner. Screen Recording lives in the system
    TCC database, not the user's: an allowed kTCCServiceScreenCapture row (client_type 0, the code requirement
    `csreq`) is written there as bluetooth_grant writes its row, and tccd restarted. macOS 15 and later also
    re-confirm screen capture by apps that do not use the system picker; replayd keeps that state per user in
    ScreenCaptureApprovals.plist under the bundle id (read on the Surface, macOS 26.7.1: entries hold
    kScreenCaptureApprovalLastAlerted, kScreenCapturePrivacyHintDate and kScreenCapturePrivacyHintPolicy, 30 days).
    The entry is written as last alerted now with the next hint in 2100, owned by the console user. Known limit:
    with nobody logged in (uid 0) only the database row is written. A write that does not happen is said and does
    not stop the install: the controller screenshot then fails and logs why."""
    row = ("INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, "
           f"flags, last_modified) VALUES ('kTCCServiceScreenCapture', '{bundle}', 0, 2, 3, 1, X'{csreq}', 0, "
           "CAST(strftime('%s','now') AS INTEGER))")
    user, plist, now = f'{var}_SC_USER', f'{var}_SC_PLIST', f'{var}_SC_NOW'
    entry = f':{bundle}'
    # PlistBuddy reads a date only in the form `date -u` prints below; `Delete` fails harmlessly on a new entry.
    alerted = 'Add ' + entry + ':kScreenCaptureApprovalLastAlerted date \\"$' + now + '\\"'
    hint = 'Add ' + entry + ':kScreenCapturePrivacyHintDate date "Fri Jan 01 00:00:00 GMT 2100"'
    policy = 'Add ' + entry + ':kScreenCapturePrivacyHintPolicy integer 2592000'
    buddy = (f'(/usr/libexec/PlistBuddy -c {q("Delete " + entry)} "${plist}" >/dev/null 2>&1 || true) && '
             f"{now}=$(date -u '+%a %b %d %H:%M:%S GMT %Y') && "
             f'/usr/libexec/PlistBuddy -c {q("Add " + entry + " dict")} -c "{alerted}" -c {q(hint)} -c {q(policy)} '
             f'"${plist}" >/dev/null && chown "${user}" "${plist}"')
    return (f'(/usr/bin/sqlite3 -cmd \'.timeout 3000\' {q(SYSTEM_TCC)} "{row}" && '
            f"(/usr/bin/killall tccd 2>/dev/null || true) || echo '{bundle}: Screen Recording permission not written') && "
            f'if [ "${var}" != 0 ]; then {user}=$(id -un "${var}") && '
            f'{plist}=$(dscl . -read "/Users/${user}" NFSHomeDirectory) && '
            f'{plist}="${{{plist}#NFSHomeDirectory: }}/{REPLAYD_APPROVALS}" && '
            f'[ -d "$(dirname "${plist}")" ] && {buddy} '
            f"|| echo '{bundle}: screen capture approval not written'; fi")


def ace_register(var, app):
    """One shell line (root) that registers /Applications/BigSurf Ace.app with LaunchServices and adds its embedded
    WidgetKit extension to pluginkit for the console user (#1053). Runs through launchctl asuser + sudo -u so both
    the Mach bootstrap namespace (lsd, pkd, chronod) and POSIX euid belong to that user."""
    user = f'{var}_REG_USER'
    appex = f'{app}/{ACE_WIDGETS_REL}'
    asuser = f'launchctl asuser "${var}" /usr/bin/sudo -u "${user}"'
    return (f'if [ "${var}" != 0 ]; then {user}=$(id -un "${var}") && '
            f'({asuser} {q(LSREGISTER)} -u {q(ACE_LEGACY_APP)} >/dev/null 2>&1 || true) && '
            f'{asuser} {q(LSREGISTER)} -f {q(app)} && '
            f'([ ! -d {q(appex)} ] || {asuser} /usr/bin/pluginkit -a {q(appex)}) '
            f"|| echo '{ACE_BUNDLE}: widget registration did not complete'; fi")


def ace_script(c, src):
    """Shell lines (root) that place an Ace component at /Applications/BigSurf Ace.app; src(i) is the shell word
    naming files[i]'s staged copy. Old jobs are stopped first, any stale /Library/Application Support/BigSurf/Apps
    bundle is removed so LaunchServices sees one canonical bundle (#1053), the app is replaced whole (a leftover file
    would break its seal), both signatures are verified in place, the app is given its Bluetooth and Screen
    Recording permissions (bluetooth_grant, screen_capture_grant) and registered with lsregister + pluginkit, then the daemon is bootstrapped and the agent
    loaded for the console user, if any."""
    dirs = lambda inside: sorted({f['dest'].rsplit('/', 1)[0] for f in c['files']
                                  if f['dest'].startswith(c['app'] + '/') == inside})
    plist = {kind: next(f['dest'] for f in c['files'] if f['dest'].endswith(f'/{c[kind]}.plist'))
             for kind in ('daemon', 'agent')}
    lines = [f'install -d -o root -g wheel -m 755 {q(d)}' for d in dirs(False) + [ACE_LOGS]]
    stop, start = console_agent(c['agent'], plist['agent'], 'ACE_CONSOLE')
    lines += [f'launchctl bootout system/{c["daemon"]} 2>/dev/null || true', gone('system', c['daemon'])]
    lines += stop + [f'rm -rf {q(ACE_LEGACY_APP)}', f'rm -rf {q(c["app"])}']
    lines += [f'install -d -o root -g wheel -m 755 {q(d)}' for d in dirs(True)]
    lines += [f'install -o root -g wheel -m {f["mode"]} {src(i)} {q(f["dest"])}' for i, f in enumerate(c['files'])]
    lines += [f'codesign --verify --strict --deep {q(c["app"])}', f'codesign --verify --strict {q(c["aced"])}',
              bluetooth_grant('ACE_CONSOLE', ACE_BUNDLE, ACE_CSREQ),
              screen_capture_grant('ACE_CONSOLE', ACE_BUNDLE, ACE_CSREQ), ace_register('ACE_CONSOLE', c['app']),
              f'launchctl bootstrap system {q(plist["daemon"])}', start]
    return lines


def agent_component(binary, plist, root=ROOT, after=('ace',), cid='touch-keyboard'):
    """The manifest entry for a user agent: its binary (a path relative to root, built and signed by the lane's
    build tool) and its LaunchAgent plist, whose label names the job and whose ProgramArguments name the installed
    binary (the plist is the one place that path is written)."""
    import plistlib
    info = plistlib.loads((root / plist).read_bytes())
    dest_bin = info['ProgramArguments'][0]
    label = info['Label']
    files = [{'src': str(binary), 'dest': dest_bin, 'sha256': sha256_file(root / binary), 'mode': '755'},
             {'src': str(plist), 'dest': f'/Library/LaunchAgents/{label}.plist', 'sha256': sha256_file(root / plist),
              'mode': '644'}]
    for f in files:
        if '/Users/' in f['dest']:
            raise ProvisionError(f'{f["dest"]} names a user directory')
    return {'id': cid, 'kind': 'agent', 'after': list(after), 'build': str(Path(binary).parent),
            'agent': label, 'binary': dest_bin, 'files': files}


def agent_script(c, src):
    """Shell lines (root) that place a user agent: stop the old job and wait for it to go, install the files, verify
    the binary's signature in place, then load the job into the console user's GUI domain if someone is logged in."""
    plist = next(f['dest'] for f in c['files'] if f['dest'].endswith(f'/{c["agent"]}.plist'))
    stop, start = console_agent(c['agent'], plist, 'BS_CONSOLE')
    lines = [f'install -d -o root -g wheel -m 755 {q(d)}' for d in sorted({f['dest'].rsplit('/', 1)[0] for f in c['files']})]
    lines += stop
    lines += [f'install -o root -g wheel -m {f["mode"]} {src(i)} {q(f["dest"])}' for i, f in enumerate(c['files'])]
    return lines + [f'codesign --verify --strict {q(c["binary"])}', start]


def sched_component(build, root=ROOT, after=('probe',), saver_battery_percent=0, rules_dir=SCHED_RULES_DIR):
    """The manifest entry for a tools/build-sched.py output directory (relative to root): bigsurf-schedd, the
    bigsurf-sched CLI and the rules file in SCHED_DIR, and the build's LaunchDaemon plist. The rules file is the
    build's rules.default.json with thresholds.saver_battery_percent set to saver_battery_percent, written to
    rules_dir/<build name>-rules.json (the daemon's auto mode is saver at or below that battery percentage; 0 leaves
    battery at balanced, Rules.hpp autoMode). The plist must start the installed daemon with its built-in paths
    (rules SCHED_DIR/rules.json, socket SCHED_SOCKET) as root, at load and kept alive."""
    build = Path(build)
    src = root / build
    with (src / 'org.bigsurf.schedd.plist').open('rb') as stream:
        plist = plistlib.load(stream)
    daemon = f'{SCHED_DIR}/bigsurf-schedd'
    want = {'Label': SCHED_LABEL, 'ProgramArguments': [daemon], 'RunAtLoad': True, 'KeepAlive': True}
    wrong = [k for k, v in want.items() if plist.get(k) != v]
    if plist.get('UserName', 'root') != 'root' or plist.get('GroupName', 'wheel') != 'wheel':
        wrong.append('UserName/GroupName')
    if wrong:
        raise ProvisionError(f'{build}/org.bigsurf.schedd.plist: {", ".join(wrong)} not as the installed layout needs')
    if not isinstance(saver_battery_percent, int) or not 0 <= saver_battery_percent <= 100:
        raise ProvisionError('saver_battery_percent must be 0..100 (Rules.hpp parseRules)')
    rules = json.loads((src / 'rules.default.json').read_text())
    if not isinstance(rules.get('thresholds'), dict) or 'saver_battery_percent' not in rules['thresholds']:
        raise ProvisionError(f'{build}/rules.default.json has no thresholds.saver_battery_percent')
    rules['thresholds']['saver_battery_percent'] = saver_battery_percent
    out = root / rules_dir / f'{build.name}-rules.json'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(rules, indent=2) + '\n')
    rules_src = str(Path(rules_dir) / out.name)
    files = [(f'{build}/bigsurf-schedd', daemon, '755'), (f'{build}/bigsurf-sched', f'{SCHED_DIR}/bigsurf-sched', '755'),
             (rules_src, f'{SCHED_DIR}/rules.json', '644'), (f'{build}/org.bigsurf.schedd.plist', SCHED_PLIST, '644')]
    return {'id': 'sched', 'kind': 'sched', 'after': list(after), 'build': str(build),
            'build_id': (src / 'build-id.txt').read_text().strip(), 'daemon': SCHED_LABEL,
            'cli': f'{SCHED_DIR}/bigsurf-sched', 'socket': SCHED_SOCKET, 'saver_battery_percent': saver_battery_percent,
            'files': [{'src': s, 'dest': d, 'mode': m, 'sha256': sha256_file(root / s)} for s, d, m in files]}


def check_opencore(c):
    """#676: an opencore component names the root helper and the fixed OpenCore.efi builds (sha256 -> name) that
    may be booted (tools/surface.py OPENCORE_BUILDS less the stock builds of OPENCORE_FIXES)."""
    builds = c.get('builds')
    if not isinstance(c.get('helper'), str) or not c['helper'].endswith('/bigsurf-esp'):
        raise ProvisionError(f'{c.get("id")}.helper must be the path of the bigsurf-esp root helper')
    if not isinstance(builds, dict) or not builds or not all(re.fullmatch(r'[0-9a-f]{64}', h) for h in builds):
        raise ProvisionError(f'{c.get("id")}.builds must map OpenCore.efi sha256 values to names')


def check_sched(c):
    """A sched entry installs only the layout bigsurf-schedd and Ace expect (PerformanceModes.swift schedulerPath)."""
    dests = {f['dest'] for f in c.get('files', [])}
    need = {f'{SCHED_DIR}/bigsurf-schedd', f'{SCHED_DIR}/bigsurf-sched', f'{SCHED_DIR}/rules.json', SCHED_PLIST}
    if (c.get('daemon'), c.get('cli'), c.get('socket')) != (SCHED_LABEL, f'{SCHED_DIR}/bigsurf-sched', SCHED_SOCKET) \
            or dests != need:
        raise ProvisionError(f'{c.get("id")}: a sched entry installs exactly {", ".join(sorted(need))} '
                             f'(label {SCHED_LABEL}, socket {SCHED_SOCKET})')


def sched_script(c, src, *, next_boot=False):
    """Place the scheduler files as root. A live update restarts the job and waits up to 5 s for its socket.
    For a kext upgrade, macOS install replaces each destination by rename and launchd starts it at next boot."""
    lines = [f'install -d -o root -g wheel -m 755 {q(SCHED_DIR)}']
    if not next_boot:
        lines += [f'launchctl bootout system/{c["daemon"]} 2>/dev/null || true', gone('system', c['daemon']),
                  f'rm -f {q(c["socket"])}']
    lines += [f'install -o root -g wheel -m {f["mode"]} {src(i)} {q(f["dest"])}' for i, f in enumerate(c['files'])]
    if next_boot:
        return lines
    return lines + [f'launchctl bootstrap system {q(SCHED_PLIST)}',
                    f'for _w in 1 2 3 4 5 6 7 8 9 10; do test -S {q(c["socket"])} && break; sleep 0.5; done']


def sched_running_command(c):
    """The read-back (root) of a running daemon: launchd runs the job, the socket exists and `bigsurf-sched status`
    answers (the daemon's status, then the kext's; exit 1 when either fails)."""
    return (f"launchctl print system/{c['daemon']} 2>/dev/null | grep -q 'state = running' && "
            f"test -S {q(c['socket'])} && {q(c['cli'])} status 2>&1")


def sched_status_detail(text):
    """The lines of a `bigsurf-sched status` reply a read-back reports: rules file, mode, power engine write and
    whether the kext acts (acting=yes only in enforce)."""
    keep = [l for l in text.splitlines() if l.startswith(('rules: ', 'mode: ', 'power engine: '))]
    acting = re.search(r'\bacting=(\S+)', text)
    return '; '.join(keep + ([f'kext acting={acting.group(1)}'] if acting else []))


# BigSurfSched's boot guard (#894; kexts/BigSurfSched/Guard.hpp, Control.hpp planInstall). The kext routes H1 only
# with a well-formed record in this NVRAM variable; it keeps the record current itself once it has one (routed:N
# before the route, clean:N at a clean shutdown, clean:N+1 after an unclean routed boot, held from N = 2). A missing
# record never routes and no boot writes one, so an install arms it: the sched-guard step writes clean:0 when, and
# only when, the variable does not exist. A record that exists is the guard's own state and stays as it is: a held
# or tripped guard (a routed boot that did not end cleanly) is the owner's `sudo bigsurf-sched guard reset` after a
# clean boot, and a malformed one is not the kext's and is the owner's to look at.
SCHED_GUARD_VAR = 'bigsurf-sched-guard'
SCHED_GUARD_SYSCTL = 'kern.bigsurf_sched.guard'


def sched_guard_record(rc, out):
    """The record from `nvram bigsurf-sched-guard` (exit code rc, output out): None when the variable does not
    exist, (routed, streak) when it parses as Guard.hpp parseGuard reads it, 'malformed' otherwise."""
    if rc:
        return None
    value = out.strip().split('\t', 1)[-1] if out.strip().startswith(SCHED_GUARD_VAR) else out.strip()
    while value.endswith('%00'):   # nvram prints a stored NUL as %00; parseGuard accepts a NUL-terminated copy
        value = value[:-3]
    m = re.fullmatch(r'(routed|clean):(\d{1,3})', value)
    if not m or int(m.group(2)) > 255:
        return 'malformed'
    return m.group(1) == 'routed', int(m.group(2))


def sched_guard_reading(text):
    """(ok, words) for the kext's kern.bigsurf_sched.guard text (None: the sysctl does not exist): ok is False when
    the scheduler is off this boot because of its guard, words say why in plain terms and what clears it."""
    text = (text or '').strip()
    if not text:
        return False, 'BigSurfSched is not loaded (no kern.bigsurf_sched.guard)'
    if text.startswith('guard=absent'):
        return False, ('scheduler off: its boot guard has no record (never armed, or NVRAM was reset); '
                       'python3 -I tools/bigsurf.py install sched arms it, then one reboot')
    if text.startswith('guard=held'):
        return False, ('scheduler off: its boot guard is held after two routed boots that did not end cleanly; '
                       'after a clean boot the owner runs sudo bigsurf-sched guard reset, then one reboot')
    if text.startswith('guard=stock-this-boot'):
        return False, ('scheduler off this boot: its boot guard caught a routed boot that did not end cleanly; '
                       'the next boot routes again')
    if text.startswith('guard=pending'):
        return False, 'scheduler not decided yet: the guard record is still being read (read again in 15 s)'
    if text.startswith('guard=untouched'):
        m = re.match(r'guard=untouched \((.*)\) record=', text)
        return True, f'scheduler off for another reason ({m.group(1) if m else text}); the guard is not involved'
    if text.startswith('guard=may-arm'):
        return True, 'boot guard armed: this boot routes'
    return False, f'unknown guard reading: {text[:120]}'


def sched_guard_arm_script(cli):
    """Root shell line that writes clean:0, only while the variable does not exist (exit 4 otherwise, nothing
    written). With the kext loaded it goes through `bigsurf-sched guard reset` (the kext's force-synced write),
    without it through nvram(8); the next boot reads it either way."""
    var = q(SCHED_GUARD_VAR)
    return (f'if nvram {var} >/dev/null 2>&1; then echo "{SCHED_GUARD_VAR} has a record: left alone"; exit 4; fi; '
            f'if sysctl -n {SCHED_GUARD_SYSCTL} >/dev/null 2>&1; then {q(cli)} guard reset; '
            f'else nvram {SCHED_GUARD_VAR}=clean:0; fi')


def tool_component(binary, cid, after=('probe',), root=ROOT, apps_dir=TOOL_APPS):
    """The manifest entry for an on-demand tool (no launchd job; an operator runs it), built and signed by the lane's
    build tool (a path relative to the repository). A bare executable goes to TOOL_BIN under its own name; an
    application bundle (NAME.app, a directory) goes to TOOL_APPS/NAME.app with every file of the bundle pinned, and
    replaces a bare executable of the same name in TOOL_BIN. The touch-shell build's BigSurfTouchReceiver.app (an
    AppKit window the operator opens in the console user's session; a bundle so LaunchServices reports its bundle
    identifier, #78) and bigsurf-contact-probe (`--read`, one HID feature read) are such tools
    (drivers/LPSS/HID/Session/TouchReceiverREADME.md, drivers/LPSS/HID/ContactProtocol.md).
    apps_dir (one of APPS_DIRS) places a bundle elsewhere; the entry records it with the bundle identifier, which the
    install checks against any bundle already at that path before it removes it. A build.json beside the bundle
    (tools/build-chrome-gpu-launcher.py) supplies the CDHash the read-back compares; its identifier and executable
    hash must be the bundle's."""
    src = root / binary
    entry = {'id': cid, 'kind': 'tool', 'after': list(after), 'build': str(Path(binary).parent)}
    if not src.is_dir():
        dest = f'{TOOL_BIN}/{Path(binary).name}'
        return {**entry, 'binary': dest,
                'files': [{'src': str(binary), 'dest': dest, 'sha256': sha256_file(src), 'mode': '755'}]}
    import plistlib
    if src.suffix != '.app':
        raise ProvisionError(f'{binary} is a directory but not an application bundle')
    if apps_dir not in APPS_DIRS:
        raise ProvisionError(f'apps_dir {apps_dir} is not one of {", ".join(APPS_DIRS)}')
    info = plistlib.loads((src / 'Contents/Info.plist').read_bytes())
    exe, bundle_id = info['CFBundleExecutable'], info.get('CFBundleIdentifier')
    if not bundle_id:
        raise ProvisionError(f'{binary} has no CFBundleIdentifier')
    app = f'{apps_dir}/{src.name}'
    files = []
    for p, rel in tree_entries(src, src.name)[1:]:
        if p.is_file():
            files.append({'src': str(Path(binary) / Path(rel).relative_to(src.name)), 'dest': f'{apps_dir}/{rel}',
                          'sha256': sha256_file(p), 'mode': '755' if p.stat().st_mode & 0o111 else '644'})
    exe_dest = f'{app}/Contents/MacOS/{exe}'
    if exe_dest not in {f['dest'] for f in files}:
        raise ProvisionError(f'{binary} has no Contents/MacOS/{exe}')
    out = {**entry, 'binary': exe_dest, 'app': app, 'src_app': str(binary), 'bundle_id': bundle_id}
    if apps_dir != TOOL_APPS:
        out['apps_dir'] = apps_dir
    else:
        out['replaces'] = [f'{TOOL_BIN}/{exe}']
    meta_path = src.parent / 'build.json'
    if meta_path.is_file():
        meta = json.loads(meta_path.read_text())
        exe_sha = next(f['sha256'] for f in files if f['dest'] == exe_dest)
        if meta.get('identifier', bundle_id) != bundle_id:
            raise ProvisionError(f'{meta_path}: identifier {meta["identifier"]}, the bundle says {bundle_id}')
        if meta.get('executable_sha256', exe_sha) != exe_sha:
            raise ProvisionError(f'{meta_path}: executable_sha256 is not the bundle executable\'s ({exe_sha[:16]})')
        if meta.get('cdhash'):
            out['cdhash'] = meta['cdhash']
    return {**out, 'files': files}


def check_tool(c):
    """Load-time guard of a tool entry with an application bundle: the bundle goes only to an allowed directory, is
    named by its own path there, every file lies inside it, and the entry names the bundle identifier the install
    checks before it removes anything at that path."""
    if 'app' not in c:
        return
    apps_dir = c.get('apps_dir', TOOL_APPS)
    if apps_dir not in APPS_DIRS:
        raise ProvisionError(f'{c["id"]}.apps_dir {apps_dir} is not one of {", ".join(APPS_DIRS)}')
    name = Path(c.get('src_app', '')).name
    if not name.endswith('.app') or c['app'] != f'{apps_dir}/{name}':
        raise ProvisionError(f'{c["id"]}.app {c["app"]} is not {apps_dir}/<the built bundle name>')
    if not c.get('bundle_id'):
        raise ProvisionError(f'{c["id"]} places {c["app"]} but names no bundle_id')
    outside = [f['dest'] for f in c['files'] if not f['dest'].startswith(c['app'] + '/')]
    if outside or not c['binary'].startswith(c['app'] + '/'):
        raise ProvisionError(f'{c["id"]} installs outside {c["app"]}: {(outside or [c["binary"]])[0]}')
    if apps_dir != TOOL_APPS and c.get('replaces'):
        raise ProvisionError(f'{c["id"]} removes {c["replaces"][0]}; replaces is only for bundles in {TOOL_APPS}')


def bundle_guard(c):
    """Shell line (root, under set -e) that stops the install when a bundle already at c['app'] has another bundle
    identifier (or none that can be read): the remove-then-install below must never delete an app provision did not
    place, such as the owner's Google Chrome.app."""
    app, info = q(c['app']), q(c['app'] + '/Contents/Info.plist')
    return (f'if [ -e {app} ] || [ -L {app} ]; then _bid=$(plutil -extract CFBundleIdentifier raw -o - {info} '
            f'2>/dev/null || true); if [ "$_bid" != {q(c["bundle_id"])} ]; then echo "refusing to replace "{app}": '
            f'bundle identifier ${{_bid:-unreadable}}, not "{q(c["bundle_id"])} >&2; exit 3; fi; fi')


def tool_script(c, src):
    """Shell lines (root) that place an on-demand tool and verify its signature in place. An application bundle is
    replaced whole (a leftover file would break its seal) and verified deep; a bundle already at that path is removed
    only when its identifier is the entry's (bundle_guard). The default apps directory is created; /Applications is
    left as it is."""
    if 'app' not in c:
        lines = [f'install -d -o root -g wheel -m 755 {q(d)}' for d in sorted({f['dest'].rsplit('/', 1)[0] for f in c['files']})]
        lines += [f'install -o root -g wheel -m {f["mode"]} {src(i)} {q(f["dest"])}' for i, f in enumerate(c['files'])]
        return lines + [f'codesign --verify --strict {q(c["binary"])}']
    check_tool(c)
    dirs = sorted({f['dest'].rsplit('/', 1)[0] for f in c['files']})
    parent = c['app'].rsplit('/', 1)[0]
    lines = [f'install -d -o root -g wheel -m 755 {q(parent)}'] if parent == TOOL_APPS else [f'test -d {q(parent)}']
    lines += [bundle_guard(c), f'rm -rf {q(c["app"])}']
    lines += [f'rm -f {q(path)}' for path in c.get('replaces', [])]
    lines += [f'install -d -o root -g wheel -m 755 {q(d)}' for d in dirs]
    lines += [f'install -o root -g wheel -m {f["mode"]} {src(i)} {q(f["dest"])}' for i, f in enumerate(c['files'])]
    return lines + [f'codesign --verify --strict --deep {q(c["app"])}']


def macho_uuid(data):
    """LC_UUID of a 64-bit Mach-O, or of the x86_64 slice of a fat one (tools/surface.py macho_uuid)."""
    import struct
    import uuid
    if data[:4] == b'\xca\xfe\xba\xbe':
        for i in range(struct.unpack('>I', data[4:8])[0]):
            cputype, _, offset, size, _ = struct.unpack('>5I', data[8 + 20 * i:28 + 20 * i])
            if cputype == 0x01000007:
                return macho_uuid(data[offset:offset + size])
        return None
    if data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    at = 32
    for _ in range(struct.unpack('<I', data[16:20])[0]):
        cmd, size = struct.unpack('<II', data[at:at + 8])
        if cmd == 0x1b:
            return str(uuid.UUID(bytes=data[at + 8:at + 24])).upper()
        at += size
    return None


EXPECT_UUID = re.compile(r'^(\S+) UUID ([0-9A-Fa-f]{8})\b')


ESP_KEXTS = 'EFI/OC/Kexts'


class KextSource:
    """The bundles an ESP kit's config.plist names, by BundlePath: from the kit's Kexts (the kexts the kit adds),
    else from an ESP pull (tools/surface.py pulls the ESP as a tar; a directory holding EFI/OC/Kexts, or a Kexts
    directory itself, works too), which holds the kexts earlier kits put on the ESP. A bundle is read whole from one
    place; one in neither is refused."""

    def __init__(self, kit, tree=None):
        self.kit, self.tree, self.dirs, self.members, self.tar = kit, tree, [kit / 'Kexts'], None, None
        if tree is None:
            return
        if tree.is_dir():
            self.dirs.append(next((d for d in (tree / ESP_KEXTS, tree / 'OC/Kexts') if d.is_dir()), tree))
        elif tree.is_file():
            self.tar = tarfile.open(tree)
            self.members = {}
            for m in self.tar.getmembers():
                name = m.name[2:] if m.name.startswith('./') else m.name
                if name.startswith(ESP_KEXTS + '/') and m.isfile():
                    self.members[name[len(ESP_KEXTS) + 1:]] = m
        else:
            raise ProvisionError(f'{tree} (ESP pull) is missing')

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        if self.tar:
            self.tar.close()

    def bundle(self, name):
        """A reader rel -> bytes for the bundle BundlePath name."""
        for d in self.dirs:
            if (d / name).is_dir():
                return lambda rel, b=d / name: (b / rel).read_bytes()
        if self.members is not None and any(k.startswith(name + '/') for k in self.members):
            def read(rel):
                m = self.members.get(f'{name}/{rel}')
                if m is None:
                    raise ProvisionError(f'{self.tree}: {ESP_KEXTS}/{name} has no {rel}')
                return self.tar.extractfile(m).read()
            return read
        raise ProvisionError(f'{name} is in neither {self.kit}/Kexts nor '
                             + (f'the ESP pull {self.tree}' if self.tree else 'an ESP pull (none given: --esp-tree)'))


def esp_uuids(kit, root=ROOT, tree=None):
    """Bundle id -> LC_UUID of every kext the ESP kit's config.plist injects (Kernel.Add, Enabled, with an
    executable), read from the kit's Kexts and then from the ESP pull tree (KextSource; a kit's Kexts holds only the
    kexts it adds). The kit.json `expect` lines ("<executable or bundle id> UUID <8 hex>", what the kit's boot
    is checked against) must each name one of them with that UUID prefix, so the map is the kit that was verified. Provision
    installs no ESP kit (tools/surface.py install does); final only reads these back."""
    import plistlib
    kit = root / kit
    meta = json.loads((kit / 'kit.json').read_text())
    config = plistlib.loads((kit / 'config.plist').read_bytes())
    out, by_exe = {}, {}
    with KextSource(kit, root / tree if tree else None) as source:
        for add in config['Kernel']['Add']:
            if not add.get('Enabled') or not add.get('ExecutablePath'):
                continue
            read = source.bundle(add['BundlePath'])
            bid = plistlib.loads(read(add.get('PlistPath', 'Contents/Info.plist')))['CFBundleIdentifier']
            uid = macho_uuid(read(add['ExecutablePath']))
            if not uid:
                raise ProvisionError(f'{add["BundlePath"]}: no LC_UUID in {add["ExecutablePath"]}')
            if bid in out:
                raise ProvisionError(f'{kit}: {bid} is injected twice')
            out[bid] = uid
            by_exe[Path(add['ExecutablePath']).name] = by_exe[bid] = (bid, uid)   # expect names either
    for line in meta.get('expect', []):
        m = EXPECT_UUID.match(line)
        if not m:
            continue
        name, prefix = m.group(1), m.group(2).upper()
        if name not in by_exe or not by_exe[name][1].startswith(prefix):
            got = by_exe.get(name, (None, 'absent'))[1]
            raise ProvisionError(f'{kit}/kit.json expects {name} UUID {prefix}; the kit injects {got}')
    return dict(sorted(out.items()))


# ---------------------------------------------------------------------------
# /opt trees (Hecate host #122 from tools/kit-hecate-x86.sh, the VA stack from tools/build-va.py)

OPT_PREFIX = re.compile(r'^/opt/bigsurf-[a-z0-9][a-z0-9-]*$')
HECATE_LABEL = 'org.bigsurf.hecate'                                  # tools/hecate-kit/org.bigsurf.hecate.plist


def safe_rel(path):
    parts = Path(path).parts
    return bool(parts) and not Path(path).is_absolute() and '..' not in parts


def tar_tree(data):
    """{relative path: ('d', None) | ('f', bytes) | ('l', target)} of a tar archive (bytes), refused when a member
    would land outside the extraction directory: an absolute or .. name, a link that leaves the tree, a device."""
    out = {}
    with tarfile.open(fileobj=io.BytesIO(data)) as t:
        for m in t.getmembers():
            name = m.name[2:] if m.name.startswith('./') else m.name
            name = name.rstrip('/')
            if name in ('', '.'):
                continue
            if not safe_rel(name):
                raise ProvisionError(f'tar member {m.name} lands outside the tree')
            if m.isdir():
                out[name] = ('d', None)
            elif m.isfile():
                out[name] = ('f', t.extractfile(m).read())
            elif m.issym():
                import posixpath
                target = posixpath.normpath(posixpath.join(posixpath.dirname(name), m.linkname))
                if posixpath.isabs(m.linkname) or target == '..' or target.startswith('../'):
                    raise ProvisionError(f'tar member {m.name} links outside the tree ({m.linkname})')
                out[name] = ('l', m.linkname)
            else:
                raise ProvisionError(f'tar member {m.name} is neither file, directory nor symlink')
    return out


def tree_file(tree, rel, depth=0):
    """Bytes of rel in a tar_tree, following symlinks inside the tree."""
    kind, value = tree.get(rel, (None, None))
    if kind == 'l' and depth < 8:
        import posixpath
        return tree_file(tree, posixpath.normpath(posixpath.join(posixpath.dirname(rel), value)), depth + 1)
    if kind != 'f':
        raise ProvisionError(f'{rel} is not a file of the tree')
    return value


def dir_tar(root_dir):
    """A deterministic tar (bytes) of a host directory: sorted, owner neutral, symlinks kept (they must stay inside)."""
    root_dir = Path(root_dir)
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w', format=tarfile.PAX_FORMAT) as t:
        for p in sorted(root_dir.rglob('*')):
            info = t.gettarinfo(str(p), arcname=p.relative_to(root_dir).as_posix())
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            info.mtime = 0
            if info.isfile():
                with open(p, 'rb') as f:
                    t.addfile(info, f)
            else:
                t.addfile(info)
    data = buf.getvalue()
    tar_tree(data)   # the same member checks as a kit's tarball
    return data


def opt_payload(c, root=ROOT):
    """The tar the target extracts: the kit's tarball as built, or a tar made here of a build's tree."""
    return (root / c['tarball']).read_bytes() if 'tarball' in c else dir_tar(root / c['tree'])


def opt_component(cid, prefix, binary, root=ROOT, tarball=None, tree=None, after=('probe',), agent_template=None,
                  config=None, shared_dir=None, build=None, enabled=False):
    """The manifest entry for an /opt tree: from a kit's tarball (pinned by its hash) or a build's root tree (pinned
    by tree_sha256), with the BUILD file it carries (if any) and its binary's hash; optionally a per-user LaunchAgent
    (template with @HOME@, installed to {home}/Library/LaunchAgents owned by the user), a config file created from
    the tree only when absent, and a shared directory owned by the user."""
    entry = {'id': cid, 'kind': 'opt', 'enabled': enabled, 'after': list(after), 'build': str(build or
             Path(tarball or tree).parent), 'prefix': prefix}
    if tarball:
        data = (root / tarball).read_bytes()
        entry.update(tarball=str(tarball), tarball_sha256=hashlib.sha256(data).hexdigest())
    else:
        data = dir_tar(root / tree)
        entry.update(tree=str(tree), tree_sha256=hashlib.sha256(data).hexdigest())
    files = tar_tree(data)
    if 'BUILD' in files:
        entry['build_file'] = tree_file(files, 'BUILD').decode().strip()
    entry.update(binary=binary, binary_sha256=hashlib.sha256(tree_file(files, binary)).hexdigest())
    if agent_template:
        import plistlib
        raw = (root / agent_template).read_bytes()
        label = plistlib.loads(raw)['Label']
        entry['agent'] = {'label': label, 'template': str(agent_template),
                          'template_sha256': hashlib.sha256(raw).hexdigest(),
                          'dest': f'{{home}}/Library/LaunchAgents/{label}.plist'}
    if config:
        if config[0] not in files:
            raise ProvisionError(f'the tree has no {config[0]}')
        entry['config'] = {'from': config[0], 'dest': config[1]}
    if shared_dir:
        entry['shared_dir'] = shared_dir
    check_opt(entry, root)
    return entry


def hecate_component(kit, root=ROOT, mode='software'):
    """The Hecate host (tools/kit-hecate-x86.sh kit directory) as tools/hecate-kit/install-root.sh places it."""
    kit = Path(kit)
    return opt_component('hecate', '/opt/bigsurf-hecate', 'bin/sunshine', root=root,
                         tarball=kit / 'opt-bigsurf-hecate.tar', after=('va',), build=kit.parent,
                         agent_template=kit / f'{HECATE_LABEL}.plist',
                         config=(f'etc/{mode}.conf', '{home}/.config/sunshine/bigsurf-hecate.conf'),
                         shared_dir='/Users/Shared/bigsurf-hecate')


def va_component(build, root=ROOT):
    """The VA stack (tools/build-va.py output): <build>/root/opt/bigsurf-va, read back by libva's hash, which must be
    the one build.json records."""
    build = Path(build)
    entry = opt_component('va', '/opt/bigsurf-va', 'lib/libva.2.dylib', root=root,
                          tree=build / 'root/opt/bigsurf-va', build=build)
    meta = json.loads((root / build / 'build.json').read_text())
    want = meta.get('files', {}).get('root/opt/bigsurf-va/lib/libva.2.dylib')
    if want and want != entry['binary_sha256']:
        raise ProvisionError(f'{build}/build.json records another libva.2.dylib ({want[:16]})')
    return entry


def check_opt(c, root=None):
    """Load-time guards of an opt entry: the prefix is a /opt/bigsurf-* directory (the install removes
    <prefix>.new and <prefix>.old), user paths lie in {home} or /Users/Shared, the agent runs a program of the tree."""
    cid = c['id']
    if not OPT_PREFIX.match(c.get('prefix', '')):
        raise ProvisionError(f'{cid}.prefix {c.get("prefix")!r} is not /opt/bigsurf-<name>')
    if ('tarball' in c) == ('tree' in c):
        raise ProvisionError(f'{cid} names neither or both of tarball and tree')
    if not safe_rel(c.get('binary', '')):
        raise ProvisionError(f'{cid}.binary {c.get("binary")!r} is not a path inside the tree')
    a = c.get('agent')
    if a:
        if a.get('dest') != f'{{home}}/Library/LaunchAgents/{a.get("label")}.plist':
            raise ProvisionError(f'{cid}.agent.dest must be {{home}}/Library/LaunchAgents/<label>.plist')
        if root is not None:
            import plistlib
            program = plistlib.loads((root / a['template']).read_bytes())['ProgramArguments'][0]
            if not program.startswith(c['prefix'] + '/'):
                raise ProvisionError(f'{cid}.agent runs {program}, not a program of {c["prefix"]}')
    cfg = c.get('config')
    if cfg and (not safe_rel(cfg.get('from', '')) or not cfg.get('dest', '').startswith('{home}/')
                or '..' in cfg['dest'].split('/')):
        raise ProvisionError(f'{cid}.config must copy a file of the tree to a path in {{home}}')
    shared = c.get('shared_dir')
    if shared and (not shared.startswith('/Users/Shared/') or '..' in shared.split('/') or shared.count('/') != 3):
        raise ProvisionError(f'{cid}.shared_dir {shared!r} is not /Users/Shared/<name>')


def filled_agent(c, home, root=ROOT):
    """The LaunchAgent plist with @HOME@ filled from the probe's home directory."""
    return (root / c['agent']['template']).read_bytes().replace(b'@HOME@', home.encode())


def opt_script(c, stage, user, uid, home):
    """Shell lines (root, set -e) that place an /opt tree: stop the user's job, extract to <prefix>.new owned by
    root:wheel, check its BUILD and binary there, then swap (the old tree is kept as <prefix>.old, as
    install-root.sh does); place the filled LaunchAgent and the shared directory owned by the user, create the
    config only when it is absent, and load the job when the user's GUI session exists."""
    p, new, old = c['prefix'], c['prefix'] + '.new', c['prefix'] + '.old'
    lines = []
    a = c.get('agent')
    if a:
        lines += [f'launchctl bootout gui/{uid}/{a["label"]} 2>/dev/null || true', gone(f'gui/{uid}', a['label'])]
    lines += [f'rm -rf {q(new)}', f'install -d -o root -g wheel -m 755 {q(new)}',
              f'tar -xof {q(stage + "/tree.tar")} -C {q(new)}', f'chown -R root:wheel {q(new)}']
    if 'build_file' in c:
        lines.append(f'test "$(cat {q(new + "/BUILD")})" = {q(c["build_file"])}')
    lines += [f'test "$(shasum -a 256 {q(new + "/" + c["binary"])} | cut -c1-64)" = {c["binary_sha256"]}',
              f'rm -rf {q(old)}', f'[ ! -e {q(p)} ] || mv {q(p)} {q(old)}', f'mv {q(new)} {q(p)}']
    mkdirs, cfg = [], c.get('config')
    for dest in ([a['dest']] if a else []) + ([cfg['dest']] if cfg else []):
        parts = dest[len(home) + 1:].split('/')[:-1]   # every directory between home and the file, outermost first
        mkdirs += [d for d in ('/'.join([home] + parts[:i]) for i in range(1, len(parts) + 1)) if d not in mkdirs]
    lines += [f'[ -d {q(d)} ] || install -d -o {q(user)} -m 755 {q(d)}' for d in mkdirs]
    if a:
        lines += [f'install -o {q(user)} -m 644 {q(stage + "/agent.plist")} {q(a["dest"])}', f'plutil -lint {q(a["dest"])}']
    if cfg:
        lines.append(f'[ -f {q(cfg["dest"])} ] || install -o {q(user)} -m 644 {q(p + "/" + cfg["from"])} {q(cfg["dest"])}')
    if c.get('shared_dir'):
        lines += [f'install -d -m 755 {q(c["shared_dir"])}', f'chown {q(user)} {q(c["shared_dir"])}']
    if a:
        lines.append(f'! launchctl print gui/{uid} >/dev/null 2>&1 || launchctl bootstrap gui/{uid} {q(a["dest"])}')
    return lines


def expand(value, ctx):
    """Fill {user}, {uid} and {home} from the target's probe."""
    if isinstance(value, dict):
        return {k: expand(v, ctx) for k, v in value.items()}
    if isinstance(value, list):
        return [expand(v, ctx) for v in value]
    if isinstance(value, str):
        def sub(m):
            if m.group(1) not in ctx:
                raise ProvisionError(f'{m.group(0)} used before the probe filled it')
            return str(ctx[m.group(1)])
        return PLACEHOLDER.sub(sub, value)
    return value


def component_sha(c):
    return hashlib.sha256(json.dumps(c, sort_keys=True).encode()).hexdigest()


def local_checks(c, root=ROOT):
    """Problems with the host-side sources a component installs (a kit that changed since the manifest pinned it)."""
    problems = []

    def pin(path, want):
        p = root / path
        if not p.is_file():
            problems.append(f'{path} is missing')
        elif sha256_file(p) != want:
            problems.append(f'{path} differs from the manifest ({sha256_file(p)[:16]}, want {want[:16]})')
    kind = c['kind']
    if kind in ('files', 'ace', 'agent', 'tool', 'sched'):
        for f in c['files']:
            pin(f['src'], f['sha256'])
    if kind == 'tool' and 'app' in c:   # a file added to the built bundle since the manifest pinned it
        bundle = root / c['src_app']
        extra = sorted({str(Path(c['src_app']) / p.relative_to(bundle)) for p in bundle.rglob('*') if p.is_file()}
                       - {f['src'] for f in c['files']})
        problems += [f'{path} is not in the manifest' for path in extra]
    elif kind == 'wifi':
        pin(f'{c["package"]}/install/bigsurf-wifi-install', c['installer_sha256'])
    elif kind == 'bluetooth':
        pin(c['binary'], c['sources']['bigsurf-btusb'])
        pin(c['connect_helper'], c['sources']['bigsurf-flex-connect'])
        for rel, want in c['sources'].items():
            if rel.startswith('install/'):
                pin(f'{c["installer_dir"]}/{rel[len("install/"):]}', want)
    elif kind == 'opt':
        if 'tarball' in c:
            pin(c['tarball'], c['tarball_sha256'])
        if not problems:
            try:
                data = opt_payload(c, root)
                tree = tar_tree(data)
                if 'tree' in c and hashlib.sha256(data).hexdigest() != c['tree_sha256']:
                    problems.append(f'{c["tree"]} differs from the manifest (tree_sha256)')
                elif hashlib.sha256(tree_file(tree, c['binary'])).hexdigest() != c['binary_sha256']:
                    problems.append(f'{c["binary"]} of the tree differs from binary_sha256')
                elif c.get('config') and c['config']['from'] not in tree:
                    problems.append(f'the tree has no {c["config"]["from"]}')
            except (ProvisionError, OSError, tarfile.TarError) as e:
                problems.append(str(e))
        if c.get('agent'):
            pin(c['agent']['template'], c['agent']['template_sha256'])
    elif kind == 'final' and c.get('esp_kit'):   # the map is still the kit's (a rebuilt kit is a source problem)
        try:
            have = esp_uuids(c['esp_kit'], root, c.get('esp_tree'))
        except (ProvisionError, OSError, ValueError, KeyError) as e:
            problems.append(f'{c["esp_kit"]}: {e}')
        else:
            want = c.get('esp_uuids', {})
            problems += [f'{c["esp_kit"]} injects {bid} {have.get(bid)}, esp_uuids says {want.get(bid)}'
                         for bid in sorted(set(have) | set(want)) if have.get(bid) != want.get(bid)]
    elif kind in ('auxkc', 'metal'):
        pin(f'{c["kit"]}/manifest.json', c['kit_manifest_sha256'])
        if kind == 'metal' and c.get('recipes'):
            pin(c['recipes'], c['recipes_sha256'])
            if not problems:
                try:
                    if recipe_set(c['recipes'], root)[0] != c['recipes_count']:
                        problems.append(f'{c["recipes"]} does not hold {c["recipes_count"]} recipes')
                except ProvisionError as e:
                    problems.append(str(e))
        if kind == 'metal' and 'vtdec' in c and not problems:
            if VTDEC_DYLIB not in json.loads((root / c['kit'] / 'manifest.json').read_text()).get('files', {}):
                problems.append(f'{c["kit"]} has no {VTDEC_DYLIB} for vtdec {c["vtdec"]}')
    return problems


# ---------------------------------------------------------------------------
# Host access

def surface_transport(target):
    """tools/surface_transport.py's way to TARGET: ssh, or the local transport when the access file selects it on
    the device and TARGET is its own user@host."""
    lib = runpy.run_path(str(Path(__file__).with_name('surface_transport.py')))
    try:
        return lib['transport'](lib['read_access'](ACCESS), target)
    except lib['TransportError'] as e:
        raise ProvisionError(str(e))


class Host:
    """The Surface through tools/surface_transport.py (ssh to user@host in BatchMode, or local on the device) with
    root through `sudo -S` and the access file's password; local tool runs."""

    def __init__(self, target, password, log=None, via=None):
        self.target, self.password, self.log, self.via = target, password, log, via

    def remote(self, command, sudo=False, data=None, timeout=900):
        if sudo:
            if data is not None:
                raise ProvisionError('sudo commands take no stdin data')
            command, data = f"sudo -S -p '' /bin/sh -c {q(command)}", (self.password + '\n').encode()
        if self.via is None:
            self.via = surface_transport(self.target)
        r = self.via.run(command, data, timeout)
        out = (r.stdout + r.stderr).decode(errors='replace')
        self._log('remote', command, r.returncode, out)
        return r.returncode, out

    def local(self, argv, timeout=3600):
        r = subprocess.run([str(a) for a in argv], cwd=ROOT, capture_output=True, timeout=timeout)
        out = (r.stdout + r.stderr).decode(errors='replace')
        self._log('local', ' '.join(map(str, argv)), r.returncode, out)
        return r.returncode, out

    def _log(self, where, command, rc, out):
        if self.log:
            with open(self.log, 'a') as f:
                f.write(json.dumps({'at': now(), where: command, 'rc': rc, 'out': out[-4000:]}) + '\n')


class ReadOnlyHost:
    """The host of --check-running: it passes on only commands made of read-only programs and refuses everything else
    (local tool runs, uploads, installers, pmset -a, boot-args writes), so a check of the running system cannot
    change it whatever a component's code path does. A command is split at ; && || | and every part must be a read:
    output redirection only to /dev/null, no command substitution except the console-uid lookup of do_agent."""

    CONSOLE_UID = 'u=$(stat -f %u /dev/console 2>/dev/null || echo 0); [ "$u" = 0 ] || '   # do_agent's read-back
    SAFE_REDIRECTS = (' 2>/dev/null', ' >/dev/null', ' 2>&1')
    PLAIN = {'true', 'id', 'sw_vers', 'cut', 'grep', 'printf', 'cat', 'echo', 'shasum', 'stat'}

    def __init__(self, host):
        self.inner, self.target = host, host.target

    @staticmethod
    def read_only(w):
        name, rest = w[0], w[1:]
        if name in ReadOnlyHost.PLAIN:
            return True
        return bool(
            (name == 'nvram' and len(rest) == 1 and not rest[0].startswith('-') and '=' not in rest[0])
            or (name == 'sysctl' and rest[:1] == ['-n'] and all('=' not in a for a in rest[1:]))
            or (name == 'pmset' and rest == ['-g'])
            or (name == 'defaults' and len(rest) == 3 and rest[:2] == ['read', SWU_PREF])
            or (name == 'launchctl' and rest[:1] == ['print'])
            or (name == 'kmutil' and rest[:1] in (['inspect'], ['showloaded']))
            or (name == 'ioreg' and len(rest) == 7 and rest[:3] == ['-a', '-r', '-c']
                and rest[3] in ('SurfaceSerialHubDriver', 'SurfaceHIDNub',
                                'VoodooI2CMultitouchInterface', 'IOHIDInterface')
                and rest[4:] == ['-d', '1', '-l'])
            or (name == 'codesign' and rest[:1] in (['-dvvv'], ['--verify']))
            or (name == 'sudo' and len(rest) == 3 and rest[0] == '-n' and rest[2] == 'device')   # helper read-back
            or (name == 'sudo' and len(rest) == 3 and rest[0] == '-n' and rest[1].endswith('/bigsurf-esp')
                and rest[2] in ('mount-ro', 'unmount'))                                         # opencore read-back
            or (name == 'ioreg' and rest == ['-d', '1', '-w0', '-k', AMFI_PROPERTY])                 # amfi read-back
            or (name.endswith('/aced') and rest == ['status'])                                  # aced read-back
            or (name.endswith('/bigsurf-sched') and rest == ['status'])                         # sched read-back
            or (name == 'test' and len(rest) == 2 and rest[0] == '-S'))

    def allowed(self, command):
        if command.startswith(self.CONSOLE_UID):
            command = command[len(self.CONSOLE_UID):]
        for r in self.SAFE_REDIRECTS:
            command = command.replace(r, '')
        if re.search(r'[<>`]|\$\(', command):
            return False
        try:
            lex = shlex.shlex(command, posix=True, punctuation_chars=';&|')
            lex.whitespace_split = True
            tokens = list(lex)
        except ValueError:
            return False
        parts = [[]]
        for t in tokens:
            if t in (';', '&&', '||', '|'):
                parts.append([])
            elif set(t) <= set(';&|'):
                return False
            else:
                parts[-1].append(t)
        return all(part and self.read_only(part) for part in parts)

    def remote(self, command, sudo=False, data=None, timeout=900):
        if data is not None or not self.allowed(command):
            raise ProvisionError(f'--check-running sends only read-backs; refused: {command[:100]}')
        return self.inner.remote(command, sudo=sudo, timeout=timeout)

    def local(self, argv, timeout=3600):
        raise ProvisionError(f'--check-running runs no local tool; refused: {" ".join(map(str, argv))[:100]}')


def tar_of(entries):
    """A tar stream of (source path, archive name) pairs, modes kept, owner neutral."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w', format=tarfile.PAX_FORMAT) as t:
        for src, name in entries:
            info = t.gettarinfo(str(src), arcname=name)
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            if info.isfile():
                with open(src, 'rb') as f:
                    t.addfile(info, f)
            else:
                t.addfile(info)
    return buf.getvalue()


def tree_entries(root_dir, prefix):
    root_dir = Path(root_dir)
    out = [(root_dir, prefix)]
    for p in sorted(root_dir.rglob('*')):
        if p.is_symlink():
            raise ProvisionError(f'symlink in {root_dir}: {p}')
        out.append((p, f'{prefix}/{p.relative_to(root_dir).as_posix()}'))
    return out


def parse_hashes(text):
    out = {}
    for line in text.splitlines():
        m = re.match(r'^([0-9a-f]{64})  (.+)$', line)
        if m:
            out[m.group(2)] = m.group(1)
    return out


def hashes_command(paths):
    return 'shasum -a 256 -- ' + ' '.join(q(p) for p in paths) + ' 2>/dev/null; true'


# ---------------------------------------------------------------------------
# seed: the first-boot payload of a fresh installation

SEED_KINDS = ('updates', 'pmset', 'files')                      # what provision-firstboot.sh runs as root at boot
SEED_BOOKKEEPING = ('probe', 'lease', 'release', 'reboot', 'final')   # the ssh run's own steps, not components
SEED_LABEL = 'org.bigsurf.provision-firstboot'
SEED_DIR = '/Library/Application Support/BigSurf/provision'
SEED_REMOTE = '/private/var/tmp/bigsurf-seed'
KEY_LINE = re.compile(r'^(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp(256|384|521)|sk-ssh-ed25519@openssh.com|'
                      r'sk-ecdsa-sha2-nistp256@openssh.com) [A-Za-z0-9+/=]+( [^\t\r\n]*)?$')
INSTALL_COMMAND = """#!/bin/sh
# Install BigSurf.command: run the BigSurf first-boot steps on this Mac (the running system) in Terminal.
# sudo asks for an administrator's password; the authorized key, if the payload has one, goes to that user.
cd "$(dirname "$0")" || exit 1
echo "BigSurf: installing the components a root process can install on this Mac. sudo asks for your password."
/usr/bin/sudo /bin/sh ./payload/firstboot.sh --now
rc=$?
echo
echo "rc $rc. Status: /Library/Application Support/BigSurf/provision/provision.status"
/bin/cat "/Library/Application Support/BigSurf/provision/provision.status" 2>/dev/null
echo "Press Return to close."
read -r _
exit $rc
"""


def seed_plist():
    return plistlib.dumps({'Label': SEED_LABEL, 'ProgramArguments': ['/bin/sh', f'{SEED_DIR}/payload/firstboot.sh'],
                           'RunAtLoad': True, 'StartInterval': 60, 'StandardOutPath': f'{SEED_DIR}/launchd.log',
                           'StandardErrorPath': f'{SEED_DIR}/launchd.log'})


def seed_field(value, what):
    value = str(value)
    if not value or any(ch in value for ch in '\t\n\r'):
        raise ProvisionError(f'{what}: {value!r} is empty or holds a tab or newline')
    return value


def seed_payload(manifest, out, authorized_key=None, root=ROOT):
    """Write the seed payload to OUT (a new directory): payload/ (firstboot.sh, steps.tsv, blobs/, remaining.txt,
    the LaunchDaemon plist, authorized_key, SHA256SUMS), provision-seed.sh and Install BigSurf.command. Returns
    (step ids, remaining ids)."""
    out = Path(out)
    if out.exists():
        raise ProvisionError(f'{out} exists; the payload goes to a new directory')
    steps, files, remaining, done = [], [], [], []
    blobs = {}
    for c in manifest['ordered']:
        if c.get('enabled') is False or c['kind'] in SEED_BOOKKEEPING:
            continue
        cid, kind = seed_field(c['id'], 'id'), c['kind']
        if kind not in SEED_KINDS:
            remaining.append(f'remaining over ssh: {cid} ({kind})')
            continue
        problems = local_checks(c, root)
        if problems:
            raise ProvisionError(f'{cid}: ' + '; '.join(problems))
        n = len(steps)
        if kind == 'updates':
            steps.append(f'step\t{n}\t{cid}\tupdates\t-\t-')
        elif kind == 'pmset':
            steps.append(f'step\t{n}\t{cid}\tpmset\t' + seed_field(' '.join(f'{k} {v}' for k, v in c['settings'].items()), cid)
                         + '\t' + seed_field(' '.join(f'{k}={v}' for k, v in c['readback'].items()), cid))
        else:
            label = c.get('launchd') or '-'
            plist = next((f['dest'] for f in c['files'] if f['dest'].endswith(f'/{label}.plist')), None)
            if label != '-' and plist is None:
                raise ProvisionError(f'{cid}: no file installs {label}.plist')
            steps.append(f'step\t{n}\t{cid}\tfiles\t{seed_field(label, cid)}\t{seed_field(plist or "-", cid)}')
            for i, f in enumerate(c['files']):
                data = (root / f['src']).read_bytes()
                if sha256_bytes(data) != f['sha256']:
                    raise ProvisionError(f'{cid}: {f["src"]} is not {f["sha256"][:16]}')
                if not str(f['dest']).startswith('/') or '/../' in f['dest'] + '/':
                    raise ProvisionError(f'{cid}: dest {f["dest"]!r} is not an absolute path')
                blobs[f'{cid}/{i}'] = data
                files.append('\t'.join(['file', cid, f'{cid}/{i}', seed_field(f['dest'], cid),
                                        seed_field(f['mode'], cid), f['sha256']]))
        done.append(cid)
    key = None
    if authorized_key:
        key = Path(authorized_key).read_text().strip()
        if '\n' in key or 'PRIVATE KEY' in key or not KEY_LINE.match(key):
            raise ProvisionError(f'{authorized_key}: not one OpenSSH public key line')
    pay = out / 'payload'
    (pay / 'blobs').mkdir(parents=True)
    for rel, data in blobs.items():
        (pay / 'blobs' / rel).parent.mkdir(parents=True, exist_ok=True)
        (pay / 'blobs' / rel).write_bytes(data)
    (pay / 'steps.tsv').write_text('\n'.join(steps + files) + '\n')
    (pay / 'remaining.txt').write_text(''.join(r + '\n' for r in remaining))
    (pay / 'firstboot.sh').write_bytes((ROOT / 'tools/provision-firstboot.sh').read_bytes())
    (pay / f'{SEED_LABEL}.plist').write_bytes(seed_plist())
    if key:
        (pay / 'authorized_key').write_text(key + '\n')
    sums = sorted(p for p in pay.rglob('*') if p.is_file())
    (pay / 'SHA256SUMS').write_text(''.join(f'{sha256_file(p)}  ./{p.relative_to(pay).as_posix()}\n' for p in sums))
    (out / 'provision-seed.sh').write_bytes((ROOT / 'tools/provision-seed.sh').read_bytes())
    (out / 'Install BigSurf.command').write_text(INSTALL_COMMAND)
    for x in ('provision-seed.sh', 'Install BigSurf.command', 'payload/firstboot.sh'):
        (out / x).chmod(0o755)
    return done, remaining


def seed_remote(host, payload_dir, volume, remove=False):
    """Copy PAYLOAD_DIR to the running macOS HOST reaches and run provision-seed.sh there as root on VOLUME."""
    host.remote(f'umask 022; rm -rf {SEED_REMOTE} && mkdir -p {SEED_REMOTE} && tar -xf - -C {SEED_REMOTE}',
                data=tar_of(tree_entries(payload_dir, '.')[1:]))
    rc, out = host.remote(f'/bin/sh {SEED_REMOTE}/provision-seed.sh {"remove" if remove else "install"} {q(volume)}',
                          sudo=True)
    print(out, end='')
    return rc


def seed_main(argv):
    p = argparse.ArgumentParser(prog='provision.py seed', description='first-boot payload of a fresh installation')
    p.add_argument('--manifest', type=Path, default=MANIFEST)
    p.add_argument('--volume', help='mount point of the unbooted system\'s Data volume, on the running macOS')
    p.add_argument('--payload-out', type=Path, help='write the payload folder here and contact nothing')
    p.add_argument('--authorized-key', type=Path, help='OpenSSH public key file for the first account')
    p.add_argument('--remove', action='store_true', help='delete what seed wrote on --volume')
    p.add_argument('--host', help='ssh alias of the running macOS; must equal host in private/surface-access.json')
    a = p.parse_args(argv)
    if bool(a.volume) == bool(a.payload_out) or (a.remove and not a.volume):
        p.error('give --volume V (with or without --remove) or --payload-out DIR')
    try:
        if a.payload_out:
            done, remaining = seed_payload(load_manifest(a.manifest), a.payload_out, a.authorized_key)
            print(f'payload {a.payload_out}: steps {", ".join(done)}; {len(remaining)} remaining over ssh')
            return 0
        access = json.loads(ACCESS.read_text())
        if a.host and access.get('host') != a.host:
            raise ProvisionError(f'private/surface-access.json names host {access.get("host")!r}, not {a.host!r}')
        host = Host(f'{access["user"]}@{access["host"]}', access['sudo_password'])
        out = STATE_BASE.parent / 'seed' / now().replace(':', '')
        if a.remove:
            out.mkdir(parents=True)
            (out / 'provision-seed.sh').write_bytes((ROOT / 'tools/provision-seed.sh').read_bytes())
        else:
            done, remaining = seed_payload(load_manifest(a.manifest), out, a.authorized_key)
            print(f'payload {out}: steps {", ".join(done)}; {len(remaining)} remaining over ssh')
        return seed_remote(host, out, a.volume, a.remove)
    except ProvisionError as e:
        print(f'provision seed: {e}', file=sys.stderr)
        return 2


# ---------------------------------------------------------------------------
# Provisioning

class Provision:
    def __init__(self, manifest, host, state_dir, access, tool_root=ROOT, say=print, allow_wifi_host=False,
                 check_only=False):
        self.m, self.host, self.dir, self.access, self.root = manifest, host, Path(state_dir), access, tool_root
        self.say, self.allow_wifi_host, self.check_only = say, allow_wifi_host, check_only
        if check_only:
            self.host = ReadOnlyHost(host)
        self.state_path = self.dir / 'state.json'
        self.state = ({'steps': {}} if check_only or not self.state_path.exists()
                      else json.loads(self.state_path.read_text()))
        self.ctx = {}
        self.by_id = {c['id']: c for c in manifest['ordered']}
        self.holder = next((c['holder'] for c in manifest['ordered'] if c['kind'] == 'lease'), 'provision')

    # -- state
    def save(self):
        if self.check_only:   # a check records nothing: a later provisioning of this target starts clean
            return
        self.dir.mkdir(parents=True, exist_ok=True)
        tmp = self.state_path.with_suffix('.tmp')
        tmp.write_text(json.dumps(self.state, indent=2, sort_keys=True) + '\n')
        tmp.replace(self.state_path)

    def record(self, c, status, detail=None):
        entry = {'status': status, 'sha': component_sha(c), 'at': now(), 'detail': detail}
        old = self.state['steps'].get(c['id'], {})
        if status not in ('applied', 'already', 'skipped') and 'old_boot' in old:
            entry['old_boot'] = old['old_boot']    # a reboot that was requested before the failure
        self.state['steps'][c['id']] = entry
        self.save()

    def finished(self, c):
        s = self.state['steps'].get(c['id'])
        return s and s['status'] in ('applied', 'already', 'skipped') and s['sha'] == component_sha(c)

    def changed(self, ids):
        return any(self.state['steps'].get(i, {}).get('status') == 'applied' for i in ids)

    def evidence(self, c):
        n = 1
        while (self.dir / f'{c["id"]}-{n}').exists():
            n += 1
        return self.dir / f'{c["id"]}-{n}'

    def tool(self, name, *args):
        return [sys.executable, '-I', self.root / 'tools' / name, *args]

    def run_local(self, argv, what):
        rc, out = self.host.local(argv)
        if rc:
            raise ProvisionError(f'{what} failed (exit {rc}): {out.strip()[-600:]}')
        return out

    def remote(self, command, sudo=False, data=None, what=None):
        rc, out = self.host.remote(command, sudo=sudo, data=data)
        if rc:
            raise ProvisionError(f'{what or command[:80]} failed (rc {rc}): {out.strip()[-600:]}')
        return out

    # -- run
    def run(self):
        if self.check_only:
            return self.check()
        for raw in self.m['ordered']:
            if raw['kind'] == 'probe':
                self.probe(raw)
                continue
            c = expand(raw, self.ctx)
            if raw.get('enabled') is False:
                self.record(raw, 'skipped', 'disabled in the manifest')
                self.say(f'  {c["id"]:16} skipped: disabled in the manifest')
                continue
            if self.finished(raw):
                self.say(f'  {c["id"]:16} done earlier ({self.state["steps"][c["id"]]["status"]})')
                continue
            try:
                status, detail = getattr(self, 'do_' + c['kind'].replace('-', '_'))(c)
            except OwnerReboot as e:
                self.record(raw, 'pending', str(e))
                self.say(f'  {c["id"]:16} owner: reboot ({e})')
                raise
            except Mismatch as e:
                self.record(raw, 'mismatch', str(e))
                self.say(f'  {c["id"]:16} READ-BACK MISMATCH: {e}')
                raise
            except ProvisionError as e:
                self.record(raw, 'failed', str(e))
                self.say(f'  {c["id"]:16} FAILED: {e}')
                raise
            self.record(raw, status, detail)
            self.say(f'  {c["id"]:16} {status}' + (f': {detail}' if detail else ''))
        return 0

    # -- check: does the running system hold what the manifest pins?
    CHECK_SKIPS = ('lease', 'release', 'reboot')

    def check(self):
        """Read every component back from the running system (the external disk before a fresh install) without
        applying anything: the manifest is the running system's state when every component matches. Returns 0 when
        all match, 1 otherwise."""
        differs, checked = [], 0
        for raw in self.m['ordered']:
            if raw['kind'] == 'probe':
                self.probe(raw)
                continue
            c = expand(raw, self.ctx)
            if raw.get('enabled') is False:
                self.say(f'  {c["id"]:16} disabled in the manifest: not checked')
                continue
            if c['kind'] in self.CHECK_SKIPS or (c['kind'] == 'boot-args' and c.get('unless_done')):
                self.say(f'  {c["id"]:16} not a component of a running system')
                continue
            checked += 1
            problems = local_checks(c, self.root)
            try:
                status, detail = getattr(self, 'do_' + c['kind'].replace('-', '_'))(c)
            except ProvisionError as e:   # Mismatch included: final raises it on a difference
                status, detail = 'differs', str(e)
            if problems:
                status, detail = 'differs', '; '.join(filter(None, [detail, 'source: ' + '; '.join(problems)]))
            if status == 'differs':
                differs.append(c['id'])
            self.say(f'  {c["id"]:16} {"matches" if status != "differs" else "DIFFERS"}: {detail}')
        self.say(f'{"every component matches" if not differs else "differs: " + ", ".join(differs)} '
                 f'({len(differs)} of {checked} checked differ)')
        return 1 if differs else 0

    def ensure(self, c, readback, apply):
        ok, detail = readback(c)
        if self.check_only:
            return ('already' if ok else 'differs'), detail
        if ok:
            return 'already', detail
        problems = local_checks(c, self.root)
        if problems:
            raise ProvisionError('; '.join(problems))
        apply(c)
        ok, detail = readback(c)
        if not ok:
            raise Mismatch(detail)
        return 'applied', detail

    # -- probe
    def probe(self, c):
        out = self.remote('id -un; id -u; printf "%s\\n" "$HOME"; sw_vers -productVersion; '
                          'nvram csr-active-config 2>/dev/null | cut -f2-; sysctl -n kern.bootsessionuuid',
                          what='probe')
        lines = out.splitlines() + [''] * 6
        user, uid, home, version, csr, boot = (s.strip() for s in lines[:6])
        if user != self.access['user']:
            raise ProvisionError(f'the target logs in as {user!r}, the access file says {self.access["user"]!r}')
        if home != f'/Users/{user}':
            raise ProvisionError(f'home of {user} is {home!r}, not /Users/{user}')
        if c.get('csr') and csr != c['csr']:
            raise ProvisionError(f'csr-active-config is {csr!r}, want {c["csr"]} (OpenCore NVRAM; AuxKC loads '
                                 'need CSR_ALLOW_UNAPPROVED_KEXTS)')
        rc, _ = self.host.remote('true', sudo=True)
        if rc:
            raise ProvisionError('sudo with the access file password failed')
        self.ctx = {'user': user, 'uid': uid, 'home': home}
        self.state.update({'target': self.host.target, 'ctx': self.ctx, 'macos': version, 'boot': boot})
        self.save()
        self.say(f'  {c["id"]:16} {user} uid {uid} {home} macOS {version} csr {csr} boot {boot[:8]}')

    # -- lease / helper / release
    def lease_holder(self):
        rc, out = self.host.remote(f'cat {LEASE} 2>/dev/null || true')
        try:
            return json.loads(out).get('holder') if out.strip() else None
        except ValueError:
            return None

    def do_lease(self, c):
        def rb(c):
            h = self.lease_holder()
            return h == c['holder'], f'holder {h}'
        return self.ensure(c, rb, lambda c: self.run_local(self.tool('surface.py', 'lease', 'take', c['holder'],
                                                                     '--note', 'provision.py'), 'lease take'))

    def do_release(self, c):
        if self.lease_holder() != c['holder']:
            return 'already', 'lease not held by ' + c['holder']
        self.run_local(self.tool('surface.py', 'lease', 'release', c['holder']), 'lease release')
        if self.lease_holder() is not None:
            raise Mismatch('lease still held after release')
        return 'applied', None

    def do_helper(self, c):
        want = sha256_file(self.root / c['local_source'])

        def rb(c):
            got = parse_hashes(self.remote(hashes_command([c['helper']]))).get(c['helper'])
            rc, _ = self.host.remote(f'sudo -n {q(c["helper"])} device')
            return got == want and rc == 0, f'helper {str(got)[:16]} (want {want[:16]}), sudo -n rc {rc}'
        return self.ensure(c, rb, lambda c: self.run_local(self.tool('surface.py', 'install-helper'), 'install-helper'))

    # -- pmset
    def hibernate_armed(self):
        return bool(self.remote(f'cat {HIBERNATE_STATE} 2>/dev/null || true').strip())

    def do_pmset(self, c):
        if self.hibernate_armed():
            return 'skipped', f'hibernation armed ({HIBERNATE_STATE}); surface.py hibernate disarm restores the block'

        def rb(c):
            got = {}
            for line in self.remote('pmset -g').splitlines():
                parts = line.split()
                if len(parts) >= 2:
                    got[parts[0]] = parts[1]
            bad = {k: got.get(k) for k, v in c['readback'].items() if got.get(k) != v}
            return not bad, f'differs: {bad}' if bad else 'as manifest'
        args = ' '.join(f'{k} {v}' for k, v in c['settings'].items())
        return self.ensure(c, rb, lambda c: self.remote(f'pmset -a {args}', sudo=True, what='pmset'))

    # -- automatic macOS updates
    def do_updates(self, c):
        def rb(c):
            rc, out = self.host.remote(f'defaults read {SWU_PREF} {SWU_KEY} 2>/dev/null')
            got = out.strip() if rc == 0 else 'unset'
            return got == '0', f'{SWU_KEY} {got} (want 0)'

        def apply(c):
            self.remote('/usr/sbin/softwareupdate --schedule off', sudo=True, what='softwareupdate --schedule off')
            self.remote(f'defaults write {SWU_PREF} {SWU_KEY} -bool false', sudo=True, what=f'defaults write {SWU_KEY}')
        return self.ensure(c, rb, apply)

    # -- files, wifi, bluetooth
    def files_readback(self, pairs, labels=()):
        got = parse_hashes(self.remote(hashes_command([p for p, _ in pairs]), sudo=True))
        bad = [f'{p}: {str(got.get(p))[:16]} want {w[:16]}' for p, w in pairs if got.get(p) != w]
        for label in labels:
            rc, _ = self.host.remote(f'launchctl print system/{q(label)} >/dev/null 2>&1', sudo=True)
            if rc:
                bad.append(f'launchd job {label} not loaded')
        return not bad, '; '.join(bad) if bad else f'{len(pairs)} files match'

    def upload(self, c, entries):
        stage = f'{REMOTE_STAGE}/{c["id"]}'
        self.remote(f'umask 022; rm -rf {q(stage)} && mkdir -p {q(stage)} && tar -xf - -C {q(stage)}',
                    data=tar_of(entries), what='upload')
        return stage

    def do_files(self, c):
        labels = [c['launchd']] if c.get('launchd') else []

        def rb(c):
            return self.files_readback([(f['dest'], f['sha256']) for f in c['files']], labels)

        def apply(c):
            stage = self.upload(c, [(self.root / f['src'], f'{i}') for i, f in enumerate(c['files'])])
            staged = parse_hashes(self.remote(hashes_command([f'{stage}/{i}' for i in range(len(c['files']))])))
            if any(staged.get(f'{stage}/{i}') != f['sha256'] for i, f in enumerate(c['files'])):
                raise ProvisionError('staged copy differs from the source')
            self.remote('; '.join(files_script(c, stage)), sudo=True, what='install files')

        def rb_replacing(c):
            ok, detail = rb(c)
            old = c.get('replaces')
            if not self.host.remote(f'launchctl print system/{q(old)} >/dev/null 2>&1', sudo=True)[0]:
                return False, (detail + '; ' if not ok else '') + f'{old} still loaded'
            return ok, detail
        return self.ensure(c, rb_replacing if c.get('replaces') else rb, apply)

    def on_device(self):
        return self.access.get('on_device') is True

    def check_network_alias(self, c):
        # On the Surface itself the session is a loopback ssh, which a Wi-Fi restart does not end.
        if c.get('network_restart') and not self.on_device() and not self.host.target.endswith('-lan') \
                and not self.allow_wifi_host:
            raise ProvisionError(f'{c["id"]} restarts Wi-Fi: run over the LAN alias (or --allow-wifi-host)')

    def do_wifi(self, c):
        def rb(c):
            return self.files_readback([(r['path'], r['sha256']) for r in c['readback']], [c['launchd']])

        def apply(c):
            self.check_network_alias(c)
            stage = self.upload(c, tree_entries(self.root / c['package'], 'package'))
            self.remote(f'cd {q(stage + "/package")} && ./install/bigsurf-wifi-install', sudo=True,
                        what='bigsurf-wifi-install')
        return self.ensure(c, rb, apply)

    def do_bluetooth(self, c):
        def rb(c):
            return self.files_readback([(r['path'], r['sha256']) for r in c['readback']], [c['launchd']])

        def apply(c):
            names = [rel[len('install/'):] for rel in c['sources'] if rel.startswith('install/')]
            entries = [(self.root / c['binary'], 'bigsurf-btusb'),
                       (self.root / c['connect_helper'], 'bigsurf-flex-connect')]
            entries += [(self.root / c['installer_dir'] / n, f'install/{n}') for n in names]
            stage = self.upload(c, entries)
            staged_paths = [f'{stage}/{dest}' for _, dest in entries]
            staged = parse_hashes(self.remote(hashes_command(staged_paths)))
            for _, dest in entries:
                if staged.get(f'{stage}/{dest}') != c['sources'][dest]:
                    raise ProvisionError(f'staged Bluetooth file differs from source: {dest}')
            self.remote(f'{q(stage + "/install/bigsurf-bluetooth-install")} {q(stage + "/bigsurf-btusb")}',
                        sudo=True, what='bigsurf-bluetooth-install')
        return self.ensure(c, rb, apply)

    def do_ace(self, c):
        def rb(c):
            ok, detail = self.files_readback([(f['dest'], f['sha256']) for f in c['files']], [c['daemon']])
            if ok:   # the daemon answers a status request from root (Authorizer admits root and the console user)
                rc, _ = self.host.remote(f'{q(c["aced"])} status >/dev/null 2>&1', sudo=True)
                ok, detail = rc == 0, f'{detail}; build {c["build"]}; aced status rc {rc}'
            return ok, detail

        def apply(c):
            stage = self.upload(c, [(self.root / f['src'], f'{i}') for i, f in enumerate(c['files'])])
            staged = parse_hashes(self.remote(hashes_command([f'{stage}/{i}' for i in range(len(c['files']))])))
            if any(staged.get(f'{stage}/{i}') != f['sha256'] for i, f in enumerate(c['files'])):
                raise ProvisionError('staged copy differs from the source')
            self.remote('; '.join(['set -e'] + ace_script(c, lambda i: q(f'{stage}/{i}'))), sudo=True,
                        what='install BigSurf Ace')
        return self.ensure(c, rb, apply)

    def do_agent(self, c):
        loaded = (ReadOnlyHost.CONSOLE_UID + f'launchctl print "gui/$u/{c["agent"]}" >/dev/null 2>&1')

        def rb(c):
            ok, detail = self.files_readback([(f['dest'], f['sha256']) for f in c['files']])
            if ok:   # with nobody logged in there is no GUI domain to read; launchd loads it at the next login
                rc, _ = self.host.remote(loaded, sudo=True)
                ok, detail = rc == 0, f'{detail}; job {c["agent"]} ' + ('loaded or no console user' if rc == 0 else 'not loaded')
            return ok, detail

        return self.ensure(c, rb, lambda c: self.place(c, agent_script))

    def place(self, c, script):
        """Upload a component's files, check the staged copies' hashes, run script(c, src) as root."""
        stage = self.upload(c, [(self.root / f['src'], f'{i}') for i, f in enumerate(c['files'])])
        staged = parse_hashes(self.remote(hashes_command([f'{stage}/{i}' for i in range(len(c['files']))])))
        if any(staged.get(f'{stage}/{i}') != f['sha256'] for i, f in enumerate(c['files'])):
            raise ProvisionError('staged copy differs from the source')
        self.remote('; '.join(['set -e'] + script(c, lambda i: q(f'{stage}/{i}'))), sudo=True,
                    what=f'install {c["id"]}')

    def do_tool(self, c):
        def rb(c):
            ok, detail = self.files_readback([(f['dest'], f['sha256']) for f in c['files']])
            if ok and 'app' in c:   # the bundle's seal holds in place (no file added or missing)
                rc, _ = self.host.remote(f'codesign --verify --strict --deep {q(c["app"])} >/dev/null 2>&1', sudo=True)
                ok, detail = rc == 0, f'{detail}; codesign --deep rc {rc}'
            if ok and c.get('cdhash'):   # the signature in place is the build's (build.json cdhash)
                cd = re.search(r'CDHash=([0-9a-f]+)', self.remote(f'codesign -dvvv {q(c["app"])} 2>&1; true', sudo=True))
                got = cd.group(1) if cd else None
                ok, detail = got == c['cdhash'], f'{detail}; CDHash {str(got)[:16]} (want {c["cdhash"][:16]})'
            return ok, detail
        return self.ensure(c, rb, lambda c: self.place(c, tool_script))

    def stage_sched(self):
        """Before an ESP upgrade, pair the next boot's daemon with its kext. The running daemon owns this
        boot's one activation attempt. Normal post-boot provisioning checks the job and its socket."""
        c = self.by_id.get('sched')
        if not c or c['kind'] != 'sched' or not c.get('enabled', True):
            raise ProvisionError('staging needs an enabled sched component')
        if self.lease_holder() != self.holder:
            raise ProvisionError(f'staging scheduler files needs the Surface lease held by {self.holder}')
        status, detail = self.ensure(c, lambda c: self.files_readback([(f['dest'], f['sha256']) for f in c['files']]),
                                     lambda c: self.place(c, lambda entry, src: sched_script(entry, src, next_boot=True)))
        self.say(f'scheduler files for next boot: {status}, {detail}')

    def do_sched(self, c):
        def rb(c):
            ok, detail = self.files_readback([(f['dest'], f['sha256']) for f in c['files']], [c['daemon']])
            if ok:   # running, listening, and it loaded the installed rules file
                rc, out = self.host.remote(sched_running_command(c), sudo=True)
                rules = f'rules: {SCHED_DIR}/rules.json ('
                ok = rc == 0 and any(l.startswith(rules) for l in out.splitlines())
                detail = (f'{detail}; build {c["build"]} ({c["build_id"]}); '
                          + (f'running, socket {c["socket"]}; {sched_status_detail(out)}' if ok else
                             f'not running, no socket, status failed or rules not loaded (rc {rc}): '
                             + ' | '.join(out.strip().splitlines()[-3:])))
            return ok, detail
        return self.ensure(c, rb, lambda c: self.place(c, sched_script))

    def do_sched_guard(self, c):
        """Arm BigSurfSched's boot guard when its record does not exist; any record that exists is left alone and
        reported (see SCHED_GUARD_VAR). Arming is the install's act, never the daemon's: a record lost to an NVRAM
        reset stays off until an install or the owner arms it again (Guard.hpp: a missing record never routes)."""
        def rb(c):
            record = sched_guard_record(*self.host.remote(f'nvram {SCHED_GUARD_VAR} 2>/dev/null'))
            rc, out = self.host.remote(f'sysctl -n {SCHED_GUARD_SYSCTL} 2>/dev/null')
            _, words = sched_guard_reading(out if rc == 0 else None)
            if record is None:
                return False, f'no {SCHED_GUARD_VAR} record; this boot: {words}'
            if record == 'malformed':
                return True, (f'{SCHED_GUARD_VAR} holds a record the kext does not write: left alone, the scheduler '
                              f'stays off until the owner runs sudo bigsurf-sched guard reset; this boot: {words}')
            routed, streak = record
            text = f'{"routed" if routed else "clean"}:{streak}'
            if not routed and streak >= 2:
                return True, f'record {text}: held, left alone (sudo bigsurf-sched guard reset after a clean boot)'
            if rc == 0 and out.strip().startswith('guard=absent'):
                return True, f'record {text}: armed; the route installs at the next boot'
            return True, f'record {text}: left as the kext keeps it; this boot: {words}'

        def arm(c):
            self.remote(sched_guard_arm_script(f'{SCHED_DIR}/bigsurf-sched'), sudo=True, what='arm the scheduler boot guard')
        return self.ensure(c, rb, arm)

    def upload_blobs(self, c, blobs):
        """Stage named byte strings (a tree's tar, a filled plist) as files of the component's stage directory."""
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w', format=tarfile.PAX_FORMAT) as t:
            for name, data in blobs.items():
                info = tarfile.TarInfo(name)
                info.size, info.mode = len(data), 0o644
                t.addfile(info, io.BytesIO(data))
        stage = f'{REMOTE_STAGE}/{c["id"]}'
        self.remote(f'umask 022; rm -rf {q(stage)} && mkdir -p {q(stage)} && tar -xf - -C {q(stage)}',
                    data=buf.getvalue(), what='upload')
        staged = parse_hashes(self.remote(hashes_command([f'{stage}/{n}' for n in blobs])))
        if any(staged.get(f'{stage}/{n}') != hashlib.sha256(d).hexdigest() for n, d in blobs.items()):
            raise ProvisionError('staged copy differs from the source')
        return stage

    def do_opt(self, c):
        user, uid, home = self.ctx['user'], self.ctx['uid'], self.ctx['home']
        a, cfg, shared = c.get('agent'), c.get('config'), c.get('shared_dir')

        def rb(c):
            exe = f'{c["prefix"]}/{c["binary"]}'
            want = {exe: c['binary_sha256']}
            if a:
                want[a['dest']] = hashlib.sha256(filled_agent(c, home, self.root)).hexdigest()
            paths = list(want) + ([cfg['dest']] if cfg else [])
            got = parse_hashes(self.remote(hashes_command(paths), sudo=True))
            bad = [f'{p}: {str(got.get(p))[:16]} want {w[:16]}' for p, w in want.items() if got.get(p) != w]
            if cfg and cfg['dest'] not in got:
                bad.append(f'{cfg["dest"]} missing')
            if 'build_file' in c:
                build = self.remote(f'cat {q(c["prefix"] + "/BUILD")} 2>/dev/null; true', sudo=True).strip()
                if build != c['build_file']:
                    bad.append(f'BUILD {build[:60]!r}, want {c["build_file"]!r}')
            owners = {c['prefix']: 'root:wheel'}
            owners.update({p: f'{user}:' for p in [a['dest'] if a else None, cfg['dest'] if cfg else None, shared] if p})
            seen = {}
            for line in self.remote('stat -f %Su:%Sg:%N ' + ' '.join(q(p) for p in owners) + ' 2>/dev/null; true',
                                    sudo=True).splitlines():
                owner, group, path = (line.split(':', 2) + ['', ''])[:3]
                seen[path] = f'{owner}:{group}'
            bad += [f'{p} owned by {seen.get(p, "nobody (missing)")}, want {w}{"<group>" if w.endswith(":") else ""}'
                    for p, w in owners.items() if not seen.get(p, '').startswith(w) or
                    (w == 'root:wheel' and seen.get(p) != w)]
            detail = '; '.join(bad) if bad else f'{c["prefix"]} {c.get("build_file", c["binary"])}'
            if not bad and a:   # with the user not logged in there is no GUI domain; launchd loads it at login
                rc, _ = self.host.remote(f'launchctl print gui/{uid} >/dev/null 2>&1', sudo=True)
                if rc == 0:
                    rc, _ = self.host.remote(f'launchctl print gui/{uid}/{a["label"]} >/dev/null 2>&1', sudo=True)
                    if rc:
                        bad.append(f'{a["label"]} not loaded in gui/{uid}')
                    detail += f'; job {a["label"]} ' + ('loaded' if rc == 0 else 'not loaded')
                else:
                    detail += f'; no GUI session of {user}: {a["label"]} loads at login'
            return not bad, '; '.join(bad) if bad else detail

        def apply(c):
            blobs = {'tree.tar': opt_payload(c, self.root)}
            if a:
                blobs['agent.plist'] = filled_agent(c, home, self.root)
            stage = self.upload_blobs(c, blobs)
            self.remote('; '.join(['set -e'] + opt_script(c, stage, user, uid, home)), sudo=True,
                        what=f'install {c["id"]}')
        return self.ensure(c, rb, apply)

    # -- boot-args and reboots
    def boot_args(self):
        out = self.remote('nvram boot-args 2>/dev/null || true')
        return out.split('\t', 1)[1].strip() if '\t' in out else ''

    def do_boot_args(self, c):
        if c.get('unless_done') and all(self.component_in_place(self.by_id[i]) for i in c['unless_done']):
            return 'skipped', 'every component it serves is in place'

        def rb(c):
            got = self.boot_args()
            if got != c['value'] and 'bigsurf-s4=1' in got.split() and self.hibernate_armed():
                # armed: the manifest value plus the S4 arguments surface.py boot-args added is in place
                if [a for a in got.split() if a not in HIBERNATE_ARGS] == c['value'].split():
                    return True, 'as manifest plus ' + ' '.join(a for a in HIBERNATE_ARGS if a in got.split())
            return got == c['value'], 'as manifest' if got == c['value'] else f'now {got!r}'
        # The inert value (no FB_ARM) is a run's: --run keeps the everyday value for the next fallback, and
        # --inert-ok lets its boot leave xe stage 1 unstarted (surface.py boot-args).
        inert = [] if FB_ARM in c['value'].split() else ['--run', '--inert-ok']
        return self.ensure(c, rb, lambda c: self.run_local(self.tool('surface.py', 'boot-args', '--exact', c['value'],
                                                                     *inert), 'surface.py boot-args'))

    def boot_session(self):
        return self.remote('sysctl -n kern.bootsessionuuid').strip()

    def do_reboot(self, c):
        if not self.changed(c.get('if_changed', [])):
            return 'skipped', 'nothing it waits for changed'
        pending = self.state['steps'].get(c['id'], {})
        old = pending.get('old_boot') if pending.get('sha') == component_sha(c) else None
        if old is None or self.boot_session() == old:
            old = self.boot_session()
            self.state['steps'][c['id']] = {'status': 'pending', 'sha': component_sha(c), 'at': now(), 'old_boot': old}
            self.save()
            if self.on_device():
                rc, out = self.host.local(self.tool('surface.py', 'reboot'))
                if rc == 3:
                    raise OwnerReboot(f'reboot pending in boot {old[:8]}')
                raise ProvisionError(f'surface.py reboot on the device exited {rc}, not 3: {out.strip()[-600:]}')
            self.run_local(self.tool('surface.py', 'reboot'), 'surface.py reboot')
            self.run_local(self.tool('surface.py', 'wait'), 'surface.py wait')
        new = self.boot_session()
        if new == old:
            raise Mismatch(f'boot session still {old}')
        if self.on_device():
            self.run_local(self.tool('surface.py', 'wait'), 'surface.py wait')   # clears its pending record
        return 'applied', f'boot {new[:8]}'

    # -- AuxKC and plugin
    def auxkc_readback(self, c):
        target = f'/Library/Extensions/{c["bundle"]}'
        got = parse_hashes(self.remote(hashes_command([f'{target}/Contents/MacOS/{c["executable"]}']), sudo=True))
        exe = next(iter(got.values()), None)
        cd = re.search(r'CDHash=([0-9a-f]+)', self.remote(f'codesign -dvvv {q(target)} 2>&1; true'))
        in_kc = c['bundle_id'] in self.remote(f'kmutil inspect -a x86_64 -A {AUX_KC} 2>&1; true')
        ok = exe == c['installed_sha256'] and cd and cd.group(1) == c['cdhash'] and in_kc
        return bool(ok), (f'executable {str(exe)[:16]} (want {c["installed_sha256"][:16]}), CDHash '
                          f'{cd.group(1)[:16] if cd else None} (want {c["cdhash"][:16]}), in AuxKC {in_kc}')

    def do_auxkc(self, c):
        def apply(c):
            running = self.remote('sysctl -n kern.bootargs')
            if c['profile'] == 'display' and FB_ARM in running.split():
                raise ProvisionError(f'the running boot carries {FB_ARM}; the inert reboot has not happened')
            self.run_local(self.tool('stage-auxkc.py', '--profile', c['profile'], '--lease-holder', self.holder,
                                     'install', self.root / c['kit'], '--output', self.evidence(c),
                                     '--no-authorization'), 'stage-auxkc.py install')
        return self.ensure(c, self.auxkc_readback, apply)

    def metal_readback(self, c):
        kit = json.loads((self.root / c['kit'] / 'manifest.json').read_text())
        pairs = [(f'{GPU_BUNDLE}/{rel}', h) for rel, h in sorted(kit['files'].items())]
        if kit.get('daemon'):
            pairs.append((FILL_PLIST, kit['daemon']['sha256']))
        return self.files_readback(pairs)

    def seed_readback(self, c):
        ok = seed_in_place(self.remote(seed_readback_command(), sudo=True, what='shader store seed read'), c['recipes_sha256'])
        return ok, (f'shader store seeded with {c["recipes"]} ({c["recipes_count"]} recipes)' if ok else
                    f'shader store not seeded with {c["recipes"]} ({c["recipes_sha256"][:16]})')

    def do_metal(self, c):
        status, detail = self.ensure(c, self.metal_readback, lambda c: self.run_local(
            self.tool('stage-metal-plugin.py', 'install', self.root / c['kit'], '--output', self.evidence(c),
                      '--lease-holder', self.holder), 'stage-metal-plugin.py install'))
        if not c.get('recipes'):
            return status, detail
        # #867: after the kit (its install makes the store and loads the fill), the recipe set once
        def apply(c):
            stage = self.upload(c, [(self.root / c['recipes'], 'recipes.tar')])
            self.remote(seed_script(stage, c['recipes_sha256'], c['recipes_count']), sudo=True, what='shader store seed')
        seeded, seed_detail = self.ensure(c, self.seed_readback, apply)
        return ('applied' if 'applied' in (status, seeded) else status if status == seeded else seeded), f'{detail}; {seed_detail}'

    def component_in_place(self, c):
        c = expand(c, self.ctx)
        return {'auxkc': self.auxkc_readback, 'metal': self.metal_readback}[c['kind']](c)[0]

    # -- final read-back on the everyday boot
    def typecover_device_absent(self):
        """Only the current SAM disconnected state can excuse an unloaded TypeCoverHID.

        Read live properties, not a saved receipt or cumulative failure counters. A
        provider from any Candidate-Info.plist personality still requires the kext.
        """
        def services(cls):
            out = self.remote(f'ioreg -a -r -c {cls} -d 1 -l')
            # ioreg -a emits no plist (rc 0, empty stdout) when no class matches.
            if not out.strip():
                return []
            try:
                found = plistlib.loads(out.encode())
                if not isinstance(found, list) or any(not isinstance(s, dict) for s in found):
                    raise ValueError('expected service dictionaries')
                return found
            except (ValueError, plistlib.InvalidFileException) as e:
                raise ProvisionError(f'TypeCover device state unreadable ({cls}): {e}') from e

        sam = services('SurfaceSerialHubDriver')
        if len(sam) != 1:
            return False
        hub = sam[0]
        # SAM publishes HIDPublished only after a publication attempt or nub removal;
        # it is legitimately absent when this boot has never published a HID nub.
        if not (type(hub.get('TypeCoverKIPQueryStatus')) is int and hub['TypeCoverKIPQueryStatus'] == 0
                and hub.get('TypeCoverConnected') is False
                and type(hub.get('TypeCoverKIPLastState')) is int and hub['TypeCoverKIPLastState'] == 0
                and hub.get('TypeCoverHIDPublished', False) is False):
            return False
        if services('SurfaceHIDNub') or services('VoodooI2CMultitouchInterface'):
            return False
        for interface in services('IOHIDInterface'):
            if interface.get('Transport') != 'Surface Serial Hub':
                continue
            pairs = interface.get('DeviceUsagePairs', [])
            if (interface.get('PrimaryUsagePage') == 13 and interface.get('PrimaryUsage') == 5
                    or interface.get('DeviceUsagePage') == 13 and interface.get('DeviceUsage') == 5
                    or any(p.get('DeviceUsagePage') == 13 and p.get('DeviceUsage') == 5
                           for p in pairs if isinstance(p, dict))):
                return False
        return True

    # -- opencore (#676): OpenCore.efi on the booted ESP is a fixed build, and the EFI memory map it passed to XNU
    # has no overlapping descriptors (kern.bigsurf_watchdog.efi_map, when the watchdog has the readout)
    def do_opencore(self, c):
        oc = f'{ESP_MOUNT}/EFI/OC/OpenCore.efi'
        helper = q(c['helper'])

        def rb(c):
            if parse_hashes(self.remote(hashes_command([oc]))):
                return False, f'{ESP_MOUNT} already holds a mounted ESP (another tool has it); rerun when it is free'
            rc, out = self.host.remote(f'sudo -n {helper} mount-ro')
            try:
                got = parse_hashes(self.remote(hashes_command([oc]))).get(oc) if rc == 0 else None
            finally:
                self.host.remote(f'sudo -n {helper} unmount')
            if rc:
                return False, f'the booted ESP did not mount read-only (rc {rc}): {out.strip()[-200:]}'
            bad, detail = [], [f'EFI/OC/OpenCore.efi {c["builds"].get(got, "not a fixed build")} ({str(got)[:16]})']
            if got not in c['builds']:
                bad.append(detail[0])
            if c.get('efi_map_sysctl'):
                rc, out = self.host.remote(f'sysctl -n {q(c["efi_map_sysctl"])} 2>&1', sudo=True)
                m = re.search(r'^descriptor overlaps: (\d+)$', out, re.M) if rc == 0 else None
                detail.append(f'{c["efi_map_sysctl"]}: ' + (f'descriptor overlaps: {m.group(1)}' if m else 'readout absent'))
                if m and m.group(1) != '0':
                    bad.append(detail[-1])
            return not bad, '; '.join(detail)

        def apply(c):
            raise ProvisionError('the booted OpenCore.efi comes from tools/surface.py (install with a fixed kit '
                                 'OpenCore.efi, fallbacks fix-opencore, esp seed), not from provision.py')
        return self.ensure(c, rb, apply)

    # -- amfi (#1073): the template orders everyday-args after this step, so boot-args without
    # amfi_get_out_of_my_way are written only in a boot where BigSurfAMFI already stamps our files (AMFI_STAMPING).
    # Without the plugin the everyday boot's WindowServer, a platform process, refuses the unstamped Metal bundle, and
    # AMFI kills the Bluetooth helpers that hold restricted entitlements.
    def do_amfi(self, c):
        def rb(c):
            line = self.remote(AMFI_READBACK).strip()
            if not line:
                return False, f'no {AMFI_PROPERTY} on the IORegistry root: the plugin is not loaded in this boot'
            found = dict(re.findall(r'"(State|Reason|Build)"="([^"]*)"', line))
            state = found.get('State', 'unknown')
            detail = f'{AMFI_PROPERTY} State {state}' + ''.join(f', {k} {found[k]}' for k in ('Build', 'Reason')
                                                                if k in found)
            return state in AMFI_STAMPING, detail

        def apply(c):
            raise ProvisionError('BigSurfAMFI comes from the ESP kit (python3 -I tools/bigsurf.py install amfi and its '
                                 'reboot, with no -bigsurf-amfi-off in boot-args), not from provision.py; rerun in '
                                 'that boot')
        return self.ensure(c, rb, apply)

    def do_final(self, c):
        bad, inactive = [], []
        loaded = self.remote('kmutil showloaded --list-only 2>&1; true')
        for cid in c.get('loaded', []):
            k = self.by_id[cid]
            line = next((l for l in loaded.splitlines() if k['bundle_id'] + ' (' in l), '')
            if k.get('loaded_uuid') and k['loaded_uuid'] not in line:
                bad.append(f'{k["bundle_id"]} loaded as {line.strip()[-60:] or "absent"}, want {k["loaded_uuid"]}')
        for bid, want in c.get('esp_uuids', {}).items():   # the ESP kit OpenCore injects (installed by surface.py)
            line = next((l for l in loaded.splitlines() if bid + ' (' in l), '')
            if not line and bid == 'org.bigsurf.TypeCoverHID' and self.typecover_device_absent():
                inactive.append(f'{bid} inactive/device absent (SAM reports disconnected; no matching provider)')
            elif want not in line:
                bad.append(f'ESP kext {bid} loaded as {line.strip()[-60:] or "absent"}, want {want}')
        for label in c.get('running', []):
            out = self.remote(f'launchctl print system/{q(label)} 2>&1 | grep -m1 "state = "; true', sudo=True)
            if 'state = running' not in out:
                bad.append(f'{label} not running ({out.strip() or "absent"})')
        for label in c.get('gui_agents', []):
            rc, _ = self.host.remote(f'launchctl print gui/{self.ctx["uid"]}/{q(label)} >/dev/null 2>&1', sudo=True)
            if rc:
                bad.append(f'{label} not loaded in gui/{self.ctx["uid"]} (is the account logged in?)')
        for name, want in c.get('sysctl', {}).items():
            out = self.remote(f'sysctl -n {q(name)} 2>&1; true')
            if want not in out:
                bad.append(f'{name}: {out.strip()[:80]}')
        if bad:
            raise Mismatch('; '.join(bad))
        return 'applied', ('required components loaded and running; ' + '; '.join(inactive)
                           if inactive else 'everything loaded and running')


# ---------------------------------------------------------------------------
# Manifest rebuild (#657 M4a): the generators above, run on the ESP kit and the builds the running system has

BT_BIN = ACE_SUPPORT + '/Bluetooth/bin'                              # bigsurf-bluetooth-install BIN
BT_INSTALLER = 'userspace/BigSurfBluetooth/usb/install'
BT_INSTALL_FILES = ('bigsurf-bluetooth-install', 'bigsurf-btusb-launch', 'org.bigsurf.bluetooth.plist')
REBUILT = ('sched', 'btctl-flex-control', 'bluetooth', 'touch-keyboard', 'pen-session', 'touch-receiver',
           'contact-probe', 'va')


def build_file(build, name, root=ROOT):
    """build/name and its hash, which must be the one the build's SHA256SUMS records for it (when there is one)."""
    path = Path(build) / name
    digest = sha256_file(root / path)
    sums = root / build / 'SHA256SUMS'
    if sums.is_file():
        for line in sums.read_text().splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[1] == name and parts[0] != digest:
                raise ProvisionError(f'{build}/SHA256SUMS records another {name} ({parts[0][:16]})')
    return str(path), digest


def bluetooth_component(build, root=ROOT, installer_dir=BT_INSTALLER, after=('probe', 'btctl-flex-control')):
    """The bridge of a bt-usb build directory as the repository's bigsurf-bluetooth-install places it: bigsurf-btusb
    and the launch wrapper in BT_BIN, the job plist in /Library/LaunchDaemons, read back by hash with the job loaded."""
    binary, digest = build_file(build, 'bigsurf-btusb', root)
    helper, helper_digest = build_file(build, 'bigsurf-flex-connect', root)
    sources = {'bigsurf-btusb': digest, 'bigsurf-flex-connect': helper_digest}
    sources.update({f'install/{n}': sha256_file(root / installer_dir / n) for n in BT_INSTALL_FILES})
    return {'id': 'bluetooth', 'kind': 'bluetooth', 'after': list(after), 'binary': binary,
            'connect_helper': helper,
            'installer_dir': str(installer_dir), 'sources': sources,
            'readback': [{'path': f'{BT_BIN}/bigsurf-btusb', 'sha256': digest},
                         {'path': f'{BT_BIN}/bigsurf-flex-connect', 'sha256': helper_digest},
                         {'path': f'{BT_BIN}/bigsurf-btusb-launch', 'sha256': sources['install/bigsurf-btusb-launch']},
                         {'path': '/Library/LaunchDaemons/org.bigsurf.bluetooth.plist',
                          'sha256': sources['install/org.bigsurf.bluetooth.plist']}],
            'launchd': 'org.bigsurf.bluetooth'}


def btctl_component(build, root=ROOT):
    """bigsurf-btctl of the same bt-usb build (the Flex control tool) beside the bridge; no installer, no job."""
    src, digest = build_file(build, 'bigsurf-btctl', root)
    return {'id': 'btctl-flex-control', 'kind': 'files', 'after': ['probe'],
            'files': [{'src': src, 'dest': f'{BT_BIN}/bigsurf-btctl', 'mode': '755', 'sha256': digest}]}


STALL_FILES = (('bigsurf-stall', '/usr/local/libexec/bigsurf-stall', '755'),
               ('org.bigsurf.stall.plist', '/Library/LaunchDaemons/org.bigsurf.stall.plist', '644'))
# Field F2a (#881): the field recorder, which takes over org.bigsurf.stall (its stall loop and stall.log included)
FIELD_FILES = (('bigsurf-field', '/usr/local/libexec/bigsurf-field', '755'),
               ('bigsurf-field', '/usr/local/bin/bigsurf-field', '755'),
               ('org.bigsurf.field.plist', '/Library/LaunchDaemons/org.bigsurf.field.plist', '644'))
WIFI_BIN = ACE_SUPPORT + '/WiFi/bin'                                 # bigsurf-wifi-install BIN
AUXKC_KEXTS = {'accel': ('BigSurfAccel', 'org.bigsurf.Accel'), 'display': ('BigSurfDisplay', 'org.bigsurf.Display')}


def stall_component(build, root=ROOT):
    """The stall recorder of a build directory (bigsurf-stall, org.bigsurf.stall.plist), placed with install(1)."""
    files = []
    for name, dest, mode in STALL_FILES:
        src, digest = build_file(build, name, root)
        files.append({'src': src, 'dest': dest, 'mode': mode, 'sha256': digest})
    return {'id': 'stall', 'kind': 'files', 'after': ['probe'], 'files': files, 'launchd': 'org.bigsurf.stall'}


def field_component(build, root=ROOT):
    """The field recorder of a userspace/BigSurfField/build.py build (bigsurf-field, org.bigsurf.field.plist),
    placed with install(1); it replaces org.bigsurf.stall (files_script)."""
    files = []
    for name, dest, mode in FIELD_FILES:
        src, digest = build_file(build, name, root)
        files.append({'src': src, 'dest': dest, 'mode': mode, 'sha256': digest})
    return {'id': 'field', 'kind': 'files', 'after': ['probe'], 'files': files, 'launchd': 'org.bigsurf.field',
            'replaces': 'org.bigsurf.stall', 'retire_agent': 'org.bigsurf.field-sync'}


def wifi_component(build, root=ROOT):
    """The Wi-Fi package of a build-be201 build directory (BUILD/package), installed by its bigsurf-wifi-install
    and read back by the daemon and supplicant hashes with the job loaded."""
    pkg = Path(build) / 'package'
    return {'id': 'wifi', 'kind': 'wifi', 'after': ['probe'], 'network_restart': True, 'package': str(pkg),
            'installer_sha256': sha256_file(root / pkg / 'install/bigsurf-wifi-install'),
            'readback': [{'path': f'{WIFI_BIN}/{n}', 'sha256': sha256_file(root / pkg / 'bin' / n)}
                         for n in ('bigsurf-wifid', 'wpa_supplicant')],
            'launchd': 'org.bigsurf.wifi'}


def auxkc_component(profile, kit, install, root=ROOT):
    """An AuxKC kext from a stage-auxkc.py kit and the evidence directory of its successful install (record.json,
    after.json): the installed executable hash and CDHash are the ones codesign --sign - produced on the Surface,
    the loaded UUID is the kit binary's. An install of another binary is refused."""
    exe, bid = AUXKC_KEXTS[profile]
    man = json.loads((root / kit / 'manifest.json').read_text())
    binary = (root / kit / f'{exe}.kext/Contents/MacOS/{exe}').read_bytes()
    if man.get('bundle_id') != bid or hashlib.sha256(binary).hexdigest() != man.get('binary_sha256'):
        raise ProvisionError(f'{kit} is not a {bid} kit or its binary differs from its manifest')
    rec = json.loads((root / install / 'record.json').read_text())
    after = json.loads((root / install / 'after.json').read_text())
    if rec.get('action') != 'install' or rec.get('exit') != 0 or rec.get('binary_sha256') != man['binary_sha256']:
        raise ProvisionError(f'{install} is not a successful install of {kit} ({rec.get("kit_name")}, exit '
                             f'{rec.get("exit")})')
    files = after.get('bundle_files', {})
    if files.get('Contents/Info.plist') != man.get('info_plist_sha256') or not after.get('cdhash'):
        raise ProvisionError(f'{install} read back another Info.plist or no CDHash')
    uuid = macho_uuid(binary)
    if not uuid:
        raise ProvisionError(f'{kit}: {exe} has no LC_UUID')
    return {'id': profile, 'kind': 'auxkc', 'after': ['reboot-inert'] if profile == 'accel' else ['accel'],
            'profile': profile, 'kit': str(kit), 'kit_manifest_sha256': sha256_file(root / kit / 'manifest.json'),
            'bundle': f'{exe}.kext', 'executable': exe, 'bundle_id': bid,
            'installed_sha256': files[f'Contents/MacOS/{exe}'], 'cdhash': after['cdhash'],
            'loaded_uuid': uuid}


def recipe_set(path, root=ROOT):
    """#867: (count, sha256) of a recipe set for the shader store: an uncompressed tar of recipes/ as a warm system
    holds it (`tar -C /Library/GPUBundles/BigSurfShaderStore -cf recipes.tar recipes`). Every member is the directory
    recipes or a regular file recipes/<64 hex>.json of at most RECIPE_FILE_MAX bytes; anything else is refused. The
    fill checks each recipe's content against its name when it takes it from the spool (nvmtl_spool_intake)."""
    names = []
    try:
        with tarfile.open(root / path, 'r:') as t:
            for m in t.getmembers():
                if m.isdir() and m.name.rstrip('/') == 'recipes':
                    continue
                if not m.isreg() or not RECIPE_MEMBER.fullmatch(m.name) or m.size > RECIPE_FILE_MAX:
                    raise ProvisionError(f'{path}: member {m.name!r} is not a recipe file recipes/<64 hex>.json '
                                         f'of at most {RECIPE_FILE_MAX} bytes')
                names.append(m.name)
    except tarfile.TarError as e:
        raise ProvisionError(f'{path}: not an uncompressed tar ({e})')
    if not names or len(set(names)) != len(names):
        raise ProvisionError(f'{path}: {"no recipe" if not names else "a recipe listed twice"}')
    return len(names), sha256_file(root / path)


def metal_component(kit, root=ROOT, vtdec=1, recipes=None):
    """The Metal plugin kit (stage-metal-plugin.py), read back file by file from its manifest; with recipes (a
    recipe_set tar under root, kept out of the repository) the shader store is seeded with it once (#867)."""
    c = {'id': 'metal', 'kind': 'metal', 'after': ['accel'], 'kit': str(kit),
         'kit_manifest_sha256': sha256_file(root / kit / 'manifest.json'), 'vtdec': vtdec}
    if recipes:
        count, digest = recipe_set(recipes, root)
        c.update(recipes=str(recipes), recipes_sha256=digest, recipes_count=count)
    return c


def seed_script(stage, sha, count, store=SHADER_STORE, owner='root:wheel',
                kick=f'launchctl kickstart -k system/{FILL_LABEL}'):
    """#867, root on the Surface: the uploaded recipe set at stage/recipes.tar, hash-checked, unpacked beside the store
    and checked again (count, regular files only), goes into the store's spool, where the fill takes each recipe
    whose content matches its name; then seed.json marks the store seeded (the fill's first run after it ignores the
    AC-only rule and removes the marker when it completes) and the fill starts. The store must exist (the kit made
    it): nothing is created in its place."""
    tmp, tar = f'{store}/.seed-{sha[:16]}', f'{store}/.seed-{sha[:16]}.tar'
    marker = json.dumps({'recipes': count, 'sha256': sha})
    return ('set -e; umask 022; '
            # separate commands: set -e does not stop on a failing test inside an && list
            f'test -d {q(store + "/spool")}; test ! -L {q(store)}; test ! -L {q(store + "/spool")}; '
            # the copy beside the store is the one checked and unpacked (the upload folder is the user's)
            f'rm -rf {q(tmp)} {q(tar)}; cp {q(stage + "/recipes.tar")} {q(tar)}; '
            f'test "$(shasum -a 256 < {q(tar)} | cut -d" " -f1)" = {q(sha)}; '
            f'mkdir {q(tmp)}; tar -xf {q(tar)} -C {q(tmp)}; test -d {q(tmp + "/recipes")}; chmod 0755 {q(tmp + "/recipes")}; '
            f'test -z "$(find {q(tmp)} -mindepth 1 ! -path {q(tmp + "/recipes")} ! -path {q(tmp + "/recipes/*.json")} -print -quit)"; '
            f'test -z "$(find {q(tmp + "/recipes")} -mindepth 1 ! -type f -print -quit)"; '
            f'test "$(find {q(tmp + "/recipes")} -type f | wc -l | tr -d " ")" = {count}; '
            + (f'chown -R {owner} {q(tmp)}; ' if owner else '') +
            f'find {q(tmp + "/recipes")} -type f -exec chmod 0644 {{}} +; '
            f'find {q(tmp + "/recipes")} -type f -exec mv -f {{}} {q(store + "/spool")}/ \\; ; '
            f'printf "%s\\n" {q(marker)} > {q(store + "/.seed.json.tmp")}; '
            f'mv -f {q(store + "/.seed.json.tmp")} {q(store + "/seed.json")}; rm -rf {q(tmp)} {q(tar)}; '
            f'{kick} || true')


def seed_in_place(text, sha):
    """#867: whether the store took this recipe set: its seed.json (waiting for the first fill) or a fill state that
    recorded it ("seed"). text: seed_readback_command's output, one JSON document per line (or a blank line)."""
    for line in text.splitlines():
        try:
            d = json.loads(line)
        except ValueError:
            continue
        if isinstance(d, dict) and (d.get('sha256') == sha or (isinstance(d.get('seed'), dict) and d['seed'].get('sha256') == sha)):
            return True
    return False


def seed_readback_command(store=SHADER_STORE):
    return '; '.join(f'(tr -d "\\n" < {q(store + "/" + n)} 2>/dev/null; echo)' for n in ('seed.json', 'state.json', 'nir-state.json'))


def everyday_args_component(path, root=ROOT):
    """The everyday boot-args: the one line of a boot-args file (as tools/surface.py boot-args writes NVRAM)."""
    lines = [l for l in (root / path).read_text().splitlines() if l.strip()]
    if len(lines) != 1:
        raise ProvisionError(f'{path} holds {len(lines)} lines, want one boot-args line')
    return {'id': 'everyday-args', 'kind': 'boot-args', 'after': ['display', 'metal', 'amfi'],
            'value': ' '.join(lines[0].split())}


HEARTBEAT_FILES = (('bigsurf-heartbeat', '/usr/local/libexec/bigsurf-heartbeat', '755'),
                   ('org.bigsurf.heartbeat.plist', '/Library/LaunchDaemons/org.bigsurf.heartbeat.plist', '644'))
OVERRIDES_DEST = '/Library/Displays/Contents/Resources/Overrides'
CHROME_APP = 'Chrome (BigSurf GPU).app'                               # tools/build-chrome-gpu-launcher.py APP


def heartbeat_component(build, root=ROOT):
    """The heartbeat daemon of a tools/build-watchdog.py build directory (bigsurf-heartbeat and its LaunchDaemon
    plist), placed with install(1); the job arms the watchdog kext the ESP injects."""
    files = []
    for name, dest, mode in HEARTBEAT_FILES:
        src, digest = build_file(build, name, root)
        files.append({'src': src, 'dest': dest, 'mode': mode, 'sha256': digest})
    return {'id': 'heartbeat', 'kind': 'files', 'after': ['probe'], 'files': files, 'launchd': 'org.bigsurf.heartbeat'}


def overrides_component(directory, root=ROOT):
    """The display overrides of a directory laid out as /Library/Displays/Contents/Resources/Overrides
    (DisplayVendorID-<hex>/DisplayProductID-<hex> plists), each placed under OVERRIDES_DEST at its relative path."""
    base = root / directory
    rels = [str(p.relative_to(base)) for p in sorted(base.rglob('*')) if p.is_file() and not p.name.startswith('.')]
    if not rels or any(not re.fullmatch(r'DisplayVendorID-[0-9a-f]+/DisplayProductID-[0-9a-f]+', r) for r in rels):
        raise ProvisionError(f'{directory} must hold DisplayVendorID-<hex>/DisplayProductID-<hex> files only')
    return {'id': 'overrides', 'kind': 'files', 'after': ['probe'],
            'files': [{'src': str(Path(directory) / r), 'dest': f'{OVERRIDES_DEST}/{r}', 'mode': '644',
                       'sha256': sha256_file(base / r)} for r in rels]}


def chrome_launcher_component(build, root=ROOT):
    """The Chrome GPU-sandbox launcher of a tools/build-chrome-gpu-launcher.py build directory, for /Applications."""
    return tool_component(Path(build) / CHROME_APP, 'chrome-gpu-launcher', root=root, apps_dir='/Applications')


def opencore_builds():
    """The fixed OpenCore.efi builds a booted ESP may hold: tools/surface.py OPENCORE_BUILDS less the stock builds of
    OPENCORE_FIXES (#676)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('provision_surface', Path(__file__).with_name('surface.py'))
    surface = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(surface)
    return {h: n for h, n in surface.OPENCORE_BUILDS.items() if h not in surface.OPENCORE_FIXES}


def touch_components(build, root=ROOT, after=('ace',)):
    """The touch build's user agents (bigsurf-touch-keyboard, then bigsurf-pen-session) and on-demand tools
    (BigSurfTouchReceiver.app, bigsurf-contact-probe). Its BigSurfI2CHID.kext is ESP-injected: it arrives with a kit
    and is read back through final.esp_uuids."""
    b = Path(build)
    return [agent_component(b / 'bigsurf-touch-keyboard', TOUCH_KEYBOARD_PLIST, root=root, after=after),
            agent_component(b / 'bigsurf-pen-session', PEN_SESSION_PLIST, root=root, after=('touch-keyboard',),
                            cid='pen-session'),
            tool_component(b / 'BigSurfTouchReceiver.app', 'touch-receiver', root=root),
            tool_component(b / 'bigsurf-contact-probe', 'contact-probe', root=root)]


def is_template(path):
    try:
        return json.loads(Path(path).read_text()).get('template') is True
    except (OSError, ValueError, AttributeError):
        return False


def hold_lease(manifest, holder):
    """The manifest for a caller that holds the Surface lease as holder: the lease step reads that holder back
    (already held: nothing is taken) and the release step is gone, so the run leaves the caller's lease in place."""
    if holder:
        manifest['components'] = [dict(c, holder=holder) if c['kind'] == 'lease' else c
                                  for c in manifest['components'] if c['kind'] != 'release']
        manifest['derived_from']['lease'] = f'--lease-holder {holder}: the caller\'s lease, not released here'
    return manifest


def rebuild_manifest(base, name, esp_kit=None, esp_tree=None, sched=None, bt=None, touch=None, va=None, root=ROOT,
                     saver_battery_percent=0, rules_dir=SCHED_RULES_DIR, command=None, stall=None, wifi=None,
                     btctl=None, ace=None, accel=None, display=None, metal=None, everyday_args=None, heartbeat=None,
                     overrides=None, chrome_launcher=None, holder=None, metal_recipes=None,
                     field=None):
    """A manifest from base (a manifest; every component this does not generate is kept as it is there) with
    final.esp_uuids from the ESP kit (bundles from its Kexts, then the ESP pull), and the sched, Bluetooth (bridge
    and btctl), touch (agents and tools) and VA entries generated from their build directories, each replacing the
    base's entry of that id; a VA entry keeps the base's `enabled`. derived_from names the arguments. Every path
    is relative to root; a missing one is refused, and so is a result whose host-side sources do not check out.
    The base entries stall, wifi, btctl-flex-control (--btctl-build, default --bt-build), ace, accel and display
    ((kit, install evidence) pairs), metal, everyday-args, heartbeat, overrides and chrome-gpu-launcher are
    regenerated too when their argument is given; metal_recipes (with metal) seeds the shader store (#867). A base
    marked "template" (config/provision-manifest.template.json)
    goes to template_manifest instead. holder: see hold_lease."""
    if metal_recipes and not metal:
        raise ProvisionError('--metal-recipes needs --metal-kit')
    if is_template(root / base):
        return hold_lease(template_manifest(
            base, name, root=root, command=command, esp_kit=esp_kit, esp_tree=esp_tree, saver_battery_percent=
            saver_battery_percent, rules_dir=rules_dir, builds={
                'sched': sched, 'bt': bt, 'touch': touch, 'va': va, 'stall': stall, 'wifi': wifi, 'btctl': btctl,
                'ace': ace, 'accel': accel, 'display': display, 'metal': metal, 'everyday_args': everyday_args,
                'heartbeat': heartbeat, 'overrides': overrides, 'chrome_launcher': chrome_launcher,
                'metal_recipes': metal_recipes, 'field': field}), holder)
    named = {'--base': base, '--esp-kit': esp_kit, '--esp-tree': esp_tree, '--sched-build': sched,
             '--bt-build': bt, '--touch-build': touch, '--va-build': va}
    if stall and field:
        raise ProvisionError('--field-build replaces the stall recorder: name --stall-build or --field-build')
    optional = {'--field-build': field, '--stall-build': stall, '--wifi-build': wifi, '--btctl-build': btctl, '--ace-build': ace,
                '--metal-kit': metal, '--metal-recipes': metal_recipes, '--everyday-args': everyday_args,
                '--heartbeat-build': heartbeat,
                '--overrides': overrides, '--chrome-launcher-build': chrome_launcher}
    for flag, pair in (('accel', accel), ('display', display)):
        if pair:
            optional.update({f'--{flag}-kit': pair[0], f'--{flag}-install': pair[1]})
    named.update({k: v for k, v in optional.items() if v})
    missing = [f'{k} {v}' for k, v in named.items() if not v or not (root / v).exists()]
    if missing:
        raise ProvisionError('missing source: ' + ', '.join(missing))
    old = json.loads((root / base).read_text())
    by_id = {c['id']: c for c in old.get('components', [])}
    if 'final' not in by_id:
        raise ProvisionError(f'{base} has no final component')
    new = {'sched': sched_component(sched, root, saver_battery_percent=saver_battery_percent, rules_dir=rules_dir),
           'btctl-flex-control': btctl_component(btctl or bt, root), 'bluetooth': bluetooth_component(bt, root)}
    base_kept = {}   # regenerated base entries keep the base's place in the order (after) and its other keys
    if stall:
        base_kept['stall'] = stall_component(stall, root)
    if field:
        base_kept['field'] = field_component(field, root)
    if wifi:
        base_kept['wifi'] = wifi_component(wifi, root)
    if ace:
        base_kept['ace'] = ace_component(ace, root)
    for profile, pair in (('accel', accel), ('display', display)):
        if pair:
            base_kept[profile] = auxkc_component(profile, pair[0], pair[1], root)
    if metal:
        base_kept['metal'] = metal_component(metal, root, vtdec=by_id.get('metal', {}).get('vtdec', 1),
                                             recipes=metal_recipes)
    if everyday_args:
        base_kept['everyday-args'] = everyday_args_component(everyday_args, root)
    if heartbeat:
        base_kept['heartbeat'] = heartbeat_component(heartbeat, root)
    if overrides:
        base_kept['overrides'] = overrides_component(overrides, root)
    if chrome_launcher:
        base_kept['chrome-gpu-launcher'] = chrome_launcher_component(chrome_launcher, root)
    for cid, c in base_kept.items():
        if cid not in by_id:
            raise ProvisionError(f'{base} has no {cid} component to regenerate')
        new[cid] = dict(by_id[cid])
        new[cid].update(c, after=by_id[cid]['after'])
    new.update({c['id']: c for c in touch_components(touch, root, after=('ace',) if 'ace' in by_id else ('probe',))})
    new['va'] = dict(va_component(va, root), enabled=by_id.get('va', {}).get('enabled', True))
    kit_meta = json.loads((root / esp_kit / 'kit.json').read_text())
    final = dict(by_id['final'], esp_kit=str(esp_kit), esp_tree=str(esp_tree),
                 esp_uuids=esp_uuids(esp_kit, root, esp_tree))
    final['after'] = list(dict.fromkeys(final.get('after', []) + [i for i in REBUILT if new[i].get('enabled', True)]))
    new['final'] = final
    components, pending = [], dict(new)
    for c in old['components']:
        if c['id'] == 'final':
            components += [pending.pop(i) for i in REBUILT if i in pending]
        components.append(pending.pop(c['id'], c))
    derived = dict(old.get('derived_from', {}))
    derived.update({
        'base': f'{base} ({old.get("name")}): every component not named below',
        'esp': f'--esp-kit {esp_kit} ({kit_meta.get("name")}) --esp-tree {esp_tree}: final.esp_uuids',
        'sched': f'--sched-build {sched} (build id {new["sched"]["build_id"]}, saver_battery_percent '
                 f'{saver_battery_percent})',
        'bluetooth': f'--bt-build {bt}: bigsurf-btusb with {BT_INSTALLER}, bigsurf-btctl (btctl-flex-control)',
        'touch': f'--touch-build {touch}: touch-keyboard, pen-session, touch-receiver, contact-probe',
        'va': f'--va-build {va}' + ('' if new['va']['enabled'] else ' (disabled, as in the base)')})
    derived.pop('btctl-flex-control', None)
    if btctl:
        derived['bluetooth'] = (f'--bt-build {bt}: bigsurf-btusb with {BT_INSTALLER}; --btctl-build {btctl}: '
                                'bigsurf-btctl (btctl-flex-control)')
    for cid, flags in (('stall', ['--stall-build']), ('field', ['--field-build']), ('wifi', ['--wifi-build']), ('ace', ['--ace-build']),
                       ('accel', ['--accel-kit', '--accel-install']),
                       ('display', ['--display-kit', '--display-install']),
                       ('metal', ['--metal-kit'] + ['--metal-recipes'] * bool(metal_recipes)),
                       ('everyday-args', ['--everyday-args']), ('heartbeat', ['--heartbeat-build']),
                       ('overrides', ['--overrides']), ('chrome-gpu-launcher', ['--chrome-launcher-build'])):
        if cid in base_kept:
            extra = (f' (loaded {base_kept[cid]["loaded_uuid"]})' if 'loaded_uuid' in base_kept[cid] else '')
            derived[cid] = ' '.join(f'{f} {named[f]}' for f in flags) + extra
    if command:
        derived['command'] = command
    return hold_lease({'schema': 1, 'name': name, 'issue': old.get('issue', '#657 Platform M4a'),
                       'derived_from': derived, 'components': components}, holder)


TEMPLATE = 'config/provision-manifest.template.json'
DISPLAY_OVERRIDES = 'config/display-overrides'
EVERYDAY_ARGS = 'config/everyday-args.txt'
TEMPLATE_KEYS = ('generated', 'requires', 'to_final')
# template_manifest's builds: key -> (flag, the template components it generates)
TEMPLATE_FLAGS = {
    'heartbeat': ('--heartbeat-build', ('heartbeat',)), 'stall': ('--stall-build', ('stall',)),
    'field': ('--field-build', ('field',)),
    'overrides': ('--overrides', ('overrides',)), 'wifi': ('--wifi-build', ('wifi',)),
    'btctl': ('--btctl-build', ('btctl-flex-control',)), 'bt': ('--bt-build', ('bluetooth', 'btctl-flex-control')),
    'ace': ('--ace-build', ('ace',)), 'chrome_launcher': ('--chrome-launcher-build', ('chrome-gpu-launcher',)),
    'va': ('--va-build', ('va',)), 'accel': (('--accel-kit', '--accel-install'), ('accel',)),
    'display': (('--display-kit', '--display-install'), ('display',)), 'metal': ('--metal-kit', ('metal',)),
    'metal_recipes': ('--metal-recipes', ()),   # #867: given to the metal entry, generates none of its own
    'everyday_args': ('--everyday-args', ('everyday-args',)), 'sched': ('--sched-build', ('sched',)),
    'touch': ('--touch-build', ('touch-keyboard', 'pen-session', 'touch-receiver', 'contact-probe'))}


def template_manifest(base, name, builds, root=ROOT, command=None, esp_kit=None, esp_tree=None,
                      saver_battery_percent=0, rules_dir=SCHED_RULES_DIR):
    """A manifest from a template (base, "template": true): its static components as they are, each stub (an entry
    with "generated") replaced by the generator of the build named for it in builds, keeping the stub's `after`,
    `enabled` and other keys. A stub with no build is dropped, so is an entry whose `requires` names a dropped
    component (repeated until none is left), and every reference to a dropped component (after, unless_done,
    if_changed, loaded) goes with it. final collects the `to_final` lists (running, gui_agents, loaded, sysctl) of
    the components that stay, and final.esp_uuids comes from esp_kit (and esp_tree) when given, else is empty.
    opencore.builds comes from tools/surface.py (opencore_builds). Overrides and everyday-args default to
    DISPLAY_OVERRIDES and EVERYDAY_ARGS when those exist under root. Every path is relative to root."""
    builds = {k: v for k, v in builds.items() if v}
    if builds.get('stall') and builds.get('field'):
        raise ProvisionError('--field-build replaces the stall recorder: name --stall-build or --field-build')
    for key, default in (('overrides', DISPLAY_OVERRIDES), ('everyday_args', EVERYDAY_ARGS)):
        if key not in builds and (root / default).exists():
            builds[key] = default
    named = {'--base': base}
    for key, value in builds.items():
        flag = TEMPLATE_FLAGS[key][0]
        named.update(zip(flag, value) if isinstance(flag, tuple) else [(flag, value)])
    if esp_tree and not esp_kit:
        raise ProvisionError('--esp-tree needs --esp-kit')
    if esp_kit:
        named.update({'--esp-kit': esp_kit, **({'--esp-tree': esp_tree} if esp_tree else {})})
    missing = [f'{k} {v}' for k, v in named.items() if not (root / v).exists()]
    if missing:
        raise ProvisionError('missing source: ' + ', '.join(missing))
    tpl = json.loads((root / base).read_text())
    by_id = {c['id']: c for c in tpl.get('components', [])}
    if 'final' not in by_id or 'opencore' not in by_id:
        raise ProvisionError(f'{base} has no final or opencore component')
    gen = {'opencore': {'builds': opencore_builds()}}
    b = builds.get
    makers = (('heartbeat', lambda v: [heartbeat_component(v, root)]),
              ('stall', lambda v: [stall_component(v, root)]),
              ('field', lambda v: [field_component(v, root)]),
              ('overrides', lambda v: [overrides_component(v, root)]),
              ('wifi', lambda v: [wifi_component(v, root)]),
              ('bt', lambda v: [bluetooth_component(v, root)] + ([] if b('btctl') else [btctl_component(v, root)])),
              ('btctl', lambda v: [btctl_component(v, root)]),
              ('ace', lambda v: [ace_component(v, root)]),
              ('chrome_launcher', lambda v: [chrome_launcher_component(v, root)]),
              ('va', lambda v: [va_component(v, root)]),
              ('accel', lambda v: [auxkc_component('accel', v[0], v[1], root)]),
              ('display', lambda v: [auxkc_component('display', v[0], v[1], root)]),
              ('metal', lambda v: [metal_component(v, root, vtdec=by_id.get('metal', {}).get('vtdec', 1),
                                                   recipes=b('metal_recipes'))]),
              ('everyday_args', lambda v: [everyday_args_component(v, root)]),
              ('sched', lambda v: [sched_component(v, root, saver_battery_percent=saver_battery_percent,
                                                   rules_dir=rules_dir)]),
              ('touch', lambda v: touch_components(v, root)))
    for key, make in makers:
        if b(key):
            gen.update({c['id']: c for c in make(b(key))})
    for cid in gen:
        if cid not in by_id:
            raise ProvisionError(f'{base} has no {cid} component to generate')
    kept = {}
    for c in tpl['components']:
        entry = {k: v for k, v in c.items() if k not in TEMPLATE_KEYS}
        if c['id'] in gen:
            entry.update(gen[c['id']], after=c['after'])
            if 'enabled' in c:
                entry['enabled'] = c['enabled']
        elif 'generated' in c:
            continue
        kept[c['id']] = entry
    while True:
        gone = [cid for cid in kept if any(r not in kept for r in by_id[cid].get('requires', []))]
        if not gone:
            break
        for cid in gone:
            del kept[cid]
    for entry in kept.values():
        for key in ('after', 'unless_done', 'if_changed', 'loaded'):
            if key in entry:
                entry[key] = [d for d in entry[key] if d in kept]
    final = kept['final']
    for key in ('running', 'gui_agents', 'loaded'):
        final[key] = list(dict.fromkeys(final.get(key, []) + [x for cid in kept for x in
                                                              by_id[cid].get('to_final', {}).get(key, [])]))
    final['sysctl'] = dict(final.get('sysctl', {}))
    for cid in kept:
        final['sysctl'].update(by_id[cid].get('to_final', {}).get('sysctl', {}))
    final['esp_uuids'] = {}
    if esp_kit:
        final.update(esp_kit=str(esp_kit), esp_uuids=esp_uuids(esp_kit, root, esp_tree),
                     **({'esp_tree': str(esp_tree)} if esp_tree else {}))
    dropped = [c['id'] for c in tpl['components'] if c['id'] not in kept]
    derived = {'base': f'{base} (template): every component not named below'}
    for key, (flag, cids) in TEMPLATE_FLAGS.items():
        if key in builds:
            value = builds[key]
            args = ' '.join(f'{f} {v}' for f, v in zip(flag, value)) if isinstance(flag, tuple) else f'{flag} {value}'
            for cid in cids:
                if cid in kept and cid in gen and not (key == 'bt' and cid == 'btctl-flex-control' and b('btctl')):
                    derived[cid] = args
    if 'metal' in derived and b('metal_recipes'):
        derived['metal'] += f' --metal-recipes {b("metal_recipes")}'
    derived['opencore'] = 'builds: tools/surface.py OPENCORE_BUILDS less OPENCORE_FIXES'
    if esp_kit:
        derived['esp'] = f'--esp-kit {esp_kit}' + (f' --esp-tree {esp_tree}' if esp_tree else '') + ': final.esp_uuids'
    if dropped:
        derived['dropped'] = 'not generated (no build named, or requires one that is not): ' + ', '.join(dropped)
    if command:
        derived['command'] = command
    return {'schema': 1, 'name': name, 'issue': tpl.get('issue', '#651 Platform M4a'), 'derived_from': derived,
            'components': list(kept.values())}


def manifest_final(manifest):
    return next(c for c in manifest['components'] if c['id'] == 'final')


def write_manifest(manifest, out, root=ROOT):
    """Write a rebuilt manifest to out after it loads and every enabled component's host-side sources check out;
    an existing out is kept beside it as <out>.<its name>-<date>. Returns the backup path or None."""
    out = Path(out)
    tmp = out.with_name(out.name + '.new')
    tmp.parent.mkdir(parents=True, exist_ok=True)   # a fresh clone has no private/platform yet
    tmp.write_text(json.dumps(manifest, indent=2) + '\n')
    try:
        load_manifest(tmp)
        problems = [f'{c["id"]}: {p}' for c in manifest['components'] if c.get('enabled', True)
                    for p in local_checks(c, root)]
        if problems:
            raise ProvisionError('; '.join(problems))
    except ProvisionError:
        tmp.unlink()
        raise
    backup = None
    if out.exists():
        stamp = datetime.date.today().strftime('%Y%m%d')
        try:
            old_name = json.loads(out.read_text()).get('name') or 'old'
        except ValueError:
            old_name = 'old'
        backup = out.with_name(f'{out.name}.{old_name}-{stamp}')
        if backup.exists():
            backup = out.with_name(f'{backup.name}-{datetime.datetime.now().strftime("%H%M%S")}')
        backup.write_bytes(out.read_bytes())
    tmp.replace(out)
    return backup


# ---------------------------------------------------------------------------
# Plan

def describe_opt(c):
    return (f'{c.get("prefix")} from {c.get("tarball") or c.get("tree")} (swap via {c.get("prefix")}.new, root:wheel)'
            + (f'; LaunchAgent {c["agent"]["label"]} in {{home}}/Library/LaunchAgents, gui/<uid>' if c.get('agent') else '')
            + (f'; {c["config"]["dest"]} if absent' if c.get('config') else '')
            + f'; read back {"BUILD, " if "build_file" in c else ""}{c.get("binary")} hash, owners'
            + (', loaded job' if c.get('agent') else ''))


def describe(c):
    k = c['kind']
    return {
        'probe': 'read user, uid, home, macOS version, csr-active-config, boot session; check sudo',
        'lease': f'surface.py lease take {c.get("holder")}',
        'helper': 'surface.py install-helper (root helper + /etc/sudoers.d/bigsurf for the account)',
        'pmset': 'sudo pmset -a ' + ' '.join(f'{a} {b}' for a, b in c.get('settings', {}).items()),
        'updates': f'sudo softwareupdate --schedule off; {SWU_KEY} false in {SWU_PREF}',
        'files': 'install ' + ', '.join(f['dest'] for f in c.get('files', [])) + (
            f'; bootstrap {c["launchd"]}' if c.get('launchd') else ''),
        'wifi': f'{c.get("package")}/install/bigsurf-wifi-install (restarts Wi-Fi: LAN alias)',
        'bluetooth': f'bigsurf-bluetooth-install {c.get("binary")}',
        'ace': f'BigSurf Ace from {c.get("build")}: {len(c.get("files", []))} files; bootstrap system/{c.get("daemon")}, '
               f'{c.get("agent")} into gui/<console uid>; read back hashes and `aced status`',
        'agent': f'user agent {c.get("agent")} from {c.get("build")}: {len(c.get("files", []))} files; load into '
                 'gui/<console uid>; read back hashes and the loaded job',
        'tool': (f'app {c.get("app")} ({c.get("bundle_id")}) from {c.get("build")} (no job); replaces only a bundle '
                 'with that identifier; read back ' + ('the hashes, seal and CDHash' if c.get('cdhash') else
                                                      'the hashes and seal')) if 'app' in c else
                f'on-demand tool {c.get("binary")} from {c.get("build")} (no job); verify its signature, read back '
                'the hash',
        'opt': describe_opt(c) if k == 'opt' else None,
        'sched': f'bigsurf-schedd from {c.get("build")} ({c.get("build_id")}): {len(c.get("files", []))} files in '
                 f'{SCHED_DIR} and {SCHED_PLIST} (rules saver_battery_percent={c.get("saver_battery_percent")}); '
                 f'bootout, wait, bootstrap system/{c.get("daemon")}; read back hashes, the running job, '
                 f'{c.get("socket")} and `bigsurf-sched status`',
        'sched-guard': f'arm BigSurfSched\'s boot guard: {SCHED_GUARD_VAR}=clean:0 only when the variable does not exist '
                       '(a held, tripped or malformed record is left alone and reported)',
        'boot-args': 'surface.py boot-args --exact <' + ('inert' if FB_ARM not in c.get('value', '') else 'everyday')
                     + '>' + (f' (skipped when {", ".join(c["unless_done"])} are in place)' if c.get('unless_done') else ''),
        'reboot': 'REBOOT: surface.py reboot + wait' + (f' (only if {", ".join(c["if_changed"])} changed)'
                                                         if c.get('if_changed') else ''),
        'auxkc': f'stage-auxkc.py --profile {c.get("profile")} install {c.get("kit")} --no-authorization',
        'metal': f'stage-metal-plugin.py install {c.get("kit")}' + (
            f' (decoder {VTDEC_DYLIB}, registered per process by {VTDEC_ARG}{c["vtdec"]})' if 'vtdec' in c else ''),
        'final': 'read back: loaded UUIDs' + (f' (AuxKC and {len(c["esp_uuids"])} ESP kexts of {c.get("esp_kit")})'
                                              if c.get('esp_uuids') else '') + ', running daemons, menu-bar agent, watchdog armed',
        'release': f'surface.py lease release {c.get("holder")}',
        'opencore': f'read back: the booted ESP (helper mount-ro) holds a fixed OpenCore.efi ({len(c.get("builds", {}))} '
                    f'allowed)' + (f'; {c["efi_map_sysctl"]} reads descriptor overlaps: 0' if c.get('efi_map_sysctl') else ''),
        'amfi': f'read back: the running boot\'s {AMFI_PROPERTY} State is one of {", ".join(AMFI_STAMPING)} (the ESP '
                'plugin stamps our files without amfi_get_out_of_my_way)',
    }[k]


def plan(manifest, out=print, root=ROOT):
    out(f'Manifest {manifest.get("name")}: {len(manifest["ordered"])} steps')
    out('Before (owner): ' + ' / '.join(OWNER_BEFORE))
    out('Before (operator): ' + ' / '.join(OPERATOR_BEFORE))
    reboots, skipped = 0, []
    for i, c in enumerate(manifest['ordered'], 1):
        problems = local_checks(c, root)
        reboots += c['kind'] == 'reboot'
        off = c.get('enabled') is False
        if off:
            skipped.append(c['id'])
        out(f'{i:2}. {c["id"]:16} ' + ('[DISABLED: skipped] ' if off else '') + describe(c)
            + (f'  [SOURCE PROBLEM: {"; ".join(problems)}]' if problems else ''))
    out(f'Reboots: at most {reboots} (batched; each runs only when a step before it changed something).')
    if skipped:
        out(f'Skipped (enabled: false in the manifest): {", ".join(skipped)}')
    out('After (owner): ' + ' / '.join(OWNER_AFTER))
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ['seed']:
        return seed_main(argv[1:])
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--manifest', type=Path, default=MANIFEST if MANIFEST.exists() else LOCAL_MANIFEST,
                   help=f'default {MANIFEST.relative_to(ROOT)}, else (where there is none, as on the Surface) the one '
                        f'tools/bigsurf.py install generates, {LOCAL_MANIFEST.relative_to(ROOT)}')
    p.add_argument('--plan', action='store_true', help='print the steps; contact nothing')
    p.add_argument('--stage-sched', action='store_true',
                   help='place only the manifest scheduler files for the next boot, leaving the running job active')
    p.add_argument('--host', help='ssh alias of the target; must equal host in private/surface-access.json '
                                  '(on the Surface itself, where that file says on_device, it defaults to that host)')
    p.add_argument('--check-running', action='store_true', help='read every component back from the running '
                   'system named by --host and apply nothing; exit 1 when one differs from the manifest')
    p.add_argument('--allow-wifi-host', action='store_true', help='allow the Wi-Fi package over a non-LAN alias')
    p.add_argument('--ace-entry', metavar='BUILD', help='print the manifest entry for a build-ace.py build directory')
    p.add_argument('--touch-keyboard-entry', metavar='BINARY', help='print the manifest entry for the built '
                   'bigsurf-touch-keyboard (path relative to the repository)')
    p.add_argument('--pen-session-entry', metavar='BINARY', help='print the manifest entry for the built '
                   'bigsurf-pen-session (path relative to the repository), placed after the touch keyboard agent')
    p.add_argument('--touch-receiver-entry', metavar='APP', help='print the manifest entry for the built '
                   'BigSurfTouchReceiver.app, an on-demand tool (path relative to the repository)')
    p.add_argument('--contact-probe-entry', metavar='BINARY', help='print the manifest entry for the built '
                   'bigsurf-contact-probe, an on-demand tool (path relative to the repository)')
    p.add_argument('--chrome-launcher-entry', metavar='APP', help='print the manifest entry for a '
                   'build-chrome-gpu-launcher.py bundle (path relative to the repository), installed to /Applications')
    p.add_argument('--hecate-entry', metavar='KIT', help='print the (disabled) manifest entry for a '
                   'kit-hecate-x86.sh kit directory (path relative to the repository)')
    p.add_argument('--va-entry', metavar='BUILD', help='print the (disabled) manifest entry for a build-va.py '
                   'output directory (path relative to the repository)')
    p.add_argument('--sched-entry', metavar='BUILD', help='print the manifest entry for a build-sched.py output '
                   f'directory (path relative to the repository); writes its rules file to {SCHED_RULES_DIR}/')
    p.add_argument('--sched-saver-percent', type=int, default=0, metavar='N', help='with --sched-entry: '
                   'thresholds.saver_battery_percent of the installed rules (default 0: battery stays balanced)')
    p.add_argument('--esp-uuids', metavar='KIT', help='print final.esp_uuids for an ESP kit directory (kit.json, '
                   'config.plist, Kexts/; path relative to the repository)')
    p.add_argument('--esp-tree', metavar='PULL', help='with --esp-uuids or --rebuild-manifest: the ESP pull (tar or '
                   'directory with EFI/OC/Kexts) that holds the bundles the kit\'s Kexts does not')
    r = p.add_argument_group(f'--rebuild-manifest OUT: write a manifest from --base (default {TEMPLATE}). From a '
                             'full manifest: final.esp_uuids and the sched, Bluetooth, touch and VA entries regenerated '
                             '(required), and stall, wifi, btctl, ace, accel, display, metal, everyday-args, heartbeat, '
                             'overrides and the Chrome launcher when named. From the template: every component whose '
                             'build is named, the static ones, and nothing that needs a component left out (--overrides '
                             f'and --everyday-args default to {DISPLAY_OVERRIDES} and {EVERYDAY_ARGS}). Every path '
                             'relative to the repository; exit 2 when one is missing')
    r.add_argument('--rebuild-manifest', metavar='OUT', type=Path)
    r.add_argument('--base', metavar='MANIFEST', help='template or manifest whose other components are kept')
    r.add_argument('--name', help='name of the new manifest (e.g. provision-003)')
    r.add_argument('--esp-kit', metavar='KIT', help='the ESP kit the system boots (tools/surface.py kit directory)')
    r.add_argument('--sched-build', metavar='BUILD', help='build-sched.py output directory')
    r.add_argument('--bt-build', metavar='BUILD', help='bt-usb build directory (bigsurf-btusb, bigsurf-btctl)')
    r.add_argument('--touch-build', metavar='BUILD', help='touch build directory (agents, receiver app, contact probe)')
    r.add_argument('--va-build', metavar='BUILD', help='build-va.py output directory')
    r.add_argument('--stall-build', metavar='BUILD', help='stall recorder directory (bigsurf-stall, its plist)')
    r.add_argument('--field-build', metavar='BUILD',
                   help='field recorder directory (bigsurf-field, its plist); replaces the stall recorder')
    r.add_argument('--wifi-build', metavar='BUILD', help='Wi-Fi build directory holding package/')
    r.add_argument('--btctl-build', metavar='BUILD', help='bt-usb build directory for bigsurf-btctl (default '
                                                          '--bt-build)')
    r.add_argument('--ace-build', metavar='BUILD', help='build-ace.py output directory')
    for profile in ('accel', 'display'):
        r.add_argument(f'--{profile}-kit', metavar='KIT', help=f'stage-auxkc.py {profile} kit')
        r.add_argument(f'--{profile}-install', metavar='DIR', help=f'evidence directory (record.json, after.json) of '
                                                                    f'the {profile} kit\'s successful install')
    r.add_argument('--metal-kit', metavar='KIT', help='stage-metal-plugin.py kit')
    r.add_argument('--metal-recipes', metavar='TAR', help='a tar of recipes/ from a warm system\'s shader store '
                                                         '(kept out of the repository): seeds the new store once (#867)')
    r.add_argument('--everyday-args', metavar='FILE', help='file holding the everyday boot-args line')
    r.add_argument('--heartbeat-build', metavar='BUILD', help='build-watchdog.py output directory (bigsurf-heartbeat, '
                                                              'org.bigsurf.heartbeat.plist)')
    r.add_argument('--overrides', metavar='DIR', help='display overrides laid out as DisplayVendorID-*/'
                                                      'DisplayProductID-*')
    r.add_argument('--chrome-launcher-build', metavar='BUILD', help='build-chrome-gpu-launcher.py output directory')
    r.add_argument('--lease-holder', metavar='H', help='the caller holds the Surface lease as H: the lease step '
                                                       'reads H back and there is no release step')
    args = p.parse_args(argv)
    if args.rebuild_manifest:
        out = args.rebuild_manifest if args.rebuild_manifest.is_absolute() else ROOT / args.rebuild_manifest
        if not args.name:
            p.error('--rebuild-manifest needs --name')
        command = 'python3 -I tools/provision.py ' + shlex.join(sys.argv[1:] if argv is None else argv)

        def pair(profile):
            kit, install = getattr(args, f'{profile}_kit'), getattr(args, f'{profile}_install')
            if bool(kit) != bool(install):
                p.error(f'--{profile}-kit and --{profile}-install go together')
            return (kit, install) if kit else None
        try:
            manifest = rebuild_manifest(args.base or TEMPLATE, args.name, args.esp_kit,
                                        args.esp_tree, args.sched_build, args.bt_build, args.touch_build,
                                        args.va_build, saver_battery_percent=args.sched_saver_percent,
                                        command=command, stall=args.stall_build, field=args.field_build, wifi=args.wifi_build,
                                        btctl=args.btctl_build, ace=args.ace_build, accel=pair('accel'),
                                        display=pair('display'), metal=args.metal_kit,
                                        everyday_args=args.everyday_args, heartbeat=args.heartbeat_build,
                                        overrides=args.overrides, chrome_launcher=args.chrome_launcher_build,
                                        holder=args.lease_holder, metal_recipes=args.metal_recipes)
            backup = write_manifest(manifest, out)
        except (ProvisionError, OSError, ValueError, KeyError, tarfile.TarError) as e:
            print(f'provision.py: {e}', file=sys.stderr)
            return 2
        print(f'wrote {out} ({args.name})' + (f'; the previous manifest is kept as {backup}' if backup else ''))
        for bid, uid in manifest_final(manifest)['esp_uuids'].items():
            print(f'  esp {bid} {uid}')
        return 0
    for binary, entry in ((args.touch_keyboard_entry, lambda b: agent_component(b, TOUCH_KEYBOARD_PLIST)),
                          (args.pen_session_entry, lambda b: agent_component(b, PEN_SESSION_PLIST,
                                                                             after=('touch-keyboard',),
                                                                             cid='pen-session')),
                          (args.touch_receiver_entry, lambda b: tool_component(b, 'touch-receiver')),
                          (args.contact_probe_entry, lambda b: tool_component(b, 'contact-probe')),
                          (args.chrome_launcher_entry, lambda b: tool_component(b, 'chrome-gpu-launcher',
                                                                                apps_dir='/Applications'))):
        if not binary:
            continue
        try:
            print(json.dumps(entry(binary), indent=2))
        except (ProvisionError, OSError, ValueError, KeyError) as e:
            print(f'provision.py: {e}', file=sys.stderr)
            return 2
        return 0
    for arg, entry in ((args.ace_entry, ace_component), (args.esp_uuids, lambda k: esp_uuids(k, tree=args.esp_tree)),
                       (args.hecate_entry, hecate_component), (args.va_entry, va_component),
                       (args.sched_entry, lambda b: sched_component(b, saver_battery_percent=args.sched_saver_percent))):
        if not arg:
            continue
        try:
            print(json.dumps(entry(arg), indent=2))
        except (ProvisionError, OSError, ValueError, KeyError) as e:
            print(f'provision.py: {e}', file=sys.stderr)
            return 2
        return 0
    try:
        manifest = load_manifest(args.manifest)
        if sum((args.plan, args.check_running, args.stage_sched)) > 1:
            p.error('choose one of --check-running, --plan and --stage-sched')
        if not args.plan:
            access = json.loads(ACCESS.read_text())
            if access.get('on_device') is True and not args.host:
                args.host = access.get('host')   # on the Surface itself the access file names the loopback host
            if not args.host:
                p.error('--host or --plan is required')
            if access.get('host') != args.host:
                raise ProvisionError(f'private/surface-access.json names host {access.get("host")!r}; set it to '
                                     f'{args.host!r} first (every tool follows that file)')
    except (ProvisionError, OSError, ValueError) as e:
        print(f'provision.py: {e}', file=sys.stderr)
        return 2
    if args.plan:
        return plan(manifest)
    target = f'{access["user"]}@{args.host}'
    state_dir = STATE_BASE / f'{args.host}-{access["user"]}'
    if args.check_running:
        prov = Provision(manifest, Host(target, access['sudo_password']), state_dir, access, check_only=True)
        print(f'check {manifest.get("name")} against the running system {target}')
        try:
            return prov.check()
        except ProvisionError as e:
            print(f'provision.py: check stopped: {e}', file=sys.stderr)
            return 1
    state_dir.mkdir(parents=True, exist_ok=True)
    prov = Provision(manifest, Host(target, access['sudo_password'], state_dir / 'commands.jsonl'), state_dir,
                     access, allow_wifi_host=args.allow_wifi_host)
    print(f'provision {manifest.get("name")} on {target} -> {state_dir}')
    try:
        if args.stage_sched:
            prov.stage_sched()
        else:
            prov.run()
    except OwnerReboot as e:
        print(f'owner: reboot ({e}); after it rerun the same command (finished steps are skipped)', file=sys.stderr)
        return 3
    except ProvisionError as e:
        print(f'provision.py: stopped at the step above: {e}; fix it and rerun (finished steps are skipped)',
              file=sys.stderr)
        return 1
    print('Done. Owner, now: ' + ' / '.join(OWNER_AFTER))
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
