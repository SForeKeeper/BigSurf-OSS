#!/usr/bin/env python3
"""Build build/installer-<n>/BigSurf.pkg from the provision manifest (#651 Platform M4a). Run with python3 -I.

  build-installer.py --number N [--manifest M] [--output DIR]

One package carries every BigSurf piece that lives on the system volume (private/platform/provision-manifest.json,
the same manifest tools/provision.py applies over ssh): the payload lands in /Library/BigSurf/Installer/<name>/ and
one postinstall runs what the separate installers do, in the manifest's order:
  pmset; the plain files (heartbeat daemon, display overrides) with install(1) and launchctl bootstrap; the Wi-Fi
  package's own install/bigsurf-wifi-install; bigsurf-bluetooth-install with the bridge binary; BigSurf Ace (aced as
  the LaunchDaemon org.bigsurf.aced, the app's LaunchAgent org.bigsurf.ace loaded for the console user if one is
  logged in, else at the next login; provision.py ace_script, then every file hash read back); the touch user
  agents, keyboard and shell gestures, then the pen session (kind agent: provision.py agent_script, the same way); on-demand tools such as the
  Chrome GPU launcher in /Applications (kind tool: provision.py tool_script, the same way; entries with
  "enabled": false are left out); the scheduler daemon bigsurf-schedd (kind sched: provision.py sched_script,
  the same way: old job booted out and waited for, files, bootstrap, socket wait, hashes read back); /opt trees
  (kind opt: provision.py's opt_payload and opt_script, the same tar, prefix swap, BUILD and binary checks,
  per-user LaunchAgent, config created only when absent and shared directory, with the account resolved on the
  target); the Metal plugin
  placed as tools/stage-metal-plugin.py places it (ditto, root:wheel, go-w, codesign --verify, rename) and its shader
  store and fill daemon from that tool's store_script(); then the AuxKC step is handed to the one-shot LaunchDaemon
  org.bigsurf.installer.finish: postinstall writes the manifest's inert boot-args, and on the restart the daemon
  places both kexts with tools/stage-auxkc.py's own install commands, runs `kmutil load --no-authorization
  --bundle-path`, checks each in the AuxKC with its pinned executable hash, writes the everyday boot-args and
  restarts once more. It deletes its own plist before doing anything, so it never runs twice.
The package asks for a restart (Distribution onConclusion RequireRestart). Owner: double-click it (unsigned:
System Settings > Privacy & Security > Open Anyway), or `sudo installer -pkg BigSurf.pkg -target /`. Logs go to
/Library/Logs/BigSurf/installer.log.

Checks after the build (the build fails on any): `pkgutil --payload-files` lists exactly the payload; `pkgutil
--expand` yields the generated postinstall byte for byte, `sh -n` accepts it and the finisher, and the Distribution
asks for the restart. Nothing is installed anywhere; the package is for the owner's own Surface and is never
distributed (AGENTS.md "Scope and priorities").
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
PROV = runpy.run_path(str(ROOT / 'tools/provision.py'))
AUX = runpy.run_path(str(ROOT / 'tools/stage-auxkc.py'))
MTL = runpy.run_path(str(ROOT / 'tools/stage-metal-plugin.py'))
IDENTIFIER = 'org.bigsurf.installer'
FINISH_LABEL = 'org.bigsurf.installer.finish'
FINISH_PLIST = f'/Library/LaunchDaemons/{FINISH_LABEL}.plist'
LOG = '/Library/Logs/BigSurf/installer.log'
SKIPPED_KINDS = ('probe', 'lease', 'release', 'helper', 'reboot', 'final')   # host-side tooling, not system pieces
q = shlex.quote


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def unwrap_sudo(command):
    """The script inside stage-auxkc.py's sudo_sh() wrapper (postinstall already runs as root)."""
    words = shlex.split(command)
    if words[:6] != ['sudo', '-S', '-p', '', '/bin/sh', '-c'] or len(words) != 7:
        raise ValueError(f'not a sudo_sh command: {command[:60]}')
    return words[6]


def copy_tree(src, dst):
    shutil.copytree(src, dst, symlinks=False, copy_function=shutil.copy2)


class Builder:
    def __init__(self, manifest, number, out, root=ROOT):
        self.m, self.n, self.out, self.root = manifest, number, Path(out), Path(root)
        self.name = f'{manifest["name"]}-installer-{number}'
        self.base = f'/Library/BigSurf/Installer/{self.name}'
        self.payload = self.out / 'root' / self.base.lstrip('/')
        # An entry with "enabled": false (the va and hecate opt trees until their lanes ship) is left out of the
        # package, as provision.py's run, --plan and --check-running skip it.
        self.steps = [c for c in manifest['ordered'] if c.get('enabled') is not False]
        self.by_kind = {}
        for c in self.steps:
            self.by_kind.setdefault(c['kind'], []).append(c)

    def build(self):
        if self.out.exists():
            raise ValueError(f'{self.out} exists; take a new --number')
        problems = [p for c in self.steps for p in PROV['local_checks'](c, self.root)]
        if problems:
            raise ValueError('; '.join(problems))
        self.payload.mkdir(parents=True)
        post = ['#!/bin/sh',
                f'# BigSurf {self.name}: postinstall generated by tools/build-installer.py. Runs as root.',
                'set -eu', 'umask 022', 'PATH=/usr/bin:/bin:/usr/sbin:/sbin', 'export PATH',
                f'D={q(self.base)}', f'LOG={LOG}', 'mkdir -p /Library/Logs/BigSurf', 'exec >>"$LOG" 2>&1',
                "say() { printf '%s %s\\n' \"$(date '+%F %T')\" \"$*\"; }",
                'die() { say "FAILED: $*"; exit 1; }',
                '[ "${3:-/}" = / ] || die "only the running system can be the target (got ${3:-})"',
                f'say "BigSurf {self.name}: postinstall"',
                '(cd "$D" && shasum -a 256 -c payload.sha256 >/dev/null) || die "payload differs from payload.sha256"']
        for c in self.steps:
            if c['kind'] in SKIPPED_KINDS or c['kind'] in ('auxkc', 'boot-args'):
                continue
            post += [f'say "{c["id"]}"'] + getattr(self, 'part_' + c['kind'])(c)
        post += self.part_auxkc_handoff()
        post += ['say "postinstall done; restart to finish"', 'exit 0']
        self.write(self.payload / 'finish.sh', '\n'.join(self.finisher()) + '\n', 0o755)
        self.write(self.payload / f'{FINISH_LABEL}.plist', self.finish_plist(), 0o644)
        self.write_payload_manifest()
        scripts = self.out / 'scripts'
        scripts.mkdir()
        self.postinstall = '\n'.join(post) + '\n'
        self.write(scripts / 'postinstall', self.postinstall, 0o755)
        self.package()
        return self.check()

    # -- parts of the postinstall
    def part_pmset(self, c):
        return ['pmset -a ' + ' '.join(f'{k} {v}' for k, v in c['settings'].items()) + ' || die pmset']

    def part_files(self, c):
        lines, d = [], self.payload / 'files' / c['id']
        d.mkdir(parents=True)
        for i, f in enumerate(c['files']):
            shutil.copy2(self.root / f['src'], d / str(i))
            lines += [f'install -d -o root -g wheel -m 755 {q(f["dest"].rsplit("/", 1)[0])}',
                      f'install -o root -g wheel -m {f["mode"]} "$D/files/{c["id"]}/{i}" {q(f["dest"])}']
        if c.get('launchd'):
            plist = next(f['dest'] for f in c['files'] if f['dest'].endswith(f'/{c["launchd"]}.plist'))
            lines += [f'launchctl bootout system/{c["launchd"]} 2>/dev/null || true',
                      f'launchctl bootstrap system {q(plist)} || die "bootstrap {c["launchd"]}"']
        return lines

    def part_wifi(self, c):
        copy_tree(self.root / c['package'], self.payload / 'wifi/package')
        return ['(cd "$D/wifi/package" && ./install/bigsurf-wifi-install) || die bigsurf-wifi-install']

    def part_bluetooth(self, c):
        d = self.payload / 'bt'
        (d / 'install').mkdir(parents=True)
        shutil.copy2(self.root / c['binary'], d / 'bigsurf-btusb')
        for rel in c['sources']:
            if rel.startswith('install/'):
                shutil.copy2(self.root / c['installer_dir'] / rel[len('install/'):], d / rel)
        return ['"$D/bt/install/bigsurf-bluetooth-install" "$D/bt/bigsurf-btusb" || die bigsurf-bluetooth-install']

    def part_ace(self, c):
        return self.part_user_agent(c, 'ace_script', f'{c["daemon"]} bootstrapped')

    def part_agent(self, c):
        return self.part_user_agent(c, 'agent_script', f'{c["agent"]} loaded for the console user, if any')

    def part_tool(self, c):
        return self.part_user_agent(c, 'tool_script', f'{c.get("app", c["binary"])} signature verified in place')

    def part_sched(self, c):
        return self.part_user_agent(c, 'sched_script', f'{c["daemon"]} bootstrapped')

    def part_user_agent(self, c, script, what):
        d = self.payload / 'files' / c['id']
        d.mkdir(parents=True)
        for i, f in enumerate(c['files']):
            shutil.copy2(self.root / f['src'], d / str(i))
        lines = PROV[script](c, lambda i: f'"$D/files/{c["id"]}/{i}"')
        # Read back what landed (provision.py's readback compares the same hashes over ssh).
        lines += [f'[ "$(shasum -a 256 {q(f["dest"])} | cut -d" " -f1)" = {f["sha256"]} ] || die "{c["id"]}: '
                  f'{f["dest"].rsplit("/", 1)[1]} differs after install"' for f in c['files']]
        return lines + [f'say "{c["id"]}: {c["build"]}, {len(c["files"])} files read back, {what}"']

    def part_opt(self, c):
        """An /opt tree, placed exactly as provision.py's do_opt/opt_script place it: the tar the manifest pins,
        extracted to <prefix>.new owned by root:wheel, its BUILD and binary checked there, the old tree kept as
        <prefix>.old, then the filled LaunchAgent, the config (only when absent) and the shared directory owned by
        the account, and the job loaded when that account's GUI session exists. provision.py fills {user} and
        {home} from its probe; the package resolves them on the target instead: the console user when one is
        logged in, else the first regular account."""
        d = self.payload / 'opt' / c['id']
        d.mkdir(parents=True)
        data = PROV['opt_payload'](c, self.root)
        want = c['tarball_sha256'] if 'tarball' in c else c['tree_sha256']
        got = hashlib.sha256(data).hexdigest()
        if got != want:
            raise ValueError(f'{c["id"]}: the tree tar is {got[:16]}, the manifest pins {want[:16]}')
        (d / 'tree.tar').write_bytes(data)
        a, cfg, shared = c.get('agent'), c.get('config'), c.get('shared_dir')
        if a:
            raw = (self.root / a['template']).read_bytes()
            if hashlib.sha256(raw).hexdigest() != a['template_sha256']:
                raise ValueError(f'{c["id"]}: {a["template"]} differs from the manifest')
            (d / 'agent.plist').write_bytes(raw)      # @HOME@ is filled on the target
        p, new, old = c['prefix'], c['prefix'] + '.new', c['prefix'] + '.old'
        lines = []
        if a or cfg or shared:
            lines += ['ACCOUNT=$(stat -f %Su /dev/console 2>/dev/null || true)',
                      '[ "$ACCOUNT" != root ] || ACCOUNT=$(dscl . -list /Users UniqueID '
                      "| awk '$2 >= 501 && $2 < 600 {print $1; exit}')",
                      f'[ -n "$ACCOUNT" ] || die "{c["id"]}: no account to own its agent, config or shared directory"',
                      'ACCOUNT_HOME=$(dscl . -read "/Users/$ACCOUNT" NFSHomeDirectory | awk \'NR == 1 {print $2}\')',
                      f'[ -n "$ACCOUNT_HOME" ] || die "{c["id"]}: no home directory for $ACCOUNT"']
        if a:   # the user's job stops before the swap, as opt_script's bootout and wait do
            lines += ['BS_CONSOLE=$(stat -f %u /dev/console 2>/dev/null || echo 0)',
                      f'if [ "$BS_CONSOLE" != 0 ]; then launchctl bootout "gui/$BS_CONSOLE/{a["label"]}" '
                      f'2>/dev/null || true; {PROV["gone"]("\"gui/$BS_CONSOLE\"", a["label"])}; fi']
        lines += [f'rm -rf {q(new)}', f'install -d -o root -g wheel -m 755 {q(new)}',
                  f'tar -xof "$D/opt/{c["id"]}/tree.tar" -C {q(new)}', f'chown -R root:wheel {q(new)}']
        if 'build_file' in c:
            lines.append(f'test "$(cat {q(new + "/BUILD")})" = {q(c["build_file"])} '
                         f'|| die "{c["id"]}: BUILD differs from the manifest"')
        lines += [f'test "$(shasum -a 256 {q(new + "/" + c["binary"])} | cut -c1-64)" = {c["binary_sha256"]} '
                  f'|| die "{c["id"]}: {c["binary"]} differs from the manifest"',
                  f'rm -rf {q(old)}', f'[ ! -e {q(p)} ] || mv {q(p)} {q(old)}', f'mv {q(new)} {q(p)}']

        def under_home(fmt):
            """The path with {home} as the shell's $ACCOUNT_HOME, and its parent directories outermost first."""
            rel = fmt.split('{home}/', 1)[1]
            parts = rel.split('/')[:-1]
            return ('"$ACCOUNT_HOME"/' + rel, ['"$ACCOUNT_HOME"/' + '/'.join(parts[:i])
                                              for i in range(1, len(parts) + 1)])
        if a:
            agent_dest, dirs = under_home(a['dest'])
            lines += [f'[ -d {x} ] || install -d -o "$ACCOUNT" -m 755 {x}' for x in dirs]
            lines += [f'sed "s|@HOME@|$ACCOUNT_HOME|g" "$D/opt/{c["id"]}/agent.plist" > {agent_dest}.tmp',
                      f'install -o "$ACCOUNT" -m 644 {agent_dest}.tmp {agent_dest}', f'rm -f {agent_dest}.tmp',
                      f'plutil -lint {agent_dest} || die "{a["label"]}: agent plist"']
        if cfg:
            config_dest, dirs = under_home(cfg['dest'])
            lines += [f'[ -d {x} ] || install -d -o "$ACCOUNT" -m 755 {x}' for x in dirs]
            lines.append(f'[ -f {config_dest} ] || install -o "$ACCOUNT" -m 644 {q(p + "/" + cfg["from"])} '
                         f'{config_dest}')
        if shared:
            lines += [f'install -d -m 755 {q(shared)}', f'chown "$ACCOUNT" {q(shared)}']
        if a:
            lines.append(f'! launchctl print "gui/$BS_CONSOLE" >/dev/null 2>&1 '
                         f'|| launchctl bootstrap "gui/$BS_CONSOLE" {agent_dest}')
        # Read back what landed (provision.py's do_opt compares the same hashes and owners over ssh).
        lines += [f'[ "$(shasum -a 256 {q(p + "/" + c["binary"])} | cut -d" " -f1)" = {c["binary_sha256"]} ] '
                  f'|| die "{c["id"]}: {c["binary"]} differs after install"',
                  f'[ "$(stat -f %Su:%Sg {q(p)})" = root:wheel ] || die "{c["id"]}: {p} is not root:wheel"']
        what = f'{c["prefix"]}'
        if a:
            what += f', job {a["label"]}'
        if cfg:
            what += f', config {cfg["dest"].split("{home}/", 1)[1]}'
        return lines + [f'say "{c["id"]}: {c.get("build_file", c["binary"])}, {what}"']

    def part_metal(self, c):
        kit, manifest = MTL['verify'](self.root / c['kit'])
        d = self.payload / 'metal'
        d.mkdir()
        copy_tree(kit / MTL['BUNDLE'], d / MTL['BUNDLE'])
        target, new = MTL['TARGET'], MTL['TARGET'] + '.new'
        backup = f'{MTL["BACKUPS"]}/{self.name}'
        lines = [  # tools/stage-metal-plugin.py operate(): prepare and place
            f'rm -rf {q(new)}; mkdir -p {q(MTL["BACKUPS"])} /Library/GPUBundles',
            f'ditto "$D/metal/{MTL["BUNDLE"]}" {q(new)}; chown -R root:wheel {q(new)}; chmod -R go-w {q(new)}',
            f'test -z "$(find {q(new)} \\( ! -user root -o ! -group wheel -o -perm -022 \\) -print -quit)" '
            '|| die "plugin copy has a wrong owner or mode"',
            f'codesign --verify --strict --deep {q(new)} || die "plugin signature"',
            f'if [ -e {q(target)} ]; then rm -rf {q(backup)}; mkdir -p {q(backup)}; mv {q(target)} {q(backup)}/; fi',
            f'mv {q(new)} {q(target)}']
        if manifest.get('daemon'):
            shutil.copy2(kit / manifest['daemon']['plist'], d / manifest['daemon']['plist'])
            store = MTL['store_script'](f'{self.base}/metal/{manifest["daemon"]["plist"]}', manifest['daemon']['sha256'])
            lines.append(f'( {store} ) || die "shader store and fill daemon"')
        return lines

    def auxkc_parts(self):
        """Per AuxKC component: (component, place script, load script) from stage-auxkc.py's install_commands."""
        if hasattr(self, '_parts'):
            return self._parts
        parts = self._parts = []
        for c in self.by_kind.get('auxkc', []):
            AUX['select_profile'](c['profile'])
            kit, manifest = AUX['verify_kit'](self.root / c['kit'])
            dest = self.payload / 'auxkc' / manifest['name']
            dest.mkdir(parents=True)
            copy_tree(kit / c['bundle'], dest / c['bundle'])
            cmds = AUX['install_commands'](manifest['name'], f'{self.name}-{c["profile"]}', no_authorization=True)
            staged = f'{AUX["STAGING"]}/{manifest["name"]}'
            place = unwrap_sudo(cmds['place'][0]).replace(staged, f'{self.base}/auxkc/{manifest["name"]}')
            load = unwrap_sudo(cmds['load'][0])
            if AUX['STAGING'] in place:
                raise ValueError('stage-auxkc place script still names its staging directory')
            parts.append((c, place, load))
        return parts

    def boot_args(self, inert):
        values = [c['value'] for c in self.by_kind.get('boot-args', []) if (PROV['FB_ARM'] in c['value']) != inert]
        if len(values) != 1:
            raise ValueError(f'the manifest needs exactly one {"inert" if inert else "everyday"} boot-args step')
        return values[0]

    def in_place_test(self, parts):
        tests = []
        for c, _, _ in parts:
            exe = f'/Library/Extensions/{c["bundle"]}/Contents/MacOS/{c["executable"]}'
            tests.append(f'[ "$(shasum -a 256 {q(exe)} 2>/dev/null | cut -d" " -f1)" = {c["installed_sha256"]} ] && '
                         f'kmutil inspect -a x86_64 -A {AUX["AUX_KC"]} 2>/dev/null | grep -qF {q(c["bundle_id"])}')
        return ' && '.join(tests) or 'true'

    def part_auxkc_handoff(self):
        parts = self.auxkc_parts()
        self.write(self.payload / 'boot-args.everyday', self.boot_args(False) + '\n', 0o644)
        self.write(self.payload / 'boot-args.inert', self.boot_args(True) + '\n', 0o644)
        return ['say "auxkc"',
                f'if {self.in_place_test(parts)}; then',
                '  say "AuxKC kexts already in place; everyday boot-args"',
                '  nvram boot-args="$(cat "$D/boot-args.everyday")"',
                'else',
                '  say "AuxKC step after the restart: inert boot-args, finisher armed"',
                '  nvram boot-args="$(cat "$D/boot-args.inert")"',
                f'  install -o root -g wheel -m 644 "$D/{FINISH_LABEL}.plist" {FINISH_PLIST}',
                'fi']

    def finisher(self):
        lines = ['#!/bin/sh',
                 f'# BigSurf {self.name}: one-shot AuxKC step at the first boot after the package (LaunchDaemon '
                 f'{FINISH_LABEL}). Generated by tools/build-installer.py.',
                 'set -u', 'umask 022', 'PATH=/usr/bin:/bin:/usr/sbin:/sbin', 'export PATH',
                 f'D={q(self.base)}', f'exec >>{LOG} 2>&1',
                 "say() { printf '%s %s\\n' \"$(date '+%F %T')\" \"$*\"; }",
                 f'rm -f {FINISH_PLIST}   # one shot: never runs again, whatever happens below',
                 'everyday() { nvram boot-args="$(cat "$D/boot-args.everyday")"; say "everyday boot-args written"; }',
                 f'case " $(sysctl -n kern.bootargs) " in *" {PROV["FB_ARM"]} "*)',
                 '  say "finish: not the inert boot; AuxKC step not run"; everyday; exit 1;; esac',
                 '# tools/stage-auxkc.py AUX-NO-CONFIG-READER and AUX-NO-XE-STAGE: wait until no kext tool runs and',
                 '# BigSurfXe is not running, gated, quarantined, suspending or resuming, at most 10 minutes.',
                 'i=0',
                 'while :; do',
                 '  busy=0',
                 '  for p in ' + ' '.join(AUX['CONFIG_READERS'][:6]) + '; do pgrep -x "$p" >/dev/null && busy=1; done',
                 '  st=$(ioreg -r -c BigSurfXe -d 1 | sed -n \'s/.*"BigSurfXeState" = "\\([^"]*\\)".*/\\1/p\' | head -1)',
                 '  case "$st" in ' + '|'.join(f'{kind}*' for kind in AUX['XE_BUSY']) + ') busy=1;; esac',
                 '  [ "$busy" = 0 ] && [ "$i" -ge 6 ] && break',
                 '  i=$((i + 1)); [ "$i" -lt 120 ] || { say "finish: still busy (BigSurfXe ${st:-none})"; everyday; exit 1; }',
                 '  sleep 5',
                 'done',
                 'ok=1']
        for c, place, load in self.auxkc_parts():
            exe = f'/Library/Extensions/{c["bundle"]}/Contents/MacOS/{c["executable"]}'
            lines += [f'say "finish: {c["bundle_id"]}"',
                      f'if /bin/sh -c {q(place)}; then',
                      f'  out=$({load}); say "kmutil load: $out"',
                      f'  if kmutil inspect -a x86_64 -A {AUX["AUX_KC"]} 2>/dev/null | grep -qF {q(c["bundle_id"])} && '
                      f'[ "$(shasum -a 256 {q(exe)} | cut -d" " -f1)" = {c["installed_sha256"]} ]; then',
                      f'    say "finish: {c["bundle_id"]} in the AuxKC"',
                      f'  else ok=0; say "finish: {c["bundle_id"]} NOT in the AuxKC or executable differs"; fi',
                      f'else ok=0; say "finish: placing {c["bundle"]} failed"; fi']
        lines += ['everyday',
                  'if [ "$ok" = 1 ]; then say "finish: done; restarting"; touch "$D/finished"; sync; shutdown -r now',
                  'else say "finish: AuxKC step failed; nothing of ours loads from the AuxKC"; exit 1; fi']
        return lines

    def finish_plist(self):
        import plistlib
        return plistlib.dumps({'Label': FINISH_LABEL, 'ProgramArguments': ['/bin/sh', f'{self.base}/finish.sh'],
                               'RunAtLoad': True, 'LaunchOnlyOnce': True}).decode()

    # -- package
    def write(self, path, text, mode):
        Path(path).write_text(text)
        Path(path).chmod(mode)

    def write_payload_manifest(self):
        lines = []
        for p in sorted(self.payload.rglob('*')):
            if p.is_file() and p.name != 'payload.sha256':
                lines.append(f'{sha(p)}  {p.relative_to(self.payload).as_posix()}')
        (self.payload / 'payload.sha256').write_text('\n'.join(lines) + '\n')

    def package(self):
        component = self.out / 'BigSurf-component.pkg'
        # Extended attributes would ride along as ._ AppleDouble entries; quarantine and the like are removable.
        subprocess.run(['xattr', '-cr', self.out / 'root'], check=True, capture_output=True)
        env = {**os.environ, 'COPYFILE_DISABLE': '1'}
        subprocess.run(['pkgbuild', '--root', self.out / 'root', '--scripts', self.out / 'scripts', '--identifier',
                        IDENTIFIER, '--version', str(self.n), '--install-location', '/', '--ownership', 'recommended',
                        component], check=True, capture_output=True, env=env)
        (self.out / 'Distribution').write_text(f'''<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>BigSurf</title>
    <options customize="never" require-scripts="true" hostArchitectures="x86_64" rootVolumeOnly="true"/>
    <domains enable_anywhere="false" enable_currentUserHome="false" enable_localSystem="true"/>
    <choices-outline><line choice="{IDENTIFIER}"/></choices-outline>
    <choice id="{IDENTIFIER}" visible="false" title="BigSurf"><pkg-ref id="{IDENTIFIER}"/></choice>
    <pkg-ref id="{IDENTIFIER}" version="{self.n}" onConclusion="RequireRestart">BigSurf-component.pkg</pkg-ref>
</installer-gui-script>
''')
        subprocess.run(['productbuild', '--distribution', self.out / 'Distribution', '--package-path', self.out,
                        self.out / 'BigSurf.pkg'], check=True, capture_output=True)

    def check(self):
        pkg = self.out / 'BigSurf.pkg'
        listed = subprocess.run(['pkgutil', '--payload-files', pkg], check=True, capture_output=True, text=True).stdout
        listed = {l.strip().removeprefix('./') for l in listed.splitlines() if l.strip() not in ('', '.')}
        want = {p.relative_to(self.out / 'root').as_posix() for p in (self.out / 'root').rglob('*')}

        def apple_double(path):   # com.apple.provenance cannot be cleared on the build host; installer turns these
            head, _, base = path.rpartition('/')   # back into extended attributes, never into files
            return base.startswith('._') and (f'{head}/{base[2:]}' if head else base[2:]) in want
        listed = {l for l in listed if not apple_double(l)}
        if listed != want:
            raise ValueError(f'payload listing differs: missing {sorted(want - listed)[:5]}, extra {sorted(listed - want)[:5]}')
        expanded = self.out / 'expanded'
        subprocess.run(['pkgutil', '--expand', pkg, expanded], check=True, capture_output=True)
        post = expanded / 'BigSurf-component.pkg/Scripts/postinstall'
        if not post.is_file() or post.read_text() != self.postinstall:
            raise ValueError('expanded postinstall differs from the generated one')
        for script in (post, self.payload / 'finish.sh'):
            r = subprocess.run(['/bin/sh', '-n', script], capture_output=True, text=True)
            if r.returncode:
                raise ValueError(f'{script.name} does not parse: {r.stderr.strip()}')
        if 'onConclusion="RequireRestart"' not in (expanded / 'Distribution').read_text():
            raise ValueError('expanded Distribution does not ask for the restart')
        shutil.rmtree(expanded)
        result = {'schema': 1, 'tool': 'tools/build-installer.py', 'name': self.name, 'number': self.n,
                  'manifest': self.m.get('name'), 'pkg_sha256': sha(pkg), 'payload_files': len(want),
                  'components': [c['id'] for c in self.steps if c['kind'] not in SKIPPED_KINDS],
                  'checks': ['payload-files', 'expand-postinstall', 'sh-n', 'require-restart']}
        (self.out / 'build.json').write_text(json.dumps(result, indent=2) + '\n')
        return result


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--manifest', type=Path, default=PROV['MANIFEST'])
    p.add_argument('--number', type=int, required=True)
    p.add_argument('--output', type=Path)
    args = p.parse_args(argv)
    try:
        manifest = PROV['load_manifest'](args.manifest)
        result = Builder(manifest, args.number, args.output or ROOT / f'build/installer-{args.number}').build()
    except (ValueError, OSError, subprocess.CalledProcessError, PROV['ProvisionError'], AUX['AuxError']) as e:
        print(f'build-installer.py: {e}', file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
