#!/usr/bin/env python3
"""Build the private supplicant IOKit transport and diagnostic CLI; never run it."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
ROOT=Path(__file__).resolve().parent.parent

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    output=args.output.resolve()
    if ROOT/'refs' in output.parents or output==ROOT/'refs':
        raise SystemExit('Output must not be inside refs/')
    output.mkdir(parents=True,exist_ok=False)
    source=ROOT/'userspace/BigSurfSupplicant'
    binary=output/'bigsurf-wifictl'
    paths=[source/'DriverConnection.c',source/'driverctl.c']
    command=['xcrun','clang','-target','x86_64-apple-macos11.0','-Wall','-Wextra','-Werror',
             '-Wno-deprecated-declarations','-I',str(ROOT/'kexts/BigSurfWiFi/src'),
             *map(str,paths),'-framework','IOKit','-framework','CoreFoundation','-o',str(binary)]
    subprocess.run(command,env=dict(os.environ,TMPDIR=str(output)),check=True)
    subprocess.run(['lipo',str(binary),'-verify_arch','x86_64'],check=True)
    paths += [source/'DriverConnection.h',source/'ScanDisplay.h',ROOT/'kexts/BigSurfWiFi/src/SupplicantABI.h',Path(__file__).resolve()]
    manifest={'architecture':'x86_64','hardware_tested':False,'binary_sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),
              'inputs':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in paths}}
    (output/'build.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print(binary)
if __name__=='__main__':main()
