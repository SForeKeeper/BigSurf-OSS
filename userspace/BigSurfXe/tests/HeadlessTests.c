// Exercise headless.c against a deterministic IOKit fake, including each failure cleanup.
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"
int bsxe_headless_probe(void);
static int scenario, matches, opens, structs, methods, releases, closed_device, closed_drm;
void *IOServiceMatching(const char *name) { assert(strcmp(name,"BigSurfAccel")==0); ++matches; return (void *)1; }
io_service_t IOServiceGetMatchingService(int port, void *matching) { assert(port==0 && matching); return scenario==1 ? 0 : 10; }
int mach_task_self(void) { return 42; }
kern_return_t IOServiceOpen(io_service_t service,int task,uint32_t type,io_connect_t *out) {
 assert(service==10 && task==42); ++opens; assert(type==(opens==1 ? 5u : 0x42535844u));
 if ((scenario==2 && opens==1) || (scenario==5 && opens==2)) return 1;
 *out=opens==1 ? 20 : 30; return 0;
}
kern_return_t IOConnectCallStructMethod(io_connect_t c,uint32_t selector,const void *in,size_t n,void *out,size_t *size) {
 ++structs; assert(c==20 && selector==0 && !in && !n && *size==64); memset(out,0xab,64);
 if (scenario==3) return 1;
 if (scenario==4) *size=63;
 return 0;
}
kern_return_t IOConnectCallMethod(io_connect_t c,uint32_t selector,const uint64_t *scalar,uint32_t count,const void *in,size_t n,uint64_t *err,uint32_t *outcount,void *out,size_t *outsize) {
 ++methods; assert(c==30 && selector==0 && count==1 && *scalar==DRM_IOCTL_XE_DEVICE_QUERY);
 assert(n==sizeof(struct drm_xe_device_query) && *outsize==n && *outcount==1 && in==out);
 struct drm_xe_device_query *q=out; assert(q->query==DRM_XE_DEVICE_QUERY_CONFIG); q->size=scenario==7 ? 0 : 128;
 *err=scenario==8 ? 5 : 0;
 if (scenario==6) return 1;
 return 0;
}
int IOServiceClose(io_connect_t c) { if(c==20) ++closed_device; else { assert(c==30); ++closed_drm; } return 0; }
int IOObjectRelease(io_service_t s) { assert(s==10); ++releases; return 0; }
int main(int argc,char **argv) {
 assert(argc==2); scenario=atoi(argv[1]); int rc=bsxe_headless_probe(); assert(rc==(scenario ? 3 : 0));
 assert(matches==1); assert(releases==(scenario==1 ? 0 : 1));
 assert(closed_device==(scenario>=3 || scenario==0));
 assert(closed_drm==(scenario>=6 || scenario==0));
 assert(opens==(scenario==1 ? 0 : (scenario>=5 || scenario==0 ? 2 : 1)));
 assert(structs==(scenario==1 || scenario==2 ? 0 : 1));
 assert(methods==(scenario>=6 || scenario==0)); return 0;
}
