/* Prints the userspace side of the uAPI ABI bsxe-xe uses (sizes, offsets and command words) as one JSON line, so the
 * build can compare x86_64 with arm64 and tools/tests/test_bsxe_xe_tool.py can compare both with literals. */
#include <stddef.h>
#include <stdio.h>

#include "../include/bsxe_drm_uapi.h"
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"

#define SIZE(t) printf("%s\"%s\":%zu", first ? "" : ",", #t, sizeof(struct t)), first = 0
#define OFF(t, f) printf(",\"%s.%s\":%zu", #t, #f, offsetof(struct t, f))
#define CMD(c) printf("%s\"%s\":%lu", first ? "" : ",", #c, (unsigned long)(c)), first = 0

int main(void)
{
    int first = 1;
#if defined(__x86_64__)
    printf("{\"arch\":\"x86_64\",\"sizes\":{");
#elif defined(__arm64__)
    printf("{\"arch\":\"arm64\",\"sizes\":{");
#else
    printf("{\"arch\":\"other\",\"sizes\":{");
#endif
    SIZE(drm_version);
    SIZE(drm_gem_close);
    SIZE(drm_get_cap);
    SIZE(drm_prime_handle);
    SIZE(drm_pciinfo);
    SIZE(drm_syncobj_create);
    SIZE(drm_syncobj_destroy);
    SIZE(drm_syncobj_handle);
    SIZE(drm_syncobj_wait);
    SIZE(drm_syncobj_array);
    SIZE(drm_syncobj_eventfd);
    SIZE(drm_xe_device_query);
    SIZE(drm_xe_engine_class_instance);
    SIZE(drm_xe_engine);
    SIZE(drm_xe_query_engines);
    SIZE(drm_xe_mem_region);
    SIZE(drm_xe_gt);
    SIZE(drm_xe_gem_create);
    SIZE(drm_xe_gem_mmap_offset);
    SIZE(drm_xe_vm_create);
    SIZE(drm_xe_vm_destroy);
    SIZE(drm_xe_vm_bind_op);
    SIZE(drm_xe_vm_bind);
    SIZE(drm_xe_exec_queue_create);
    SIZE(drm_xe_exec_queue_destroy);
    SIZE(drm_xe_sync);
    SIZE(drm_xe_exec);
    SIZE(drm_xe_wait_user_fence);
    SIZE(drm_xe_observation_param);
    SIZE(nmx_drm_mmap);
    SIZE(nmx_drm_munmap);
    SIZE(nmx_drm_sysfs_get);
    OFF(drm_xe_vm_bind, bind);
    OFF(drm_xe_vm_bind, num_syncs);
    OFF(drm_xe_vm_bind_op, addr);
    OFF(drm_xe_sync, addr);
    OFF(drm_xe_exec, address);
    OFF(drm_xe_wait_user_fence, timeout);
    OFF(drm_version, name);
    OFF(drm_pciinfo, vendor_id);
    printf("},\"cmds\":{");
    first = 1;
    CMD(DRM_IOCTL_VERSION);
    CMD(DRM_IOCTL_GEM_CLOSE);
    CMD(DRM_IOCTL_GET_CAP);
    CMD(DRM_IOCTL_GET_PCIINFO);
    CMD(DRM_IOCTL_PRIME_HANDLE_TO_FD);
    CMD(DRM_IOCTL_PRIME_FD_TO_HANDLE);
    CMD(DRM_IOCTL_SYNCOBJ_CREATE);
    CMD(DRM_IOCTL_SYNCOBJ_DESTROY);
    CMD(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD);
    CMD(DRM_IOCTL_SYNCOBJ_WAIT);
    CMD(DRM_IOCTL_SYNCOBJ_EVENTFD);
    CMD(DRM_IOCTL_XE_DEVICE_QUERY);
    CMD(DRM_IOCTL_XE_GEM_CREATE);
    CMD(DRM_IOCTL_XE_GEM_MMAP_OFFSET);
    CMD(DRM_IOCTL_XE_VM_CREATE);
    CMD(DRM_IOCTL_XE_VM_DESTROY);
    CMD(DRM_IOCTL_XE_VM_BIND);
    CMD(DRM_IOCTL_XE_EXEC_QUEUE_CREATE);
    CMD(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY);
    CMD(DRM_IOCTL_XE_EXEC);
    CMD(DRM_IOCTL_XE_WAIT_USER_FENCE);
    CMD(DRM_IOCTL_XE_OBSERVATION);
    CMD(NMX_DRM_IOCTL_MMAP);
    CMD(NMX_DRM_IOCTL_MUNMAP);
    CMD(NMX_DRM_IOCTL_SYSFS_GET);
    CMD(NMX_DRM_IOCTL_SYSFS_PUT);
    CMD(NMX_DRM_IOCTL_DEBUG_DUMP);
    printf("}}\n");
    return 0;
}
