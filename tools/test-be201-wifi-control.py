#!/usr/bin/env python3
"""Test production userspace IPC code with IOKit calls replaced; no device access."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
ROOT=Path(__file__).resolve().parent.parent

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--supplicant-build',type=Path)
    args=p.parse_args();output=args.output.resolve()
    if output==ROOT/'refs' or ROOT/'refs' in output.parents:raise SystemExit('Cannot write in refs/')
    output.mkdir(parents=True,exist_ok=False)
    source=ROOT/'userspace/BigSurfSupplicant'
    inputs=[source/'DriverConnection.c',source/'tests/DriverConnectionTests.c']
    binary=output/'DriverConnectionTests'
    env=dict(os.environ,TMPDIR=str(output),ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    command=['xcrun','clang','-Wall','-Wextra','-Werror','-Wno-deprecated-declarations',
             '-fsanitize=address,undefined','-fno-omit-frame-pointer',
             '-I',str(ROOT/'kexts/BigSurfWiFi/src'),'-I',str(source),*map(str,inputs),
             '-framework','IOKit','-framework','CoreFoundation','-o',str(binary)]
    subprocess.run(command,env=env,check=True)
    run=subprocess.run([str(binary)],env=env,text=True,capture_output=True)
    inputs += [source/'DriverConnection.h',source/'ScanDisplay.h',ROOT/'kexts/BigSurfWiFi/src/SupplicantABI.h',Path(__file__).resolve()]
    report={'exit_code':run.returncode,'stdout':run.stdout,'stderr':run.stderr,
            'scope':'production userspace transport with substituted IOKit boundary; no kernel or hardware execution',
            'hardware_tested':False,'inputs':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}}
    (output/'tests.json').write_text(json.dumps(report,indent=2)+'\n')
    print(run.stdout,end='');print(run.stderr,end='')
    if run.returncode or not run.stdout.startswith('PASS DriverConnectionTests checks='):
        raise SystemExit('Userspace IPC test failure')
    if args.supplicant_build:
        dependency=args.supplicant_build.resolve()
        if dependency==ROOT/'refs' or ROOT/'refs' in dependency.parents:
            raise SystemExit('Tests cannot use reference code')
        manifest=json.loads((dependency/'build.json').read_text())
        # source_hashes describe pristine upstream inputs. The builder records
        # exact post-patch hashes separately (driver registration, SME, etc.).
        # Verify those too, including new adapter files absent from upstream.
        adaptations=manifest.get('adaptations',{})
        for path,expected in manifest['source_hashes'].items():
            target=dependency/'source'/path
            expected=adaptations.get('source/'+path,expected)
            if hashlib.sha256(target.read_bytes()).hexdigest()!=expected:
                raise SystemExit('Dependency differs from recorded build: '+path)
        for path,expected in adaptations.items():
            if hashlib.sha256((dependency/path).read_bytes()).hexdigest()!=expected:
                raise SystemExit('Adaptation differs from recorded build: '+path)
        backend_inputs=[source/'driver_bigsurf.c',source/'tests/BackendTests.c']
        backend_binary=output/'BackendTests'
        command=['xcrun','clang','-Wall','-Wextra','-Werror','-Wno-deprecated-declarations',
                 '-fsanitize=address,undefined','-fno-omit-frame-pointer',
                 '-isystem',str(dependency/'source/src'),'-isystem',str(dependency/'source/src/utils'),
                 '-I',str(ROOT/'kexts/BigSurfWiFi/src'),'-I',str(source),*map(str,backend_inputs),
                 '-o',str(backend_binary)]
        subprocess.run(command,env=env,check=True)
        run=subprocess.run([str(backend_binary)],env=env,text=True,capture_output=True)
        report={'exit_code':run.returncode,'stdout':run.stdout,'stderr':run.stderr,
                'scope':'production wpa driver backend with substituted device, allocator, clock and eloop boundaries',
                'hardware_tested':False,'dependency_commit':manifest['commit'],
                'inputs':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in backend_inputs}}
        (output/'backend-tests.json').write_text(json.dumps(report,indent=2)+'\n')
        print(run.stdout,end='');print(run.stderr,end='')
        if run.returncode or not run.stdout.startswith('PASS BackendTests checks='):
            raise SystemExit('Supplicant backend test failure')
        l2_inputs=[source/'l2_packet_bigsurf.c',source/'tests/L2IdentityTests.c']
        l2_binary=output/'L2IdentityTests'
        command=['xcrun','clang','-Wall','-Wextra','-Werror','-Wno-deprecated-declarations',
                 '-fsanitize=address,undefined','-fno-omit-frame-pointer',
                 '-isystem',str(dependency/'source/src'),'-isystem',str(dependency/'source/src/utils'),
                 '-I',str(dependency/'source/src/l2_packet'),*map(str,l2_inputs),'-o',str(l2_binary)]
        subprocess.run(command,env=env,check=True)
        run=subprocess.run([str(l2_binary)],env=env,text=True,capture_output=True,timeout=10)
        report={'exit_code':run.returncode,'stdout':run.stdout,'stderr':run.stderr,'hardware_tested':False,
                'scope':'production control-port identity adapter; raw sockets are unsupported',
                'inputs':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in l2_inputs}}
        (output/'l2-tests.json').write_text(json.dumps(report,indent=2)+'\n')
        print(run.stdout,end='');print(run.stderr,end='')
        if run.returncode or not run.stdout.startswith('PASS L2IdentityTests checks='):
            raise SystemExit('Supplicant L2 identity test failure')
if __name__=='__main__':main()
