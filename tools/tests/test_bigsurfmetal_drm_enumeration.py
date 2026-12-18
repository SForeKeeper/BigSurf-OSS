"""Apply the Metal libdrm patches and test the real drmGetDevices2 decision path."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
USERLAND = Path(os.environ.get('BSXE_XE_USERLAND', ROOT / 'build/xe-userland-005'))
PATCHES = ROOT / 'userspace/BigSurfMetal/patches'
PREFIX = r'''
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define __APPLE__ 1
#define drm_public
#define MAX_DRM_NODES 8
#define DRM_DIR_NAME "/dev/dri"
#define DRM_NODE_PRIMARY 0
#define DRM_NODE_RENDER 2
#define MIN2(a,b) ((a)<(b)?(a):(b))
#define BS_DRM_DIAG(...) ((void)0)
typedef struct device { int value; } *drmDevicePtr;
static struct device device;
static int mode, index_, fallback_calls;
static struct dirent entry;
static int drm_device_validate_flags(uint32_t flags) { return flags != 0; }
static DIR *fake_opendir(const char *path) { (void)path; index_=0; return (DIR *)&entry; }
static struct dirent *fake_readdir(DIR *dir) {
 (void)dir; if (mode == 4 || index_++ >= (mode == 3 ? 2 : 1)) return NULL;
 strcpy(entry.d_name, mode == 3 && index_ == 2 ? "card0" : "renderD128"); return &entry;
}
static int fake_closedir(DIR *dir) { (void)dir; return 0; }
#define opendir fake_opendir
#define readdir fake_readdir
#define closedir fake_closedir
static int process_device(drmDevicePtr *out, const char *name, int subsystem, bool info, uint32_t flags, bool *denied) {
 (void)subsystem; (void)info; (void)flags;
 if (mode == 3 && !strcmp(name,"renderD128")) { *out=&device; return 0; }
 errno = mode == 0 || mode == 3 ? EACCES : mode == 1 ? EPERM : mode == 5 ? ENOENT : EIO;
 if (mode != 5 && (errno == EACCES || errno == EPERM)) *denied = true;
 return mode == 5 ? -1 : -errno;
}
static void drmFoldDuplicatedDevices(drmDevicePtr *list, int count) { (void)list; (void)count; }
static void drmFreeDevice(drmDevicePtr *d) { *d=NULL; }
static int drm_darwin_sandbox_devices(uint32_t flags, drmDevicePtr out[], int max) {
 (void)flags; (void)out; (void)max; ++fallback_calls; if (mode == 1) { errno=EACCES; return -EACCES; } return 1;
}
'''
SUFFIX = r'''
int main(void) {
 drmDevicePtr output[8];
 mode=0; fallback_calls=0; assert(drmGetDevices2(0,output,8)==1 && fallback_calls==1);
 mode=1; fallback_calls=0; assert(drmGetDevices2(0,output,8)==-EACCES && errno==EACCES && fallback_calls==1);
 mode=2; fallback_calls=0; assert(drmGetDevices2(0,output,8)==0 && fallback_calls==0);
 mode=3; fallback_calls=0; assert(drmGetDevices2(0,output,8)==1 && fallback_calls==0 && output[0]==&device);
 mode=4; fallback_calls=0; assert(drmGetDevices2(0,output,8)==0 && fallback_calls==0);
 mode=5; fallback_calls=0; assert(drmGetDevices2(0,output,8)==0 && fallback_calls==0);
 puts("denied-node enumeration PASS"); return 0;
}
'''


class EnumerationTests(unittest.TestCase):
    def test_actual_process_device_denial_classification(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); (root/'xf86drm.c').write_bytes((USERLAND/'src/libdrm/xf86drm.c').read_bytes())
            for name in ('9003-libdrm-bigsurf-accel.patch','9004-libdrm-windowserver-diagnostic.patch','9005-libdrm-denied-node-fallback.patch'):
                subprocess.run(['/usr/bin/patch','-p1','-i',str(PATCHES/name)],cwd=root,check=True,capture_output=True)
            source=(root/'xf86drm.c').read_text(); start=source.index('static int\nprocess_device('); end=source.index('\n/* Consider devices',start)
            prefix = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#define DRM_DIR_NAME "/dev/dri"
#define PATH_MAX 1024
#define ALIGN(a,b) (((a)+(b)-1)&~((b)-1))
#define DRM_BUS_PCI 0
#define DRM_BUS_VIRTIO 1
#define DRM_BUS_USB 2
#define DRM_BUS_PLATFORM 3
#define DRM_BUS_HOST1X 4
#define DRM_BUS_FAUX 5
#define major(x) (1)
#define minor(x) (1)
#define stat(p,s) fake_stat(p,s)
static int mode;
typedef void *drmDevicePtr;
static int drmGetNodeType(const char *n){(void)n;return mode==0?-1:0;}
static int drmGetMaxNodeName(void){return 128;}
static int fake_stat(const char *p,struct stat *s){(void)p;s->st_rdev=0;s->st_mode=S_IFCHR;return mode==1?-1:0;}
static bool drmNodeIsDRM(unsigned a,unsigned b){(void)a;(void)b;return mode!=2;}
static int drmParseSubsystemType(unsigned a,unsigned b){(void)a;(void)b;return DRM_BUS_PCI;}
static int drmProcessPciDevice(drmDevicePtr *d,const char*n,int t,unsigned a,unsigned b,bool f,uint32_t g){(void)d;(void)n;(void)t;(void)a;(void)b;(void)f;(void)g;return mode==3?-EACCES:mode==4?-EPERM:mode==5?-EIO:0;}
#define drmProcessUsbDevice drmProcessPciDevice
#define drmProcessPlatformDevice drmProcessPciDevice
#define drmProcessHost1xDevice drmProcessPciDevice
#define drmProcessFauxDevice drmProcessPciDevice
'''
            suffix = r'''
int main(void){drmDevicePtr d=0;bool denied;
 for(mode=0;mode<6;mode++){denied=false;int rc=process_device(&d,"renderD128",-1,true,0,&denied);
  if(mode<3){assert(rc==-1 && !denied);}else if(mode==3){assert(rc==-EACCES && denied);}else if(mode==4){assert(rc==-EPERM && denied);}else{assert(rc==-EIO && !denied);}}
 denied=false;mode=3;assert(process_device(&d,"renderD128",-1,true,0,NULL)==-EACCES);return 0;}
'''
            test=root/'process.c'; test.write_text(prefix+source[start:end]+suffix); binary=root/'process'
            subprocess.run(['xcrun','clang','-std=c17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(test),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True)

    def test_actual_enumeration(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'xf86drm.c').write_bytes((USERLAND / 'src/libdrm/xf86drm.c').read_bytes())
            for name in ('9003-libdrm-bigsurf-accel.patch', '9004-libdrm-windowserver-diagnostic.patch',
                         '9005-libdrm-denied-node-fallback.patch'):
                subprocess.run(['/usr/bin/patch', '-p1', '-i', str(PATCHES / name)], cwd=root, check=True,
                               capture_output=True, text=True)
            text = (root / 'xf86drm.c').read_text()
            start = text.index('drm_public int drmGetDevices2(')
            end = text.index('\n/**', start)
            harness = root / 'enumeration.c'
            harness.write_text(PREFIX + text[start:end] + SUFFIX)
            binary = root / 'enumeration'
            subprocess.run(['xcrun', 'clang', '-std=c17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(harness), '-o', str(binary)],
                           check=True, capture_output=True, text=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn('denied-node enumeration PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
