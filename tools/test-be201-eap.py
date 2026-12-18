#!/usr/bin/env python3
"""End-to-end 802.1X host test (#93): the pinned supplicant's EAP peer against
the pinned release's own RADIUS/EAP server, with configurations rendered by
the production profile store.

Builds, from the verified release archive in build/ (never refs/), with the
same credential-store adaptations as the package (tools/build-be201-supplicant.py
stage_credentials: the bigsurf ext_password backend and the PKCS#12
passphrase lookup): upstream eapol_test as the station, and
tests/EapRadiusServer.c (upstream radius_server.c and eap_server methods) as the
authentication server on 127.0.0.1. Each case stores one profile with
tests/EapProfileFixture.c (ProfileStore: password and certificate companions
in a private credentials directory), renders station.conf with BSProfileRender
and runs eapol_test -c station.conf against the server.

Cases: PEAP/MSCHAPv2, TTLS/MSCHAPv2, TTLS/PAP, EAP-TLS with an encrypted
PKCS#12 (passphrase from the store), each with the CA file and server name;
wrong password; wrong server name; an untrusted server certificate; an expired
server certificate; PEAP and EAP-TLS each reauthenticating twice in one
session (the credential is read through ext: again for every
authentication). The password and the passphrase must appear in no output
line, at eapol_test's full debug level. Never contacts a radio or a network
beyond the loopback interface. Writes OUTPUT/eap.json.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import platform
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parent.parent
OWNED = ROOT/'userspace/BigSurfSupplicant'
PASSWORD = 'Corr3ct-H0rse-Batt3ry-EAP'
PASSPHRASE = 'p12-Passphrase-Fixture-77'
RADIUS_SECRET = 'loopback-radius-secret'
USER = 'alice'
SERVER_NAME = 'radius.test.example'
SERVER_SOURCES = ('radius/radius_server.c', 'eap_server/eap_server.c', 'eap_server/eap_server_methods.c',
                  'eap_server/eap_server_identity.c', 'eap_server/eap_server_tls_common.c',
                  'eap_server/eap_server_tls.c', 'eap_server/eap_server_peap.c', 'eap_server/eap_server_ttls.c',
                  'eap_server/eap_server_mschapv2.c')


def run(command, **kw):
    return subprocess.run(command, check=True, **kw)


def certificates(openssl, d):
    """CA, server (SAN radius.test.example), expired server, untrusted CA and
    server, client with an AES-256 PKCS#12."""
    d.mkdir()
    def ossl(*args):
        run([str(openssl)]+list(args), cwd=d, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    def ca(name):
        ossl('req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes', '-days', '30',
             '-subj', '/CN=BigSurf test '+name, '-keyout', name+'.key', '-out', name+'.pem',
             '-addext', 'basicConstraints=critical,CA:true', '-addext', 'keyUsage=critical,keyCertSign,cRLSign')
    def leaf(name, issuer, cn, extension, days=('-days', '30')):
        ossl('req', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes', '-subj', '/CN='+cn,
             '-keyout', name+'.key', '-out', name+'.csr')
        (d/(name+'.ext')).write_text(extension)
        ossl('x509', '-req', '-in', name+'.csr', '-CA', issuer+'.pem', '-CAkey', issuer+'.key', '-CAcreateserial',
             *days, '-extfile', name+'.ext', '-out', name+'.pem')
    server_ext = 'subjectAltName=DNS:%s\nextendedKeyUsage=serverAuth\n' % SERVER_NAME
    ca('ca'); ca('evil-ca')
    leaf('server', 'ca', SERVER_NAME, server_ext)
    leaf('evil', 'evil-ca', SERVER_NAME, server_ext)
    # Not-after in the past: -not_before/-not_after (OpenSSL 3.4+).
    leaf('expired', 'ca', SERVER_NAME, server_ext, ('-not_before', '20200101000000Z', '-not_after', '20200201000000Z'))
    leaf('client', 'ca', USER, 'extendedKeyUsage=clientAuth\n')
    ossl('pkcs12', '-export', '-in', 'client.pem', '-inkey', 'client.key', '-certfile', 'ca.pem',
         '-keypbe', 'AES-256-CBC', '-certpbe', 'AES-256-CBC', '-macalg', 'sha256',
         '-passout', 'pass:'+PASSPHRASE, '-out', 'client.p12')
    return d


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='fresh short directory under build/')
    parser.add_argument('--archive', type=Path, default=ROOT/'downloads/hostap/wpa_supplicant-2.12.tar.gz')
    parser.add_argument('--openssl', type=Path, default=Path('/opt/homebrew/opt/openssl@3.5'))
    parser.add_argument('--openssl-static-build', type=Path, help='Verified output of build-be201-crypto.py')
    parser.add_argument('--arch', choices=('arm64', 'x86_64'), default=platform.machine())
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        raise SystemExit('Output must not exist')
    if len(str(output)) > 60:
        raise SystemExit('Use a short output path: credential paths are rendered into the configuration')
    spec = importlib.util.spec_from_file_location('verified_builder', ROOT/'tools/build-be201-supplicant.py')
    builder = importlib.util.module_from_spec(spec); spec.loader.exec_module(builder)
    prefix = args.openssl
    if args.openssl_static_build:
        prefix, _ = builder.static_crypto(args.openssl_static_build, args.arch)
    output.mkdir(parents=True, mode=0o700)
    source = output/'source'
    builder.stage(args.archive.read_bytes(), source)
    builder.stage_credentials(source)
    config = (OWNED/'host.config').read_text()+'\nCONFIG_EAPOL_TEST=y\nCONFIG_EXT_PASSWORD_BIGSURF=y\n'
    (source/'wpa_supplicant/.config').write_text(config)
    flags = '-arch '+args.arch+' -mmacosx-version-min='+builder.MINIMUM_MACOS
    env = dict(os.environ, TMPDIR=str(output))
    with (output/'build.log').open('w') as log:
        run(['make', '-j4', 'eapol_test', 'CC=clang '+flags, 'EXTRA_CFLAGS=-I'+str(prefix/'include'),
             'LDFLAGS='+flags+' -L'+str(prefix/'lib')], cwd=source/'wpa_supplicant', env=env,
            stdout=log, stderr=subprocess.STDOUT)
        # The server: upstream server sources plus the station build's own
        # utils/crypto/common objects (one OpenSSL, one eloop).
        src = source/'src'
        defines = ['-DEAP_SERVER', '-DEAP_SERVER_IDENTITY', '-DEAP_SERVER_TLS', '-DEAP_SERVER_PEAP',
                   '-DEAP_SERVER_TTLS', '-DEAP_SERVER_MSCHAPV2', '-DRADIUS_SERVER', '-DCONFIG_IPV6',
                   '-DCONFIG_SHA256', '-DCONFIG_SHA384', '-DTLS_FUNCS', '-DEAP_TLS_OPENSSL', '-DCONFIG_NO_RADIUS_DAS']
        objects = []
        for path in [src/name for name in SERVER_SOURCES]+[OWNED/'tests/EapRadiusServer.c']:
            obj = output/'server'/(path.stem+'.o'); obj.parent.mkdir(exist_ok=True)
            run(['clang']+flags.split()+['-c', '-O1', '-I'+str(src), '-I'+str(src/'utils'),
                 '-I'+str(prefix/'include')]+defines+[str(path), '-o', str(obj)], stdout=log, stderr=subprocess.STDOUT, env=env)
            objects.append(str(obj))
        built = source/'build/wpa_supplicant/src'
        shared = sorted(str(p) for sub in ('utils', 'crypto', 'eap_common', 'radius', 'tls')
                        for p in (built/sub).glob('*.o') if p.name not in ('radius_client.o',))
        run(['clang']+flags.split()+objects+shared+['-L'+str(prefix/'lib'), '-lssl', '-lcrypto',
             '-o', str(output/'eap-radius-server')], stdout=log, stderr=subprocess.STDOUT, env=env)
        units = [str(OWNED/n) for n in ('ProfileStore.c', 'ServiceConfig.c', 'SecretStore.c', 'tests/EapProfileFixture.c')]
        run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined']+units+
            ['-o', str(output/'eap-profile-fixture')], stdout=log, stderr=subprocess.STDOUT, env=env)
    station = source/'wpa_supplicant/eapol_test'
    certs = certificates(prefix/'bin/openssl' if (prefix/'bin/openssl').exists() else args.openssl/'bin/openssl',
                         output/'certs')
    (output/'clients').write_text('127.0.0.1/32 %s\n' % RADIUS_SECRET)

    def server(cert, path):
        # The server's log goes to a file (OpenSSL and wpa_printf lines may
        # precede READY, and a pipe nobody drains would stall it).
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]
        with open(path, 'w') as f:
            p = subprocess.Popen([str(output/'eap-radius-server'), str(port), str(output/'clients'),
                                  str(certs/'ca.pem'), str(certs/(cert+'.pem')), str(certs/(cert+'.key')), USER,
                                  PASSWORD], stdout=f, stderr=subprocess.STDOUT)
        deadline = time.monotonic()+5
        while 'READY\n' not in path.read_text():
            if p.poll() is not None or time.monotonic() > deadline:
                p.kill(); p.wait(); raise SystemExit('authentication server did not start: see %s' % path)
            time.sleep(0.05)
        return p, port

    results = {}; serial = [0]

    def case(name, method, phase2, password, expect, cert='server', server_name=SERVER_NAME, anonymous='anonymous@test.example',
             client='-', want=None, reauths=0):
        serial[0] += 1
        root = output/('r%02d' % serial[0]); root.mkdir(mode=0o700); (root/'credentials').mkdir(mode=0o700)
        (root/'runtime').mkdir(mode=0o700)
        run([str(output/'eap-profile-fixture'), str(root), method, phase2, 'file', USER if method != 'tls' else USER,
             anonymous if method != 'tls' else '-', server_name, password, str(certs/'ca.pem'), client],
            env=dict(env, ASAN_OPTIONS='detect_leaks=0'))
        text = (root/'station.conf').read_text()
        if PASSWORD in text or PASSPHRASE in text or USER in text.replace('id_str', ''):
            raise SystemExit(name+': a secret or the identity appears in plain text in the rendered configuration')
        server_log = root/'server.log'
        p, port = server(cert, server_log)
        try:
            r = subprocess.run([str(station), '-c'+str(root/'station.conf'), '-a127.0.0.1', '-p'+str(port),
                                '-s'+RADIUS_SECRET, '-t8', '-r%d' % reauths], capture_output=True, text=True, timeout=30)
        finally:
            p.kill(); p.wait(); server_output = server_log.read_text(errors='replace')
        log = r.stdout+r.stderr
        (output/(name+'.log')).write_text(log)
        # Each completed authentication (the first and every reauthentication,
        # which reads the credential through ext: again) is one result=1 line.
        ok = (r.returncode == 0 and log.rstrip().endswith('SUCCESS') and
              log.count('eapol_sm_cb: result=1\n') == reauths+1)
        leaked = [s for s in (PASSWORD, PASSPHRASE) if s in log or s in server_output]
        reason = None
        if want:
            reason = want if want in log else None
        verdict = ok == expect and not leaked and (not want or reason is not None)
        results[name] = {'success': ok, 'expected_success': expect, 'secret_in_output': bool(leaked),
                         'required_line': want, 'pass': verdict}
        print(('PASS ' if verdict else 'FAIL ')+name)

    case('peap-mschapv2', 'peap', 'mschapv2', PASSWORD, True)
    case('ttls-mschapv2', 'ttls', 'mschapv2', PASSWORD, True)
    case('ttls-pap', 'ttls', 'pap', PASSWORD, True)
    case('tls-pkcs12', 'tls', '-', PASSPHRASE, True, client=str(certs/'client.p12'))
    case('peap-reauth', 'peap', 'mschapv2', PASSWORD, True, reauths=2)
    case('tls-pkcs12-reauth', 'tls', '-', PASSPHRASE, True, client=str(certs/'client.p12'), reauths=2)
    case('peap-wrong-password', 'peap', 'mschapv2', 'Wrong-Password-1', False, want='CTRL-EVENT-EAP-FAILURE')
    case('tls-wrong-passphrase', 'tls', '-', 'Wrong-Passphrase-1', False, client=str(certs/'client.p12'),
         want='TLS: Failed to load private key')
    case('peap-wrong-server-name', 'peap', 'mschapv2', PASSWORD, False, server_name='other.test.example',
         want='CTRL-EVENT-EAP-TLS-CERT-ERROR')
    case('peap-untrusted-server', 'peap', 'mschapv2', PASSWORD, False, cert='evil', want='CTRL-EVENT-EAP-TLS-CERT-ERROR')
    case('peap-expired-server', 'peap', 'mschapv2', PASSWORD, False, cert='expired', want='CTRL-EVENT-EAP-TLS-CERT-ERROR')
    verdict = all(r['pass'] for r in results.values())
    (output/'eap.json').write_text(json.dumps({'verdict': 'pass' if verdict else 'fail', 'cases': results,
                                               'scope': 'host loopback RADIUS; no radio, no driver, no 4-way handshake'},
                                              indent=2)+'\n')
    print('%s EAP end-to-end: %d of %d cases' % ('PASS' if verdict else 'FAIL',
                                                 sum(r['pass'] for r in results.values()), len(results)))
    raise SystemExit(0 if verdict else 1)


if __name__ == '__main__':
    main()
