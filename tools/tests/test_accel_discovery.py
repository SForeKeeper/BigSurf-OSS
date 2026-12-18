import subprocess, tempfile, unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class Lifecycle(unittest.TestCase):
 def test_actual_start_and_stop(self):
  source=(ROOT/'kexts/BigSurfAccel/src/Accelerator.cpp').read_text()
  methods=source[source.index('bool BigSurfAccel::start('):source.index('// The family passes OSDynamicCast')]
  fixture=(ROOT/'kexts/BigSurfAccel/tests/DiscoveryLifecycleTests.cpp').read_text().replace('// ACTUAL_METHODS',methods)
  with tempfile.TemporaryDirectory() as tmp:
   path=Path(tmp)/'test.cpp'; path.write_text(fixture); binary=Path(tmp)/'test'
   subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined',str(path),'-o',str(binary)],check=True)
   subprocess.run([str(binary)],check=True,env={'ASAN_OPTIONS':'detect_leaks=0'})

 def test_actual_process_admission(self):
  source=(ROOT/'userspace/BigSurfMetal/plugin/NVMTLDevice.m').read_text()
  body=source[source.index('static bool nvmtl_process_is_allowed('):source.index('\n@implementation BigSurfMTLDevice')]
  prefix = r'''
#include <cassert>
#include <cstring>
using mach_port_t=int; using CFTypeRef=void*;
static const char *name; static bool ready;
static int yes; static void *kCFBooleanTrue=&yes, *kCFAllocatorDefault=nullptr;
#define getprogname() name
#define nvlog(...) ((void)0)
#define CFSTR(x) (x)
static void CFRelease(void*){}
static void *IORegistryEntryCreateCFProperty(int,const char *key,void*,int){
 return !strcmp(key,"BigSurfPresentationReady") && ready ? &yes : nullptr;
}
'''
  suffix = r'''
int main(){ name=nullptr; assert(!nvmtl_process_is_allowed(1)); name="ordinary"; assert(nvmtl_process_is_allowed(1));
 name="WindowServer"; assert(!nvmtl_process_is_allowed(1)); ready=true; assert(nvmtl_process_is_allowed(1)); }
'''
  code=prefix+body+suffix
  with tempfile.TemporaryDirectory() as tmp:
   path=Path(tmp)/'test.cpp'; path.write_text(code); binary=Path(tmp)/'test'
   subprocess.run(['clang++','-std=c++17',str(path),'-o',str(binary)],check=True)
   subprocess.run([str(binary)],check=True)


if __name__ == '__main__':
    unittest.main()
