/* SPDX-License-Identifier: MIT */
/*
 * D2 (#98): the command words and argument offsets the uAPI filter (glue/core/UapiFilter) decides on, by name
 * (no numeric literals in the rule table).
 *
 * This header names, it does not define: BSXE_UAPI_CMD_LIST and BSXE_UAPI_LAYOUT_LIST pair each field of
 * struct bsxe_uapi_commands with the macro or struct member of the uAPI headers it holds, and
 * BSXE_UAPI_COMMANDS_FILL(out) expands them in a unit that included those headers. Two units do:
 *   - glue/xnu/uapi/bsxe_uapi_lkpi.c, compiled with the kernel include set (drm-kmod's drm.h, Linux 6.14's
 *     xe_drm.h, NullMoth's nmx_drm_uapi.h), which is what the kernel's ioctl path compares with
 *     (bsxe_uapi_commands_fill(), profile d2 only);
 *   - tests/uapi/HostCommands.c, compiled against the userspace copies of the same headers
 *     (userspace/BigSurfXe/include), for the host suite.
 * Plain C, no includes but <stdint.h>, so the freestanding C++ core can include it too.
 */
#ifndef BSXE_UAPI_CMDS_H
#define BSXE_UAPI_CMDS_H

#include <stdint.h>

/* field, command macro */
#define BSXE_UAPI_CMD_LIST(X)                                          \
    X(version, DRM_IOCTL_VERSION)                                      \
    X(getCap, DRM_IOCTL_GET_CAP)                                       \
    X(setClientCap, DRM_IOCTL_SET_CLIENT_CAP)                          \
    X(gemClose, DRM_IOCTL_GEM_CLOSE)                                   \
    X(getPciinfo, DRM_IOCTL_GET_PCIINFO)                               \
    X(syncobjCreate, DRM_IOCTL_SYNCOBJ_CREATE)                         \
    X(syncobjDestroy, DRM_IOCTL_SYNCOBJ_DESTROY)                       \
    X(syncobjReset, DRM_IOCTL_SYNCOBJ_RESET)                           \
    X(syncobjSignal, DRM_IOCTL_SYNCOBJ_SIGNAL)                         \
    X(syncobjQuery, DRM_IOCTL_SYNCOBJ_QUERY)                           \
    X(syncobjTransfer, DRM_IOCTL_SYNCOBJ_TRANSFER)                     \
    X(syncobjTimelineSignal, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)        \
    X(syncobjWait, DRM_IOCTL_SYNCOBJ_WAIT)                             \
    X(syncobjTimelineWait, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT)            \
    X(xeWaitUserFence, DRM_IOCTL_XE_WAIT_USER_FENCE)                   \
    X(primeHandleToFd, DRM_IOCTL_PRIME_HANDLE_TO_FD)                   \
    X(primeFdToHandle, DRM_IOCTL_PRIME_FD_TO_HANDLE)                   \
    X(syncobjHandleToFd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD)               \
    X(syncobjFdToHandle, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE)               \
    X(syncobjEventfd, DRM_IOCTL_SYNCOBJ_EVENTFD)                       \
    X(xeDeviceQuery, DRM_IOCTL_XE_DEVICE_QUERY)                        \
    X(xeGemCreate, DRM_IOCTL_XE_GEM_CREATE)                            \
    X(xeGemMmapOffset, DRM_IOCTL_XE_GEM_MMAP_OFFSET)                   \
    X(xeVmCreate, DRM_IOCTL_XE_VM_CREATE)                              \
    X(xeVmDestroy, DRM_IOCTL_XE_VM_DESTROY)                            \
    X(xeVmBind, DRM_IOCTL_XE_VM_BIND)                                  \
    X(xeExecQueueCreate, DRM_IOCTL_XE_EXEC_QUEUE_CREATE)               \
    X(xeExecQueueDestroy, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY)             \
    X(xeExecQueueGetProperty, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY)    \
    X(xeExec, DRM_IOCTL_XE_EXEC)                                       \
    X(xeObservation, DRM_IOCTL_XE_OBSERVATION)                         \
    X(nmxMmap, NMX_DRM_IOCTL_MMAP)                                     \
    X(nmxMunmap, NMX_DRM_IOCTL_MUNMAP)                                 \
    X(nmxSysfsGet, NMX_DRM_IOCTL_SYSFS_GET)                            \
    X(nmxSysfsPut, NMX_DRM_IOCTL_SYSFS_PUT)                            \
    X(nmxDebugDump, NMX_DRM_IOCTL_DEBUG_DUMP)                          \
    X(bsxeSurfaceWriteFence, BSXE_DRM_IOCTL_SURFACE_WRITE_FENCE)       \
    X(bsxeTdrCrumb, BSXE_DRM_IOCTL_TDR_CRUMB)                         \
    X(bsxeBootArgs, BSXE_DRM_IOCTL_BOOT_ARGS)

/* field, struct, member: argument offsets the filter reads (wait deadlines, GEM_MMAP_OFFSET flags) */
#define BSXE_UAPI_LAYOUT_LIST(X)                                                   \
    X(syncobjWaitTimeoutOff, drm_syncobj_wait, timeout_nsec)                       \
    X(syncobjTimelineWaitTimeoutOff, drm_syncobj_timeline_wait, timeout_nsec)      \
    X(ufenceFlagsOff, drm_xe_wait_user_fence, flags)                               \
    X(ufenceTimeoutOff, drm_xe_wait_user_fence, timeout)                           \
    X(gemMmapOffsetFlagsOff, drm_xe_gem_mmap_offset, flags)

struct bsxe_uapi_commands {
#define BSXE_UAPI_CMD_FIELD(name, def) uint32_t name;
    BSXE_UAPI_CMD_LIST(BSXE_UAPI_CMD_FIELD)
#undef BSXE_UAPI_CMD_FIELD
#define BSXE_UAPI_LAYOUT_FIELD(name, type, member) uint32_t name;
    BSXE_UAPI_LAYOUT_LIST(BSXE_UAPI_LAYOUT_FIELD)
#undef BSXE_UAPI_LAYOUT_FIELD
    uint32_t ufenceFlagsSize;     /* sizeof drm_xe_wait_user_fence.flags (2 in 6.14) */
    uint32_t ufenceAbstimeFlag;   /* DRM_XE_UFENCE_WAIT_FLAG_ABSTIME */
};

/* Expands in a unit that included drm.h, xe_drm.h and nmx_drm_uapi.h (and <stddef.h> for offsetof). */
#define BSXE_UAPI_CMD_FILL_ONE(name, def) (out)->name = (uint32_t)(def);
#define BSXE_UAPI_LAYOUT_FILL_ONE(name, type, member) (out)->name = (uint32_t)offsetof(struct type, member);
#define BSXE_UAPI_COMMANDS_FILL(out)                                                                    \
    do {                                                                                                \
        BSXE_UAPI_CMD_LIST(BSXE_UAPI_CMD_FILL_ONE)                                                      \
        BSXE_UAPI_LAYOUT_LIST(BSXE_UAPI_LAYOUT_FILL_ONE)                                                \
        (out)->ufenceFlagsSize = (uint32_t)sizeof(((struct drm_xe_wait_user_fence *)0)->flags);        \
        (out)->ufenceAbstimeFlag = (uint32_t)(DRM_XE_UFENCE_WAIT_FLAG_ABSTIME);                         \
    } while (0)

#ifdef __cplusplus
extern "C" {
#endif
/* Fills *out from the headers the unit was compiled with; returns 0. */
int bsxe_uapi_commands_fill(struct bsxe_uapi_commands *out);
#ifdef __cplusplus
}
#endif

#endif
