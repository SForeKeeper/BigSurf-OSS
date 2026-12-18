#!/usr/bin/env python3
"""Run the real upstream RSN state machine through the BigSurf backend offline.

Firmware/IOKit boundaries are substituted. Never opens a device, loads a kext,
installs a service, or builds/runs/imports anything from refs/.
"""
import argparse
import hashlib
import json
import os
import runpy
from pathlib import Path
import subprocess

ROOT=Path(__file__).resolve().parent.parent

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--supplicant-build',type=Path,required=True)
    args=p.parse_args();output=args.output.resolve();dependency=args.supplicant_build.resolve()
    for path in (output,dependency):
        if path==ROOT/'refs' or ROOT/'refs' in path.parents:raise SystemExit('Reference code is read-only, not executable input')
    manifest=json.loads((dependency/'build.json').read_text())
    if manifest['commit']!='831364bf02710ad09c2f27d3efa92abeeb5634c0':raise SystemExit('Unexpected upstream source pin')
    for path,expected in manifest['source_hashes'].items():
        if hashlib.sha256((dependency/'source'/path).read_bytes()).hexdigest()!=expected:
            raise SystemExit('Changed verified dependency: '+path)
    output.mkdir(parents=True,exist_ok=False)
    source=dependency/'source/src';owned=ROOT/'userspace/BigSurfSupplicant'
    upstream=['rsn_supp/wpa.c','rsn_supp/wpa_ie.c','rsn_supp/pmksa_cache.c',
              'common/wpa_common.c','common/ieee802_11_common.c','common/sae.c','common/dragonfly.c',
              'crypto/dh_groups.c','crypto/sha384-kdf.c','crypto/sha512-kdf.c',
              'utils/common.c','utils/os_unix.c','utils/wpa_debug.c','utils/eloop.c','utils/wpabuf.c',
              'crypto/crypto_openssl.c','crypto/random.c','crypto/sha1-prf.c','crypto/sha256-prf.c',
              'crypto/sha256-kdf.c','crypto/sha384-prf.c','crypto/sha512-prf.c']
    inputs=[source/path for path in upstream]+[owned/'driver_bigsurf.c',owned/'tests/Wpa2ExchangeTests.c',owned/'tests/Wpa2KernelBridge.cpp']
    flags=['-O1','-g','-Wall','-Wextra','-Wno-unused-parameter','-Wno-deprecated-declarations',
           '-fsanitize=address,undefined','-fno-omit-frame-pointer','-DCONFIG_OSX','-DCONFIG_NO_TKIP','-DCONFIG_NO_WEP',
           '-DCONFIG_IEEE80211BE','-DCONFIG_SAE','-DCONFIG_ECC','-DCONFIG_SHA256','-DCONFIG_SHA384','-DCONFIG_SHA512','-DCONFIG_IEEE80211W',
           '-I',str(source),'-I',str(source/'utils'),'-I','/opt/homebrew/opt/openssl@3.5/include',
           '-I',str(owned),'-I',str(ROOT/'kexts/BigSurfWiFi/src')]
    env=dict(os.environ,TMPDIR=str(output),ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    objects=[]
    ml_inputs=[owned/'driver_bigsurf.c',owned/'tests/BackendTests.c']
    with (output/'build.log').open('w') as log:
        for index,path in enumerate(inputs):
            obj=output/f'{index}.o';cpp=path.suffix=='.cpp'
            subprocess.run(['xcrun','clang++' if cpp else 'clang',*(['-std=c++17'] if cpp else []),*flags,'-c',str(path),'-o',str(obj)],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
            objects.append(str(obj))
        binary=output/'Wpa2ExchangeTests'
        subprocess.run(['xcrun','clang++','-fsanitize=address,undefined',*objects,'-L/opt/homebrew/opt/openssl@3.5/lib','-lcrypto','-o',str(binary)],env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        # The backend fixture controls the adapter's poll clock. Hostap's RSN
        # timers, allocator and diagnostics use their upstream implementations.
        doubles=('os_zalloc','os_get_reltime','wpa_msg','wpa_printf','eloop_register_timeout','eloop_cancel_timeout')
        ml_objects=list(objects[:len(upstream)])
        for path in ml_inputs:
            obj=output/('ml-'+path.stem+'.o')
            command=['xcrun','clang',*flags,'-DBIGSURF_ML_RSN_TEST',
                     *[f'-D{name}=ml_fixture_{name}' for name in doubles],'-c',str(path),'-o',str(obj)]
            subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
            ml_objects.append(str(obj))
        fixture=ROOT/'kexts/BigSurfWiFi/tests/LinkSequenceTests.cpp'
        fixture_builder=ROOT/'tools/test-be201-runtime.py'
        runpy.run_path(str(fixture_builder))['link_production_fixture'](output)
        kernel=output/'ml-kernel.o'
        subprocess.run(['xcrun','clang++','-std=c++17','-O1','-fsanitize=address,undefined',
                        '-DBIGSURF_MCC_BACKEND_BRIDGE','-DBIGSURF_ML_RSN_BRIDGE','-I',str(output),
                        '-I',str(ROOT/'kexts/BigSurfWiFi/src'),'-c',str(fixture),'-o',str(kernel)],
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
        ml_objects.append(str(kernel))
        ml_binary=output/'MlRsnExchangeTests'
        subprocess.run(['xcrun','clang++','-fsanitize=address,undefined',*ml_objects,
                        '-L/opt/homebrew/opt/openssl@3.5/lib','-lcrypto','-o',str(ml_binary)],
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True)
    ml_run=subprocess.run([str(ml_binary)],env=env,text=True,capture_output=True,timeout=45)
    (output/'ml-rsn.log').write_text(ml_run.stdout+ml_run.stderr)
    print(ml_run.stdout,end='');print(ml_run.stderr,end='')
    run=subprocess.run([str(binary)],env=env,text=True,capture_output=True,timeout=45)
    (output/'run.log').write_text(run.stdout+run.stderr)
    tracked=inputs+ml_inputs+[fixture,fixture_builder,ROOT/'kexts/BigSurfWiFi/src/ItlMld.cpp',owned/'tests/MlRsnExchange.inc',owned/'tests/Wpa2TestBridge.h',owned/'DriverConnection.h',Path(__file__).resolve(),dependency/'build.json']
    tracked+=list((ROOT/'kexts/BigSurfWiFi/src').glob('*.hpp'))+list((ROOT/'kexts/BigSurfWiFi/src').glob('*.h'))
    record={'exit_code':run.returncode,'hardware_tested':False,'scope':'real upstream RSN and BigSurf backend/production kernel helpers; substituted IOKit, firmware TX and hardware decryption; SME orchestration and native driver lifecycle not executed',
            'dependency_commit':manifest['commit'],'binary_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),
            'inputs':{str(path):hashlib.sha256(path.read_bytes()).hexdigest() for path in tracked},'stdout':run.stdout,'stderr':run.stderr}
    record['ml_rsn']={'exit_code':ml_run.returncode,'stdout':ml_run.stdout,'stderr':ml_run.stderr,
                      'binary_sha256':hashlib.sha256(ml_binary.read_bytes()).hexdigest(),
                      'scope':'two SAE H2E peers, pinned RSN, backend and production kext EAPOL/key/port members with firmware double'}
    (output/'tests.json').write_text(json.dumps(record,indent=2)+'\n');print(run.stdout,end='');print(run.stderr,end='')
    if ml_run.returncode or 'PASS MlRsnExchangeTests checks=' not in ml_run.stdout:raise SystemExit('ML RSN integration failure')
    if run.returncode or 'PASS Wpa2ExchangeTests checks=' not in run.stdout:raise SystemExit('WPA2 integration failure')

if __name__=='__main__':main()
