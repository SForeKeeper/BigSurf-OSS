#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Independent literal HID-over-I2C protocol fixtures, compiled under ASan/UBSan."""
import argparse, hashlib, json, subprocess, tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
TEST=r'''
#include <cassert>
#include <cstring>
#include "HIDProtocol.hpp"
struct MockTransport {
 const uint8_t* reply;int result;unsigned calls=0;
 int writeReadI2C(uint8_t* w, unsigned wl, uint8_t* r, unsigned rl) {
  ++calls;assert(wl==2 && rl==30);assert(w[0]==0xcd && w[1]==0xab);
  if(!result)memcpy(r,reply,30);return result;
 }
};
int main() {
 // Fixed synthetic HID 1.0 descriptor; Microsoft vendor, arbitrary test product.
 const uint8_t known[30]={30,0,0,1,0x20,0,0x21,0,0x22,0,64,0,0x23,0,0,0,0x24,0,0x25,0,0x14,0x14,0x34,0x12,1,0,0,0,0,0};
 assert(BigSurfHID::valid(known,30));
 uint8_t fetched[30]={};MockTransport transport{known,0};
 assert(BigSurfHID::fetchDescriptor(transport,0xabcd,fetched)==0);assert(transport.calls==1);assert(!memcmp(fetched,known,30));
 transport.result=-7;assert(BigSurfHID::fetchDescriptor(transport,0xabcd,fetched)==-7);assert(transport.calls==2);
 for(unsigned n=0;n<30;++n)assert(!BigSurfHID::valid(known,n));
 assert(!BigSurfHID::valid(known,31));
 uint8_t d[30];
 for(unsigned offset: {0u,2u,4u,6u,8u,10u,16u,18u,20u,22u}) {
   memcpy(d,known,30); d[offset]=d[offset+1]=0; assert(!BigSurfHID::valid(d,30));
 }
 for(unsigned offset: {4u,10u,14u}) {memcpy(d,known,30);d[offset]=1;d[offset+1]=16;assert(!BigSurfHID::valid(d,30));}
 for(unsigned offset: {20u,22u}) {memcpy(d,known,30);d[offset]=d[offset+1]=255;assert(!BigSurfHID::valid(d,30));}
 // Reserved bytes are not checked (Linux checks bcdVersion and length only).
 for(unsigned offset=26;offset<30;++offset){memcpy(d,known,30);d[offset]=1;assert(BigSurfHID::valid(d,30));}
 memcpy(d,known,30);d[20]=0xf3;d[21]=4;d[22]=0x74;d[23]=0x43;
 assert(BigSurfHID::knownIdentity(d,false));assert(!BigSurfHID::knownIdentity(d,true));
 d[22]=0x75;assert(BigSurfHID::knownIdentity(d,true));assert(!BigSurfHID::knownIdentity(d,false));
 d[21]=5;assert(!BigSurfHID::knownIdentity(d,true));
 uint8_t b[4];
 const uint8_t reset[]={0x34,0x12,0,1},on[]={0x34,0x12,0,8},sleep[]={0x34,0x12,1,8};
 BigSurfHID::command(b,0x1234,1);assert(!memcmp(b,reset,4));
 BigSurfHID::command(b,0x1234,8);assert(!memcmp(b,on,4));
 BigSurfHID::command(b,0x1234,8,1);assert(!memcmp(b,sleep,4));
 const uint8_t zero[]={0,0},packet[]={0x34,0x12};assert(BigSurfHID::word(zero)==0);assert(BigSurfHID::word(packet)==0x1234);
}
'''.replace('#include <cstring>','#include <cstring>\n#include <initializer_list>')
def main():
 p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path);a=p.parse_args()
 with tempfile.TemporaryDirectory(prefix='bigsurf-hid-probe-') as temporary:
  source=Path(temporary)/'test.cpp';source.write_text(TEST);binary=Path(temporary)/'test'
  command=['xcrun','clang++','-std=c++14','-fsanitize=address,undefined','-I',str(ROOT/'drivers/LPSS/I2C/Qualification'),str(source),'-o',str(binary)]
  subprocess.run(command,check=True);subprocess.run([str(binary)],check=True)
 if a.evidence:a.evidence.write_text(json.dumps({'verdict':'PASS','coverage':'literal descriptor bounds and identity fields; reset/power command byte oracle; zero input length','runtime_IOKit':'not exercised','fixture_sha256':hashlib.sha256(TEST.encode()).hexdigest()},indent=2)+'\n')
 print('PASS HID qualification protocol fixtures (ASan/UBSan)')
if __name__=='__main__':main()
