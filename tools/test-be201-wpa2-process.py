#!/usr/bin/env python3
"""Run the complete pinned supplicant against an offline BigSurf/AP substitute.

Builds a separately verified release in build/, never refs/. Uses the production
backend and kernel protocol helpers, substituting DriverConnection/firmware.
Never links the real IOKit transport, installs a service or accesses a radio.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import platform
import re
import runpy
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT=Path(__file__).resolve().parent.parent

def replace(path,old,new):
    text=path.read_text()
    if text.count(old)!=1:raise ValueError('Unexpected pinned source anchor: '+str(path))
    path.write_text(text.replace(old,new))

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--archive',type=Path,default=ROOT/'downloads/hostap/wpa_supplicant-2.12.tar.gz')
    parser.add_argument('--pmf',action='store_true',help='Exercise PMF, real IGTK/BIP and the upstream SA Query SME')
    parser.add_argument('--hidden-ssid',action='store_true',help='Discover a hidden AP only through a matching production directed-scan command')
    parser.add_argument('--sae',choices=('h2e','legacy','transition'),help='Exercise SAE and SAE-derived RSN keys; transition offers PSK+SAE with H2E; implies PMF')
    parser.add_argument('--sae-bad-confirm',action='store_true',help='Verify rejection of a forged AP SAE confirm')
    parser.add_argument('--sae-group',type=int,choices=(19,20,21),default=19,help='SAE ECC group')
    parser.add_argument('--wifi-deps',type=Path,default=ROOT/'build/be201-wifi-deps')
    parser.add_argument('--arch',choices=('arm64','x86_64'),default=platform.machine())
    parser.add_argument('--openssl-static-build',type=Path,help='Exercise the same static crypto dependency as the portable service')
    parser.add_argument('--credential-store',action='store_true',help='Use the production external password store and stdin-only CLI')
    parser.add_argument('--credential-failure',choices=('missing','mode','symlink'),help='Reject inaccessible external credentials; implies --credential-store')
    parser.add_argument('--recovery',choices=('scan','auth','key','eapol','connected','storm','unsafe','thermal','thermal-storm','thermal-unsafe'),
                        help='Inject runtime faults at the substituted hardware boundary and exercise production recovery')
    args=parser.parse_args();output=args.output.resolve()
    if args.sae_bad_confirm and not args.sae:parser.error('--sae-bad-confirm requires --sae')
    if args.sae_bad_confirm and args.recovery:parser.error('Use separate runs for forged-confirm and recovery tests')
    if args.credential_failure:
        args.credential_store=True
        if args.recovery or args.sae_bad_confirm:parser.error('Use separate runs for credential failure and other faults')
    h2e=args.sae in ('h2e','transition')
    if args.sae:args.pmf=True
    if output==ROOT/'refs' or ROOT/'refs' in output.parents:raise SystemExit('No builds in refs/')
    if output.exists():raise SystemExit('Choose fresh output')
    spec=importlib.util.spec_from_file_location('verified_builder',ROOT/'tools/build-be201-supplicant.py')
    builder=importlib.util.module_from_spec(spec);spec.loader.exec_module(builder)
    crypto_prefix=Path('/opt/homebrew/opt/openssl@3.5');crypto_manifest=None
    if args.openssl_static_build:
        crypto_prefix,crypto_manifest=builder.static_crypto(args.openssl_static_build,args.arch)
    sources=builder.stage(args.archive.read_bytes(),output/'source')
    # Same hash-recorded control-socket SO_SNDBUF adaptation as the package.
    builder.stage_control_socket(output/'source')
    builder.stage_ml_beacon_protection(output/'source')
    src=output/'source';owned=ROOT/'userspace/BigSurfSupplicant';drivers=src/'src/drivers'
    inputs=[owned/'driver_bigsurf.c',owned/'DriverConnection.h',owned/'host.config',
            owned/'tests/Wpa2KernelBridge.cpp',owned/'tests/Wpa2ProcessAP.c',owned/'tests/Wpa2TestBridge.h',
            ROOT/'tools/build-be201-supplicant.py',Path(__file__).resolve()]
    inputs+=list((ROOT/'kexts/BigSurfWiFi/src').glob('*.hpp'))+list((ROOT/'kexts/BigSurfWiFi/src').glob('*.h'))
    hashes={str(p):builder.digest(p.read_bytes()) for p in inputs}
    for path in inputs[:2]+inputs[3:6]: (drivers/path.name).write_bytes(path.read_bytes())
    if args.sae:
        path=owned/'tests/SaeProcessAP.c';hashes[str(path)]=builder.digest(path.read_bytes())
        (drivers/path.name).write_bytes(path.read_bytes())
    l2=owned/'l2_packet_bigsurf.c';hashes[str(l2)]=builder.digest(l2.read_bytes())
    (src/'src/l2_packet/l2_packet_bigsurf.c').write_bytes(l2.read_bytes())
    replace(drivers/'drivers.c','const struct wpa_driver_ops *const wpa_drivers[] =\n{',
            'extern const struct wpa_driver_ops wpa_driver_bigsurf_ops;\nconst struct wpa_driver_ops *const wpa_drivers[] =\n{\n\t&wpa_driver_bigsurf_ops,')
    crypto_sources=[];crypto_objects=[]
    if args.pmf:
        deps=args.wifi_deps.resolve()
        if deps==ROOT/'refs' or ROOT/'refs' in deps.parents:raise SystemExit('Never compile reference sources')
        verifier=runpy.run_path(str(ROOT/'tools/fetch-be201-wifi-deps.py'))
        entries=verifier['verify_tree'](json.loads((deps/'git-tree.json').read_text()))
        shim=output/'crypto-shims';(shim/'crypto').mkdir(parents=True);(shim/'sys').mkdir();(shim/'IOKit').mkdir()
        (shim/'sys/systm.h').write_text('#include <stdint.h>\n#include <string.h>\n#include <strings.h>\n')
        (shim/'IOKit/IOLib.h').write_text('/* AES has no IOKit operations. */\n')
        for name in ('aes.c','aes.h','cmac.c','cmac.h'):
            relative='itl80211/openbsd/crypto/'+name;path=deps/relative;data=path.read_bytes()
            if hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()!=entries[relative]['sha']:
                raise SystemExit('Modified verified crypto: '+relative)
            hashes[str(path)]=builder.digest(data)
            if name.endswith('.h'):(shim/'crypto'/name).write_bytes(data)
            else:crypto_sources.append(path)
        adapter=ROOT/'kexts/BigSurfWiFi/src/ManagementIntegrity.cpp';crypto_sources.append(adapter)
        hashes[str(adapter)]=builder.digest(adapter.read_bytes())
        crypto_objects=[output/(p.stem+'.o') for p in crypto_sources]
    replace(src/'wpa_supplicant/Makefile','_OBJS_VAR := OBJS\ninclude ../src/objs.mk',
            'OBJS += ../src/drivers/driver_bigsurf.o ../src/drivers/Wpa2ProcessAP.o'+
            (' ../src/drivers/SaeProcessAP.o' if args.sae else '')+'\n'
            'LIBS += '+' '.join(map(str,[output/'bridge.o']+crypto_objects))+' -lc++\n_OBJS_VAR := OBJS\ninclude ../src/objs.mk')
    config_text=(owned/'host.config').read_text().replace('CONFIG_L2_PACKET=none','CONFIG_L2_PACKET=bigsurf')+'\nNEED_SME=y\n'
    credential_adaptations=[]
    if args.credential_store:
        credential_adaptations=builder.stage_credentials(src)
        for name in ('SecretStore.c','SecretStore.h','credentialctl.c','ext_password_bigsurf.c'):
            path=owned/name;hashes[str(path)]=builder.digest(path.read_bytes())
        config_text+='\nCONFIG_EXT_PASSWORD_BIGSURF=y\n'
    (src/'wpa_supplicant/.config').write_text(config_text)
    env=dict(os.environ,TMPDIR=str(output),ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    flags=['-arch',args.arch,'-mmacosx-version-min='+builder.MINIMUM_MACOS,'-O1','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer','-DBIGSURF_PROCESS_TEST',
           '-I'+str(ROOT/'kexts/BigSurfWiFi/src'),'-I'+str(crypto_prefix/'include')]
    if args.pmf:flags.append('-DBIGSURF_PMF_TEST')
    if args.hidden_ssid:flags.append('-DBIGSURF_HIDDEN_TEST')
    if args.sae:flags+=['-DBIGSURF_SAE_TEST','-DBIGSURF_SAE_GROUP='+str(args.sae_group)]
    if h2e:flags.append('-DBIGSURF_SAE_H2E_TEST')
    if args.sae=='transition':flags.append('-DBIGSURF_SAE_TRANSITION_TEST')
    if args.sae_bad_confirm:flags.append('-DBIGSURF_SAE_BAD_CONFIRM_TEST')
    if args.recovery:
        phase=('scan','auth','key','eapol','connected','storm','unsafe','thermal','thermal-storm','thermal-unsafe').index(args.recovery)+1
        flags+=['-DBIGSURF_RECOVERY_TEST','-DBIGSURF_RECOVERY_PHASE='+str(phase)]
    with (output/'build.log').open('w') as log:
        if args.credential_store:
            subprocess.run(['xcrun','clang',*flags,str(owned/'SecretStore.c'),str(owned/'credentialctl.c'),
                            '-o',str(output/'credentialctl')],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        for path,obj in zip(crypto_sources,crypto_objects):
            subprocess.run(['xcrun','clang++','-x','c++','-std=c++17','-Wno-unknown-attributes','-I'+str(shim),
                            *flags,'-c',str(path),'-o',str(obj)],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        subprocess.run(['xcrun','clang++','-std=c++17',*flags,'-c',str(drivers/'Wpa2KernelBridge.cpp'),'-o',str(output/'bridge.o')],
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        subprocess.run(['make','-j4','wpa_supplicant','CC=clang','EXTRA_CFLAGS='+' '.join(flags),
                        'LDFLAGS=-arch '+args.arch+' -mmacosx-version-min='+builder.MINIMUM_MACOS+' -fsanitize=address,undefined -L'+str(crypto_prefix/'lib')],
                       cwd=src/'wpa_supplicant',env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    binary=src/'wpa_supplicant/wpa_supplicant';results=[]
    subprocess.run(['lipo',str(binary),'-verify_arch',args.arch],check=True)
    adaptations={str(p.relative_to(src)):builder.digest(p.read_bytes()) for p in
                 (drivers/'drivers.c',src/'wpa_supplicant/Makefile',src/'wpa_supplicant/.config',*credential_adaptations)}
    credential_config='';password_config='psk="test-passphrase"'
    if args.credential_store:
        secrets=output/'credentials';secrets.mkdir(mode=0o700)
        def set_credential(value):
            subprocess.run([str(output/'credentialctl'),'put',str(secrets),'lab'],input=value,env=env,check=True)
        set_credential(b'test-passphrase')
        credential_config='ext_password_backend=bigsurf:'+str(secrets)+'\n'
        password_config='psk=ext:lab'
        if args.credential_failure=='missing':(secrets/'lab').unlink()
        if args.credential_failure=='mode':(secrets/'lab').chmod(0o644)
        if args.credential_failure=='symlink':
            (secrets/'lab').rename(secrets/'original');(secrets/'lab').symlink_to('original')
    # Short AF_UNIX names also isolate these interfaces from any system daemon.
    with tempfile.TemporaryDirectory(prefix='bs-wpa2-',dir='/tmp') as short:
        directory=Path(short);ctrl=directory/'ctrl';ctrl.mkdir()
        config=directory/'station.conf'
        sae_config=('sae_groups='+str(args.sae_group)+'\nsae_pmkid_in_assoc=1\nsae_pwe='+('1' if h2e else '0')+'\n') if args.sae else ''
        key_mgmt='WPA-PSK SAE' if args.sae=='transition' else 'SAE' if args.sae else 'WPA-PSK'
        config.write_text('ctrl_interface='+str(ctrl)+'\n'+sae_config+credential_config+'network={\n ssid="lab"\n '+password_config+'\n key_mgmt='+key_mgmt+'\n proto=RSN\n pairwise=CCMP\n group=CCMP\n ieee80211w='+('2' if args.pmf else '0')+'\n}\n')
        config.chmod(0o600)
        if args.hidden_ssid:
            config.write_text(config.read_text().replace(' ssid="lab"\n',' ssid="lab"\n scan_ssid=1\n'))
        if args.credential_store:
            assert 'test-passphrase' not in config.read_text() and 'psk=ext:lab' in config.read_text()
        with (output/'run.log').open('w') as log:
            child=subprocess.Popen([str(binary),'-i','en7','-D','bigsurf','-c',str(config),'-dd'],env=env,stdout=log,stderr=subprocess.STDOUT)
            control=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);control.settimeout(2)
            control.bind(str(directory/'client'))
            def command(text):
                control.send(text.encode());return control.recv(65536).decode()
            def require_ok(text):
                if command(text).strip()!='OK':raise RuntimeError('Control command rejected: '+text.split()[0])
            def wait_for(predicate,description,timeout=12):
                deadline=time.monotonic()+timeout
                while time.monotonic()<deadline:
                    if child.poll() is not None:raise RuntimeError('Supplicant exited: '+str(child.returncode))
                    if predicate():results.append(description);return
                    time.sleep(0.05)
                raise RuntimeError('Timed out: '+description)
            try:
                wait_for(lambda:(ctrl/'en7').exists(),'real interface initialized')
                control.connect(str(ctrl/'en7'))
                if args.credential_failure:
                    wait_for(lambda:any(marker in (output/'run.log').read_text() for marker in
                             ('EXT PW: No PSK found from external storage','SAE: No password found from external storage')),
                             'upstream refuses '+args.credential_failure+' credential')
                    if 'wpa_state=COMPLETED' in command('STATUS') or 'TEST_AP_AUTHORIZED' in (output/'run.log').read_text():
                        raise RuntimeError('Unavailable credential authorized a connection')
                    results.append('unavailable credential never authorizes traffic')
                elif args.recovery:
                    fatal=args.recovery in ('storm','unsafe','thermal-storm','thermal-unsafe')
                    marker='TEST_FW_FATAL' if fatal else 'TEST_FW_RECOVERY'
                    wait_for(lambda:marker in (output/'run.log').read_text(),marker+' '+args.recovery,timeout=45)
                    if fatal:
                        if 'wpa_state=COMPLETED' in command('STATUS'):raise RuntimeError('Terminal reset retained authorization')
                        results.append('terminal shutdown never retains completed connection')
                        if args.recovery in ('storm','thermal-storm'):
                            log_text=(output/'run.log').read_text()
                            if log_text.count('TEST_FW_RECOVERY')!=3:raise RuntimeError('Recovery storm exceeded budget')
                            results.append('exactly three recoveries before terminal storm shutdown')
                        else:
                            if 'TEST_FW_RECOVERY' in (output/'run.log').read_text():raise RuntimeError('Unsafe DMA shutdown advertised recovery')
                            results.append('unconfirmed DMA shutdown never publishes recovery')
                    else:
                        for marker in ('Interface was disabled','Interface was enabled'):
                            wait_for(lambda marker=marker:marker in (output/'run.log').read_text(),marker)
                        connection=1 if args.recovery in ('scan','auth') else 2
                        wait_for(lambda:'TEST_AP_AUTHORIZED connection='+str(connection) in (output/'run.log').read_text(),'fresh cryptographic handshake and keys after reset',timeout=45)
                        wait_for(lambda:'wpa_state=COMPLETED' in command('STATUS'),'same process reconnects after '+args.recovery)
                        require_ok('DISCONNECT');wait_for(lambda:'wpa_state=DISCONNECTED' in command('STATUS'),'explicit disconnect after recovery')
                        require_ok('RECONNECT');wait_for(lambda:'TEST_AP_AUTHORIZED connection='+str(connection+1) in (output/'run.log').read_text(),'fresh keys on subsequent local reconnect',timeout=30)
                        wait_for(lambda:'wpa_state=COMPLETED' in command('STATUS'),'stable after recovery and local reconnect')
                elif args.sae_bad_confirm:
                    for marker in ('TEST_AP_SAE_BAD_CONFIRM','SAE: Confirm mismatch'):
                        wait_for(lambda marker=marker:marker in (output/'run.log').read_text(),marker)
                    if 'wpa_state=COMPLETED' in command('STATUS') or 'TEST_AP_AUTHORIZED' in (output/'run.log').read_text():
                        raise RuntimeError('Forged SAE confirm authorized a connection')
                    results.append('forged confirm never authorizes traffic')
                else:
                    wait_for(lambda:'wpa_state=COMPLETED' in command('STATUS'),'full process '+('SAE '+args.sae if args.sae else 'WPA2')+' connection')
                    if args.sae:
                        wait_for(lambda:'TEST_AP_SAE_CONFIRMED h2e='+('1' if h2e else '0') in (output/'run.log').read_text(),
                                 'AP cryptographically verifies SAE confirm')
                        wait_for(lambda:'TEST_AP_SAE_TOKEN' in (output/'run.log').read_text(),'anti-clogging challenge echoed through production transport')
                        if 'key_mgmt=SAE' not in command('STATUS'):raise RuntimeError('SAE profile downgraded')
                        results.append('SAE AKM selected without PSK downgrade')
                    wait_for(lambda:'TEST_AP_AUTHORIZED connection=1' in (output/'run.log').read_text(),'actual keys and port authorized')
                    if args.pmf:
                        for marker in ('TEST_AP_PMF_IGTK_REKEY','TEST_AP_PMF_UNPROTECTED','SME: No matching SA Query','SME: Reply to pending SA Query received',
                                       'TEST_AP_PMF_SA_QUERY','TEST_AP_PMF_BIP_LOSS','TEST_AP_AUTHORIZED connection=2'):
                            wait_for(lambda marker=marker:marker in (output/'run.log').read_text(),marker,timeout=20)
                    for source in (() if args.pmf else range(3)):
                        wait_for(lambda:'TEST_AP_LOSS source='+str(source) in (output/'run.log').read_text(),'peer loss source '+str(source))
                        if source<2:
                            wait_for(lambda:'TEST_AP_AUTHORIZED connection='+str(source+2) in (output/'run.log').read_text(),
                                     'automatic reconnect after source '+str(source),timeout=20)
                    for operation in (() if args.pmf else ('key','eapol')):
                        wait_for(lambda:'TEST_AP_CANCELLED operation='+operation in (output/'run.log').read_text(),
                                 'peer loss during '+operation,timeout=20)
                    wait_for(lambda:('TEST_AP_AUTHORIZED connection='+('2' if args.pmf else '6')) in (output/'run.log').read_text(),
                             'automatic reconnect after beacon/key/EAPOL loss',timeout=45)
                    wait_for(lambda:'wpa_state=COMPLETED' in command('STATUS'),'stable after all peer losses')
                    require_ok('DISCONNECT')
                    wait_for(lambda:'wpa_state=DISCONNECTED' in command('STATUS'),'local disconnect')
                    require_ok('RECONNECT')
                    wait_for(lambda:'wpa_state=COMPLETED' in command('STATUS'),'same-process reconnect')
                    wait_for(lambda:('TEST_AP_AUTHORIZED connection='+('3' if args.pmf else '7')) in (output/'run.log').read_text(),'fresh connection keys and port')
                    if args.sae:
                        wait_for(lambda:'TEST_AP_SAE_PMKSA' in (output/'run.log').read_text(),'PMKSA reconnect validated against AP cache')
                    require_ok('DISCONNECT')
                    wait_for(lambda:'wpa_state=DISCONNECTED' in command('STATUS'),'disconnect before wrong password')
                    if args.credential_store:set_credential(b'incorrect-password')
                    else:require_ok('SET_NETWORK 0 psk "incorrect-password"')
                    if args.sae or args.credential_store:require_ok('PMKSA_FLUSH')
                    require_ok('RECONNECT')
                    wait_for(lambda:'TEST_AP_BAD_PASSWORD' in (output/'run.log').read_text(),'wrong password rejected by AP')
                    if 'wpa_state=COMPLETED' in command('STATUS'):raise RuntimeError('Wrong credentials completed')
                    results.append('wrong password never completes')
                require_ok('TERMINATE');child.wait(timeout=5)
                if child.returncode:raise RuntimeError('Nonzero process exit')
            finally:
                control.close()
                if child.poll() is None:
                    child.terminate()
                    try:child.wait(timeout=5)
                    except subprocess.TimeoutExpired:child.kill();child.wait()
    for path,expected in hashes.items():
        if builder.digest(Path(path).read_bytes())!=expected:raise RuntimeError('Input changed while testing: '+path)
    if crypto_manifest and builder.static_crypto(args.openssl_static_build,args.arch)[1]!=crypto_manifest:
        raise RuntimeError('Crypto build manifest changed while testing')
    log=(output/'run.log').read_text()
    if args.recovery and args.recovery.startswith('thermal'):
        holds={'thermal':1,'thermal-storm':4,'thermal-unsafe':1}[args.recovery]
        resumes={'thermal':1,'thermal-storm':3,'thermal-unsafe':0}[args.recovery]
        delays=[int(value) for value in re.findall(r'TEST_THERMAL_RESUME elapsed_ms=(\d+)',log)]
        if log.count('TEST_THERMAL_BLOCKED')!=holds or len(delays)!=resumes or any(d<5000 for d in delays):
            raise RuntimeError('Thermal holdoff bypassed or incorrect recovery count')
        results.append('critical temperature closes traffic and blocks scan/authentication for at least five seconds')
    if args.hidden_ssid:
        if 'TEST_HIDDEN_PROBE' not in log:raise RuntimeError('No matching directed probe for hidden network')
        results.append('hidden SSID discovered through production directed-scan encoding')
    if args.credential_store:
        if 'test-passphrase' in log or 'incorrect-password' in log:
            raise RuntimeError('External credential leaked into process log')
        results.append('external secret absent from process log and network configuration')
    if any(marker in log for marker in ('TEST_AP_FAILURE','ERROR: AddressSanitizer','runtime error:')):raise RuntimeError('Fixture/sanitizer failure')
    record={'hardware_tested':False,'pmf_tested':args.pmf and not args.sae_bad_confirm,'sae_tested':args.sae,
            'hidden_ssid_tested':args.hidden_ssid,
            'firmware_recovery_tested':args.recovery,
            'external_credentials_tested':args.credential_store,'credential_failure_tested':args.credential_failure,
            'architecture':args.arch,'host_architecture':platform.machine(),
            'minimum_macos':builder.MINIMUM_MACOS,
            'crypto_build_manifest_sha256':builder.digest((args.openssl_static_build/'build.json').read_bytes()) if crypto_manifest else None,
            'sae_group':args.sae_group if args.sae else None,'forged_confirm_tested':args.sae_bad_confirm,
            'commit':builder.COMMIT,'source_hashes':sources,'inputs':hashes,
            'binary_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),'checks':results,'adaptations':adaptations,
            'scope':'complete upstream process/SME/config/RSN plus production BigSurf backend and kernel protocol helpers; substituted IOKit, firmware, radio and CCMP hardware'}
    (output/'tests.json').write_text(json.dumps(record,indent=2)+'\n')
    print('PASS Wpa2ProcessTests checks='+str(len(results)))

if __name__=='__main__':main()
