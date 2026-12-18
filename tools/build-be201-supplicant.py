#!/usr/bin/env python3
"""Build the pinned userspace supplicant locally for an explicit architecture.

Downloads a release independently of refs; refs supplies read-only Git blob
identities. Never installs a service, accesses a radio or executes refs code.
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parent.parent
COMMIT = '831364bf02710ad09c2f27d3efa92abeeb5634c0'
ARCHIVE_SHA256 = '08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6'
URL = 'https://w1.fi/releases/wpa_supplicant-2.12.tar.gz'
MINIMUM_MACOS = '26.0'


def digest(data):
    return hashlib.sha256(data).hexdigest()


# Long-lived broker (bigsurf-wifid): sources copied into service-source and
# hash-recorded as service_inputs, plus the two pinned upstream wpa_ctrl units.
SERVICE_UNITS = ('ServiceConfig.c', 'ProfileStore.c', 'ServiceRuntime.c', 'NetworkConfig.c', 'servicemain.c',
                 'DriverConnection.c', 'ServiceSupervisor.c', 'SupplicantControl.c', 'ControlPolicy.c',
                 'ControlServer.c', 'BrokerExecutor.c', 'BrokerDaemon.c', 'BrokerProduction.c')
SERVICE_FILES = SERVICE_UNITS + (
    'ServiceConfig.h', 'ProfileStore.h', 'ServiceRuntime.h', 'NetworkConfig.h', 'DriverConnection.h',
    'MlScanInfo.h', 'ServiceSupervisor.h', 'SupplicantControl.h', 'ControlPolicy.h', 'ControlProtocol.h', 'ControlServer.h',
    'BrokerExecutor.h', 'BrokerDaemon.h', 'BrokerLog.h', 'org.bigsurf.wifi.plist')
# Unprivileged CLI client (bigsurf-wifi); shares ControlProtocol/ControlPolicy
# with the broker and is hash-recorded with the service inputs.
CLIENT_UNITS = ('ControlClient.c', 'wificlient.c', 'ControlPolicy.c', 'ServiceConfig.c')
CLIENT_FILES = ('ControlClient.c', 'ControlClient.h', 'WifiCli.h', 'wificlient.c')
# Installer template (manifest embedded at build time) and uninstaller.
INSTALL_FILES = ('install/bigsurf-wifi-install.in', 'install/bigsurf-wifi-uninstall',
                 'install/org.bigsurf.wifi.newsyslog.conf')
SERVICE_UPSTREAM_UNITS = ('src/common/wpa_ctrl.c', 'src/utils/os_unix.c')
# Same flags as the SupplicantControl tests; the client directory is only used
# for relative client paths, which the adapter never passes.
SERVICE_UPSTREAM_DEFINES = ('-D_DARWIN_C_SOURCE', '-DCONFIG_CTRL_IFACE', '-DCONFIG_CTRL_IFACE_UNIX',
                            '-DCONFIG_CTRL_IFACE_CLIENT_DIR="/var/empty"')


def stage(archive, output):
    if digest(archive) != ARCHIVE_SHA256:
        raise ValueError('Release archive checksum mismatch')
    rows = subprocess.check_output(['git', '-C', str(ROOT/'refs/hostap'), 'ls-tree', '-r', COMMIT], text=True)
    expected = {r.split('\t')[1]: r.split()[2] for r in rows.splitlines() if r.split()[1] == 'blob'}
    selected = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode='r:gz') as source:
        for entry in source:
            parts = PurePosixPath(entry.name).parts
            if parts[0] != 'wpa_supplicant-2.12' or '..' in parts or entry.name.startswith('/'):
                raise ValueError('Unsafe release path')
            if entry.isdir():
                continue
            path = str(PurePosixPath(*parts[1:]))
            # Generated documentation is absent from Git and never used to build.
            if '/doc/' in path:
                continue
            if not entry.isfile() or entry.size > 8*1024*1024 or path in selected:
                raise ValueError('Unexpected release member: '+path)
            data = source.extractfile(entry).read()
            blob = hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
            if blob != expected.get(path):
                raise ValueError('Release differs from pinned Git source: '+path)
            selected[path] = data
    output.mkdir(parents=True, exist_ok=False)
    for path, data in selected.items():
        destination = output/path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    return {path: digest(data) for path, data in sorted(selected.items())}


def static_crypto(build, arch):
    manifest = json.loads((build/'build.json').read_text())
    if manifest['architecture'] != arch or manifest['linkage'] != 'static':
        raise SystemExit('Crypto architecture or linkage differs from requested target')
    if not manifest['version'].startswith('OpenSSL 3.5.'):
        raise SystemExit('This build requires OpenSSL 3.5 LTS')
    prefix = (build/'prefix').resolve()
    required = {'lib/libcrypto.a', 'lib/libssl.a', 'include/openssl/opensslv.h', 'LICENSE.txt'}
    if not required.issubset(manifest['files']):
        raise SystemExit('Incomplete static crypto manifest')
    for relative, expected in manifest['files'].items():
        file = (prefix/relative).resolve()
        if prefix not in file.parents or not file.is_file() or digest(file.read_bytes()) != expected:
            raise SystemExit('Crypto file differs from build manifest: '+relative)
    if list((prefix/'lib').glob('*.dylib')):
        raise SystemExit('Static crypto prefix contains dynamic libraries')
    return prefix, manifest


def stage_ml_beacon_protection(source):
    # Hostap exposes beacon protection as a device-wide flag. BigSurf enables
    # BIGTK only for MLD associations, selected in sme.c before RSN config.
    path = source/'wpa_supplicant/wpas_glue.c'
    text = path.read_text()
    anchor = 'conf.beacon_prot = ssid->beacon_prot;'
    if text.count(anchor) != 1:
        raise SystemExit('Unexpected pinned beacon protection configuration')
    path.write_text(text.replace(anchor, 'conf.beacon_prot = ssid->beacon_prot && wpa_s->valid_links;'))
    return path


def stage_credentials(source):
    """Register our external store in an independently verified hostap tree."""
    changed = []
    for name in ('SecretStore.c', 'SecretStore.h', 'ext_password_bigsurf.c', 'credentialctl.c'):
        path = source/'src/utils'/name
        path.write_bytes((ROOT/'userspace/BigSurfSupplicant'/name).read_bytes())
        changed.append(path)
    for path, old, new in (
        (source/'src/utils/ext_password.c',
         'static const struct ext_password_backend *backends[] = {',
         'extern const struct ext_password_backend ext_password_bigsurf;\n'
         'static const struct ext_password_backend *backends[] = {\n\t&ext_password_bigsurf,'),
        (source/'wpa_supplicant/Makefile', 'ifdef CONFIG_EXT_PASSWORD_TEST\nOBJS +=',
         'ifdef CONFIG_EXT_PASSWORD_BIGSURF\nOBJS += ../src/utils/ext_password_bigsurf.o ../src/utils/SecretStore.o\n'
         'NEED_EXT_PASSWORD=y\nendif\n\nifdef CONFIG_EXT_PASSWORD_TEST\nOBJS +=')):
        text = path.read_text()
        if text.count(old) != 1:
            raise SystemExit('Unexpected external password registration anchor')
        path.write_text(text.replace(old, new)); changed.append(path)
    # Upstream 2.12's SME reads ext_psk, but H2E PT preparation only consults
    # inline passwords. Resolve a temporary external value without putting it
    # into wpa_ssid/config; invalidate cached PT even when lookup fails.
    path = source/'wpa_supplicant/wpa_supplicant.c'
    text = path.read_text()
    start = text.index('void wpa_s_setup_sae_pt(')
    end = text.index('\n\nvoid wpa_s_clear_sae_rejected(', start)
    function = text[start:end]
    replacements = (
        ('\tconst char *password;', '\tconst char *password;\n\tchar *external_password = NULL;'),
        ('\t\tpassword = ssid->passphrase;',
         '\t\tpassword = ssid->passphrase;\n'
         '\tif (!password && ssid->ext_psk) {\n'
         '\t\tstruct wpabuf *pw = ext_password_get(wpa_s->ext_pw, ssid->ext_psk);\n'
         '\t\tif (pw) external_password = dup_binstr(wpabuf_head(pw), wpabuf_len(pw));\n'
         '\t\text_password_free(pw);\n'
         '\t\tpassword = external_password;\n'
         '\t\tsae_deinit_pt(ssid->pt);\n\t\tssid->pt = NULL;\n\t}'),
        ('#endif /* CONFIG_SAE */', 'out:\n\tstr_clear_free(external_password);\n#endif /* CONFIG_SAE */'))
    for old, new in replacements:
        if function.count(old) != 1:
            raise SystemExit('Unexpected external SAE PT source anchor')
        function = function.replace(old, new)
    if function.count('return;') != 3:
        raise SystemExit('Unexpected SAE PT cleanup exits')
    function = function.replace('return;', 'goto out;')
    path.write_text(text[:start]+function+text[end:]); changed.append(path)
    path = source/'wpa_supplicant/sme.c'; text = path.read_text()
    old = 'if (use_pt && !ssid->pt)'
    if text.count(old) != 1:
        raise SystemExit('Unexpected SAE commit PT source anchor')
    path.write_text(text.replace(old, 'if (use_pt && (!ssid->pt || ssid->ext_psk))'))
    changed.append(path)
    # 802.1X (#93): the EAP-TLS PKCS#12 passphrase stays in the credential
    # store like every other secret. Upstream resolves ext: only for password
    # and psk; resolve private_key_passwd="ext:NAME" for the one synchronous
    # TLS setup that reads it, and clear the copy straight after.
    path = source/'src/eap_peer/eap_tls_common.c'; text = path.read_text()
    for old, new in (
        ('#include "eap_tls_common.h"\n',
         '#include "eap_tls_common.h"\n#include "utils/ext_password.h"\n'),
        ('\tif (eap_tls_init_connection(sm, data, config, &params) < 0)\n\t\treturn -1;\n',
         '\tchar *external_passwd = NULL;\n'
         '\tif (params.private_key_passwd && os_strncmp(params.private_key_passwd, "ext:", 4) == 0) {\n'
         '\t\tstruct wpabuf *pw = ext_password_get(sm->ext_pw, params.private_key_passwd + 4);\n'
         '\t\tif (pw)\n\t\t\texternal_passwd = dup_binstr(wpabuf_head(pw), wpabuf_len(pw));\n'
         '\t\text_password_free(pw);\n'
         '\t\tif (!external_passwd) {\n'
         '\t\t\twpa_printf(MSG_INFO, "TLS: private key passphrase unavailable");\n'
         '\t\t\treturn -1;\n\t\t}\n'
         '\t\tparams.private_key_passwd = external_passwd;\n\t}\n'
         '\tint init_result = eap_tls_init_connection(sm, data, config, &params);\n'
         '\tstr_clear_free(external_passwd);\n'
         '\tif (init_result < 0)\n\t\treturn -1;\n')):
        if text.count(old) != 1:
            raise SystemExit('Unexpected EAP TLS passphrase anchor')
        text = text.replace(old, new)
    path.write_text(text); changed.append(path)
    return changed


# Darwin limits a Unix datagram to the sender's SO_SNDBUF, which defaults to
# net.local.dgram.maxdgram (2048). Upstream 2.12 never raises it on its control
# sockets, so replies/events over 2048 bytes fail in sendto with EMSGSIZE and
# the broker's request times out. The 16 KiB send buffer covers a complete
# BSS reply (including up to 8 KiB of hex-encoded IEs), events and the
# 8192-byte CTRL_IFACE_MAX_LEN request bound with headroom. Control-socket
# creation fails closed if the kernel refuses or lowers the value.
CONTROL_SEND_BUFFER = 16384


def stage_control_socket(source):
    """Raise SO_SNDBUF on the per-interface and global control sockets."""
    path = source/'wpa_supplicant/ctrl_iface_unix.c'
    text = path.read_text()
    block = ('\t{\n\t\tint sndbuf = %d, actual = 0;\n\t\tsocklen_t optlen = sizeof(actual);\n'
             '\t\tif (setsockopt(priv->sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0 ||\n'
             '\t\t    getsockopt(priv->sock, SOL_SOCKET, SO_SNDBUF, &actual, &optlen) < 0 ||\n'
             '\t\t    actual < sndbuf) {\n'
             '\t\t\twpa_printf(MSG_ERROR, "ctrl_iface SO_SNDBUF(%%d): %%s", sndbuf, strerror(errno));\n'
             '\t\t\tgoto fail;\n\t\t}\n\t}\n\n') % CONTROL_SEND_BUFFER
    # Immediately after socket(): no name is bound yet, so the existing
    # failure path closes only the descriptor (fname is still NULL).
    anchor = ('\tpriv->sock = socket(PF_UNIX, SOCK_DGRAM, 0);\n\tif (priv->sock < 0) {\n'
              '\t\twpa_printf(MSG_ERROR, "socket(PF_UNIX): %s", strerror(errno));\n\t\tgoto fail;\n\t}\n')
    if text.count(anchor) != 2:
        raise SystemExit('Unexpected control socket creation anchors')
    text = text.replace(anchor, anchor+'\n'+block.rstrip('\n')+'\n')
    if text.count('SO_SNDBUF, &sndbuf, sizeof(sndbuf)') != 2:
        raise SystemExit('Control socket send-buffer adaptation not applied exactly twice')
    path.write_text(text)
    # A single maximum-sized RX frame needs over 8 KiB once hex-encoded
    # with the BSS fields. Keep the upstream limit for other commands.
    control = source/'wpa_supplicant/ctrl_iface.c'
    text = control.read_text()
    anchor = 'const int reply_size = 4096;'
    if text.count(anchor) != 1:
        raise SystemExit('Unexpected BSS control reply allocation')
    control.write_text(text.replace(anchor, 'const int reply_size = os_strncmp(buf, "BSS ", 4) == 0 ? 12288 : 4096;'))
    return [path, control]


def stage_installer(output, package, service):
    """Ship the uninstaller and an installer whose embedded manifest names the
    SHA-256 of every other package file. Returns that manifest."""
    install = package/'install'; install.mkdir()
    uninstaller = install/'bigsurf-wifi-uninstall'
    shutil.copyfile(service/'install/bigsurf-wifi-uninstall', uninstaller)
    uninstaller.chmod(0o755)
    listed = {str(p.relative_to(package)): digest(p.read_bytes())
              for p in sorted(package.rglob('*')) if p.is_file() or p.is_symlink()}
    if any((package/p).is_symlink() or not re.fullmatch(r'[A-Za-z0-9._/_-]+', p) for p in listed):
        raise SystemExit('Package contains a link or an unsupported file name')
    template = (service/'install/bigsurf-wifi-install.in').read_text()
    if template.count('@MANIFEST@') != 1 or template.count('@BUILD@') != 1:
        raise SystemExit('Unexpected installer template placeholders')
    build = output.name+' tool '+digest(Path(__file__).read_bytes())[:12]
    if not re.fullmatch(r'[A-Za-z0-9._ -]+', build):
        raise SystemExit('Build label must be plain text: '+build)
    text = template.replace('@MANIFEST@', '\n'.join(h+'  '+p for p, h in sorted(listed.items())))
    text = text.replace('@BUILD@', build)
    installer = install/'bigsurf-wifi-install'
    installer.write_text(text); installer.chmod(0o755)
    for script in (installer, uninstaller):
        subprocess.run(['/bin/sh', '-n', str(script)], check=True)
    return listed


def ui_package(build):
    """Verified output of tools/build-be201-wifi-ui.py: built by the current tool
    from the current sources, every package file matching its manifest."""
    manifest = json.loads((build/'build.json').read_text())
    tool = ROOT/'tools/build-be201-wifi-ui.py'
    if manifest.get('tool_sha256') != digest(tool.read_bytes()):
        raise SystemExit('UI build was made by a different build-be201-wifi-ui.py revision')
    for relative, expected in manifest['inputs'].items():
        if digest((ROOT/relative).read_bytes()) != expected:
            raise SystemExit('UI build is stale: '+relative)
    files = manifest['package_files']
    if not files or any(not (p.startswith('ui/BigSurfWiFi.app/') or p == 'launchd/org.bigsurf.wifi.ui.plist') for p in files):
        raise SystemExit('UI package has an unexpected inventory')
    for relative, expected in files.items():
        path = build/'package'/relative
        if path.is_symlink() or digest(path.read_bytes()) != expected:
            raise SystemExit('UI package file differs from its manifest: '+relative)
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--archive', type=Path)
    parser.add_argument('--driver', choices=('none','bigsurf'), default='none')
    parser.add_argument('--openssl', type=Path, default=Path('/opt/homebrew/opt/openssl@3.5'))
    parser.add_argument('--openssl-static-build', type=Path,
                        help='Verified output of build-be201-crypto.py; avoids external dylib dependencies')
    parser.add_argument('--arch', choices=('arm64','x86_64'), default=platform.machine())
    parser.add_argument('--ui-build', type=Path,
                        help='Verified output of build-be201-wifi-ui.py to ship (and install) the menu-bar app')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT/'refs' or ROOT/'refs' in output.parents:
        raise SystemExit('Build output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh build output')
    ui_manifest = None
    if args.ui_build:
        if args.driver != 'bigsurf' or not args.openssl_static_build:
            raise SystemExit('--ui-build needs --driver bigsurf and --openssl-static-build (the installed package)')
        ui_manifest = ui_package(args.ui_build.resolve())
        if ui_manifest['architecture'] != args.arch:
            raise SystemExit('UI build architecture differs')
    crypto_manifest = None
    if args.openssl_static_build:
        args.openssl, crypto_manifest = static_crypto(args.openssl_static_build, args.arch)
        version = crypto_manifest['version']
    else:
        version = subprocess.check_output([str(args.openssl/'bin/openssl'), 'version'], text=True).strip()
    if not version.startswith('OpenSSL 3.5.'):
        raise SystemExit('This build requires OpenSSL 3.5 LTS')
    archive = args.archive.read_bytes() if args.archive else urllib.request.urlopen(URL, timeout=60).read()
    sources = stage(archive, output/'source')
    adaptations = {}
    if args.driver == 'bigsurf':
        owned = ROOT/'userspace/BigSurfSupplicant'
        destination=output/'source/src/l2_packet/l2_packet_bigsurf.c'
        destination.write_bytes((owned/'l2_packet_bigsurf.c').read_bytes())
        adaptations[str(destination.relative_to(output))]=digest(destination.read_bytes())
        for name in ('driver_bigsurf.c','DriverConnection.c','DriverConnection.h','MlScanInfo.h'):
            destination=output/'source/src/drivers'/name
            destination.write_bytes((owned/name).read_bytes())
            adaptations[str(destination.relative_to(output))]=digest(destination.read_bytes())
        destination=output/'source/src/drivers/SupplicantABI.h'
        destination.write_bytes((ROOT/'kexts/BigSurfWiFi/src/SupplicantABI.h').read_bytes())
        adaptations[str(destination.relative_to(output))]=digest(destination.read_bytes())
        registry=output/'source/src/drivers/drivers.c'
        text=registry.read_text()
        marker='const struct wpa_driver_ops *const wpa_drivers[] =\n{'
        if text.count(marker)!=1:raise SystemExit('Unexpected pinned driver registry')
        text=text.replace(marker,'extern const struct wpa_driver_ops wpa_driver_bigsurf_ops;\n\n'+marker+'\n\t&wpa_driver_bigsurf_ops,')
        registry.write_text(text);adaptations[str(registry.relative_to(output))]=digest(registry.read_bytes())
        makefile=output/'source/wpa_supplicant/Makefile'
        text=makefile.read_text();marker='_OBJS_VAR := OBJS\ninclude ../src/objs.mk'
        if text.count(marker)!=1:raise SystemExit('Unexpected pinned object rule')
        text=text.replace(marker,'OBJS += ../src/drivers/driver_bigsurf.o ../src/drivers/DriverConnection.o\nLIBS += -framework IOKit -framework CoreFoundation\n'+marker)
        makefile.write_text(text);adaptations[str(makefile.relative_to(output))]=digest(makefile.read_bytes())
    for path in stage_control_socket(output/'source'):
        adaptations[str(path.relative_to(output))]=digest(path.read_bytes())
    config = (ROOT/'userspace/BigSurfSupplicant/host.config').read_text()
    if args.driver=='bigsurf':
        for path in [stage_ml_beacon_protection(output/'source'), *stage_credentials(output/'source')]:
            adaptations[str(path.relative_to(output))]=digest(path.read_bytes())
        config=config.replace('CONFIG_L2_PACKET=none','CONFIG_L2_PACKET=bigsurf')+'\nNEED_SME=y\nCONFIG_EXT_PASSWORD_BIGSURF=y\n'
    (output/'source/wpa_supplicant/.config').write_text(config)
    env = dict(os.environ,TMPDIR=str(output))
    # A restricted explicit target set: no install, recursive cleanup or service generation.
    target_flags = '-arch '+args.arch+' -mmacosx-version-min='+MINIMUM_MACOS
    command = ['make', '-j4', 'wpa_supplicant', 'wpa_cli', 'CC=clang '+target_flags,
               'EXTRA_CFLAGS=-Werror=unguarded-availability-new -I'+str(args.openssl/'include'),
               'LDFLAGS='+target_flags+' -L'+str(args.openssl/'lib')]
    with (output/'build.log').open('w') as log:
        subprocess.run(command, cwd=output/'source/wpa_supplicant', env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    binary = output/'source/wpa_supplicant/wpa_supplicant'
    dependencies = {}
    load_commands = {}
    crypto_symbols_defined = []
    for name in ('wpa_supplicant', 'wpa_cli'):
        path = binary.parent/name
        subprocess.run(['lipo', str(path), '-verify_arch', args.arch], check=True)
        load_commands[name] = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(path)], text=True)
        if not re.search(r'^\s*minos '+re.escape(MINIMUM_MACOS)+r'\s*$', load_commands[name], re.MULTILINE):
            raise SystemExit('Supplicant deployment target differs from macOS '+MINIMUM_MACOS)
        deps = subprocess.check_output(['otool', '-L', str(path)], text=True).splitlines()[1:]
        dependencies[name] = [line.strip().split(' (compatibility version')[0] for line in deps]
        if crypto_manifest and any(not dep.startswith(('/usr/lib/', '/System/Library/')) for dep in dependencies[name]):
            raise SystemExit('Static supplicant has a non-system dynamic dependency: '+name)
        if crypto_manifest and any('libcrypto' in dep or 'libssl' in dep for dep in dependencies[name]):
            raise SystemExit('Static supplicant unexpectedly imports a crypto dylib: '+name)
    if crypto_manifest:
        defined = set(subprocess.check_output(['xcrun', 'nm', '-gUj', str(binary)], text=True).splitlines())
        crypto_symbols_defined = ['_OpenSSL_version', '_SSL_new']
        if not set(crypto_symbols_defined).issubset(defined):
            raise SystemExit('Required OpenSSL implementations are not statically defined in the executable')
    reported = subprocess.check_output([str(binary), '-v'], text=True).strip()
    if crypto_manifest and static_crypto(args.openssl_static_build, args.arch)[1] != crypto_manifest:
        raise SystemExit('Crypto build manifest changed during compilation')
    package_files = {}; service_inputs = {}; service_upstream = {}; installer_manifest = {}
    if crypto_manifest:
        package = output/'package'
        (package/'bin').mkdir(parents=True)
        (package/'licenses').mkdir()
        for name in ('wpa_supplicant','wpa_cli'):
            shutil.copy2(binary.parent/name, package/'bin'/name)
        if args.driver == 'bigsurf':
            subprocess.run(['xcrun', 'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-arch', args.arch, '-mmacosx-version-min='+MINIMUM_MACOS,
                            str(output/'source/src/utils/credentialctl.c'),
                            str(output/'source/src/utils/SecretStore.c'),
                            '-o', str(package/'bin/bigsurf-credential')], env=env, check=True)
            credential = package/'bin/bigsurf-credential'
            subprocess.run(['lipo', str(credential), '-verify_arch', args.arch], check=True)
            load_commands['bigsurf-credential'] = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(credential)], text=True)
            if not re.search(r'^\s*minos '+re.escape(MINIMUM_MACOS)+r'\s*$', load_commands['bigsurf-credential'], re.MULTILINE):
                raise SystemExit('Credential CLI has an unexpected deployment target')
            dependencies['bigsurf-credential'] = [line.strip().split(' (compatibility version')[0] for line in
                subprocess.check_output(['otool', '-L', str(credential)], text=True).splitlines()[1:]]
            if any(not dep.startswith(('/usr/lib/', '/System/Library/')) for dep in dependencies['bigsurf-credential']):
                raise SystemExit('Credential CLI imports a non-system library')
            service = output/'service-source'; service.mkdir(); (service/'install').mkdir()
            for name in SERVICE_FILES+CLIENT_FILES+INSTALL_FILES:
                original=ROOT/'userspace/BigSurfSupplicant'/name
                (service/name).write_bytes(original.read_bytes())
                service_inputs[str(original.relative_to(ROOT))]=digest(original.read_bytes())
            original=ROOT/'kexts/BigSurfWiFi/src/SupplicantABI.h'
            (service/original.name).write_bytes(original.read_bytes())
            service_inputs[str(original.relative_to(ROOT))]=digest(original.read_bytes())
            launcher=package/'bin/bigsurf-wifid'
            # The broker links the pinned upstream wpa_ctrl client (verified
            # staged release source, unmodified) for SupplicantControl. Only
            # those two upstream units relax unused-parameter warnings.
            objects=output/'service-objects';objects.mkdir()
            target=['-arch',args.arch,'-mmacosx-version-min='+MINIMUM_MACOS]
            upstream_flags=['xcrun','clang','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-parameter',*target,
                            *SERVICE_UPSTREAM_DEFINES,'-I'+str(output/'source/src'),'-I'+str(output/'source/src/utils'),
                            '-I'+str(output/'source/src/common')]
            linked=[]
            for relative in SERVICE_UPSTREAM_UNITS:
                if digest((output/'source'/relative).read_bytes())!=sources[relative]:
                    raise SystemExit('Staged upstream unit differs from the verified release: '+relative)
                service_upstream[relative]=sources[relative]
                obj=objects/(Path(relative).stem+'.o')
                subprocess.run(upstream_flags+['-c',str(output/'source'/relative),'-o',str(obj)],env=env,check=True)
                linked.append(str(obj))
            subprocess.run(['xcrun','clang','-std=c11','-Wall','-Wextra','-Werror','-Wno-deprecated-declarations','-fblocks',
                            *target,*SERVICE_UPSTREAM_DEFINES,
                            '-I'+str(service),'-I'+str(output/'source/src/utils'),'-I'+str(output/'source/src/common'),
                            *[str(service/name) for name in SERVICE_UNITS],
                            str(output/'source/src/utils/SecretStore.c'),*linked,'-framework','IOKit','-framework','CoreFoundation',
                            '-framework','SystemConfiguration',
                            '-o',str(launcher)],env=env,check=True)
            subprocess.run(['lipo',str(launcher),'-verify_arch',args.arch],check=True)
            load_commands['bigsurf-wifid']=subprocess.check_output(['xcrun','vtool','-show-build',str(launcher)],text=True)
            if not re.search(r'^\s*minos '+re.escape(MINIMUM_MACOS)+r'\s*$',load_commands['bigsurf-wifid'],re.MULTILINE):
                raise SystemExit('Service launcher has an unexpected deployment target')
            dependencies['bigsurf-wifid']=[line.strip().split(' (compatibility version')[0] for line in
                subprocess.check_output(['otool','-L',str(launcher)],text=True).splitlines()[1:]]
            if any(not dep.startswith(('/usr/lib/','/System/Library/')) for dep in dependencies['bigsurf-wifid']):
                raise SystemExit('Service launcher imports a non-system library')
            client=package/'bin/bigsurf-wifi'
            subprocess.run(['xcrun','clang','-std=c11','-Wall','-Wextra','-Werror','-fblocks',*target,
                            '-I'+str(service),'-I'+str(output/'source/src/utils'),
                            *[str(service/name) for name in CLIENT_UNITS],
                            str(output/'source/src/utils/SecretStore.c'),'-o',str(client)],env=env,check=True)
            subprocess.run(['lipo',str(client),'-verify_arch',args.arch],check=True)
            load_commands['bigsurf-wifi']=subprocess.check_output(['xcrun','vtool','-show-build',str(client)],text=True)
            if not re.search(r'^\s*minos '+re.escape(MINIMUM_MACOS)+r'\s*$',load_commands['bigsurf-wifi'],re.MULTILINE):
                raise SystemExit('CLI client has an unexpected deployment target')
            dependencies['bigsurf-wifi']=[line.strip().split(' (compatibility version')[0] for line in
                subprocess.check_output(['otool','-L',str(client)],text=True).splitlines()[1:]]
            if any(not dep.startswith(('/usr/lib/','/System/Library/')) for dep in dependencies['bigsurf-wifi']):
                raise SystemExit('CLI client imports a non-system library')
            (package/'launchd').mkdir()
            shutil.copyfile(service/'org.bigsurf.wifi.plist',package/'launchd/org.bigsurf.wifi.plist')
            subprocess.run(['plutil','-lint',str(package/'launchd/org.bigsurf.wifi.plist')],check=True)
            (package/'newsyslog').mkdir()
            shutil.copyfile(service/'install/org.bigsurf.wifi.newsyslog.conf',package/'newsyslog/org.bigsurf.wifi.conf')
            if ui_manifest:
                for relative,expected in ui_manifest['package_files'].items():
                    destination=package/relative;destination.parent.mkdir(parents=True,exist_ok=True)
                    destination.write_bytes((args.ui_build.resolve()/'package'/relative).read_bytes())
                    destination.chmod(0o755 if '/Contents/MacOS/' in relative else 0o644)
                    if digest(destination.read_bytes())!=expected:raise SystemExit('UI file changed while packaging: '+relative)
            for relative,expected in service_inputs.items():
                if digest((ROOT/relative).read_bytes())!=expected:
                    raise SystemExit('Service input changed while compiling: '+relative)
        shutil.copyfile(output/'source/COPYING', package/'licenses/wpa_supplicant-COPYING')
        shutil.copyfile(output/'source/wpa_supplicant/README', package/'licenses/wpa_supplicant-README')
        shutil.copyfile(args.openssl/'LICENSE.txt', package/'licenses/OpenSSL-LICENSE.txt')
        if args.driver == 'bigsurf':
            installer_manifest = stage_installer(output, package, output/'service-source')
        package_files = {str(p.relative_to(package)):digest(p.read_bytes())
                         for p in sorted(package.rglob('*')) if p.is_file()}
    manifest = {'commit': COMMIT, 'archive_sha256': ARCHIVE_SHA256, 'source_hashes': sources,
                'configuration_sha256': digest(config.encode()), 'openssl': version,
                'openssl_library_sha256': digest((args.openssl/('lib/libcrypto.a' if crypto_manifest else 'lib/libcrypto.3.dylib')).read_bytes()),
                'openssl_linkage': 'static' if crypto_manifest else 'shared',
                'crypto_build_manifest_sha256': digest((args.openssl_static_build/'build.json').read_bytes()) if crypto_manifest else None,
                'architecture': args.arch, 'build_host_architecture': platform.machine(),
                'minimum_macos': MINIMUM_MACOS, 'load_commands': load_commands,
                'dynamic_dependencies': dependencies,
                'crypto_symbols_defined': crypto_symbols_defined,
                'package_files': package_files,
                'service_inputs': service_inputs,
                'service_upstream_units': service_upstream,
                'installer_manifest': installer_manifest,
                'ui_build': None if not ui_manifest else {
                    'manifest_sha256': digest((args.ui_build.resolve()/'build.json').read_bytes()),
                    'tool_sha256': ui_manifest['tool_sha256'], 'binary_sha256': ui_manifest['binary_sha256'],
                    'cdhash': ui_manifest['code_signature']['cdhash'], 'sdk': ui_manifest['sdk'],
                    'package_files': ui_manifest['package_files']},
                'tool_sha256': digest(Path(__file__).read_bytes()),
                'wpa_cli_sha256': digest((binary.parent/'wpa_cli').read_bytes()),
                'binary_sha256': digest(binary.read_bytes()),
                'version': reported, 'driver': 'none (host validation only)' if args.driver=='none' else 'bigsurf (scan, authentication, association, EAPOL, CCMP keys, port and local deauthentication)',
                'adaptations':adaptations,
                'bigsurf_authentication_frames_implemented':args.driver=='bigsurf',
                'bigsurf_association_implemented':args.driver=='bigsurf',
                'bigsurf_eapol_implemented':args.driver=='bigsurf',
                'bigsurf_traffic_keys_implemented':args.driver=='bigsurf',
                'bigsurf_controlled_port_implemented':args.driver=='bigsurf',
                'bigsurf_local_deauthentication_implemented':args.driver=='bigsurf',
                'bigsurf_wpa2_psk_ccmp_implemented':args.driver=='bigsurf',
                'bigsurf_pmf_igtk_sa_query_implemented':args.driver=='bigsurf',
                'bigsurf_sae_h2e_software_integration':args.driver=='bigsurf',
                'bigsurf_peer_loss_recovery_implemented':args.driver=='bigsurf',
                'bigsurf_external_credential_store_implemented':args.driver=='bigsurf',
                'hardware_tested': False, 'bigsurf_backend_implemented': args.driver=='bigsurf', 'bigsurf_authentication_implemented': False}
    (output/'build.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(binary)


if __name__ == '__main__':
    main()
