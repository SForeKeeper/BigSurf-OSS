/*
 * Test-only interposer for libdrm_fd_tests (tools/tests/test_bsxe_libdrm_fd.py, PLAN-ADDENDA A-OV-1): counts the
 * fstat(2) and ioctl(2) calls libdrm makes and stands in for BigSurfXeAccel's IOKit user client, so the staged
 * libdrm's sandbox paths (token, first-EPERM binding, IOKit-only enumeration) run on the build Mac. Loaded with
 * DYLD_INSERT_LIBRARIES (dyld interposing applies to every image but this one). Never shipped.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include "libdrm_fd_interpose.h"

/* drm.h's DRM_IOCTL_GET_PCIINFO (libdrm's xf86drm.c carries the same definition) */
struct fdt_pciinfo {
    uint16_t domain;
    uint8_t bus, dev, func;
    uint16_t vendor_id, device_id, subvendor_id, subdevice_id;
    uint8_t revision_id;
};
#define FDT_IOCTL_GET_PCIINFO _IOR('d', 0x15, struct fdt_pciinfo)
#define FDT_SERVICE ((io_service_t)0x5e5e)
#define FDT_CONN_BASE 0x7000u

static struct bsxe_fdt_counts counts;
static char deny_path[1024];
static int deny_errno;
static int eperm_fd = -1;
static int deny_dri_dir;
static unsigned conn_next;

__attribute__((visibility("default"))) void bsxe_fdt_get(struct bsxe_fdt_counts *out)
{
    *out = counts;
}

__attribute__((visibility("default"))) void bsxe_fdt_deny_open(const char *path, int err)
{
    strlcpy(deny_path, path ? path : "", sizeof(deny_path));
    deny_errno = err;
}

__attribute__((visibility("default"))) void bsxe_fdt_eperm_ioctls(int fd)
{
    eperm_fd = fd;
}

__attribute__((visibility("default"))) void bsxe_fdt_deny_dri_dir(int on)
{
    deny_dri_dir = on;
}

static int fdt_is_conn(io_connect_t conn)
{
    return conn > FDT_CONN_BASE && conn <= FDT_CONN_BASE + conn_next;
}

static int fdt_fstat(int fd, struct stat *st)
{
    counts.fstat++;
    return fstat(fd, st);
}

static int fdt_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);
    counts.ioctl++;
    if (fd == eperm_fd) {
        errno = EPERM;
        return -1;
    }
    return ioctl(fd, request, arg);
}

static int fdt_open(const char *path, int flags, ...)
{
    va_list ap;
    int mode;

    va_start(ap, flags);
    mode = va_arg(ap, int);
    va_end(ap);
    if (deny_path[0] && path && strcmp(path, deny_path) == 0) {
        errno = deny_errno;
        return -1;
    }
    return open(path, flags, mode);
}

static DIR *fdt_opendir(const char *path)
{
    if (deny_dri_dir && path && strcmp(path, "/dev/dri") == 0) {
        errno = EPERM;
        return NULL;
    }
    return opendir(path);
}

static io_service_t fdt_get_matching_service(mach_port_t port, CFDictionaryRef matching)
{
    (void)port;
    if (matching)
        CFRelease(matching);
    return FDT_SERVICE;
}

static kern_return_t fdt_service_open(io_service_t service, task_port_t task, uint32_t type, io_connect_t *conn)
{
    (void)task;
    if (service != FDT_SERVICE || type != 'BSXD')
        return kIOReturnUnsupported;
    *conn = FDT_CONN_BASE + ++conn_next;
    counts.uc_open++;
    return KERN_SUCCESS;
}

static kern_return_t fdt_object_release(io_object_t object)
{
    if (object == FDT_SERVICE)
        return KERN_SUCCESS;
    return IOObjectRelease(object);
}

static kern_return_t fdt_service_close(io_connect_t conn)
{
    if (!fdt_is_conn(conn))
        return IOServiceClose(conn);
    counts.uc_close++;
    return KERN_SUCCESS;
}

static kern_return_t fdt_call_method(mach_port_t conn, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
                                     const void *inputStruct, size_t inputStructCnt, uint64_t *output,
                                     uint32_t *outputCnt, void *outputStruct, size_t *outputStructCnt)
{
    if (!fdt_is_conn(conn))
        return IOConnectCallMethod(conn, selector, input, inputCnt, inputStruct, inputStructCnt, output, outputCnt,
                                   outputStruct, outputStructCnt);
    counts.uc_call++;
    counts.uc_last = conn;
    if (selector != 0 || inputCnt != 1 || !output || !outputCnt || *outputCnt != 1)
        return kIOReturnBadArgument;
    output[0] = 0;
    if (input[0] == FDT_IOCTL_GET_PCIINFO && outputStruct && outputStructCnt &&
        *outputStructCnt == sizeof(struct fdt_pciinfo)) {
        struct fdt_pciinfo p = { 0, 0, 2, 0, 0x8086, 0x64a0, 0x8086, 0x0001, 4 };
        memcpy(outputStruct, &p, sizeof(p));
    }
    return KERN_SUCCESS;
}

#define INTERPOSE(replacement, replacee)                                                                         \
    __attribute__((used)) static const struct {                                                                  \
        const void *r;                                                                                           \
        const void *e;                                                                                           \
    } interpose_##replacee __attribute__((section("__DATA,__interpose"))) = { (const void *)(uintptr_t)&replacement, \
                                                                             (const void *)(uintptr_t)&replacee }

INTERPOSE(fdt_fstat, fstat);
INTERPOSE(fdt_ioctl, ioctl);
INTERPOSE(fdt_open, open);
INTERPOSE(fdt_opendir, opendir);
INTERPOSE(fdt_get_matching_service, IOServiceGetMatchingService);
INTERPOSE(fdt_service_open, IOServiceOpen);
INTERPOSE(fdt_object_release, IOObjectRelease);
INTERPOSE(fdt_service_close, IOServiceClose);
INTERPOSE(fdt_call_method, IOConnectCallMethod);
