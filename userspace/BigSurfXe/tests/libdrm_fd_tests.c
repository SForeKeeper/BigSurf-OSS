/*
 * Host test of the staged libdrm's Darwin fd binding (libdrm 9002, PLAN-ADDENDA A-OV-1/A-OV-2), run by
 * tools/tests/test_bsxe_libdrm_fd.py as x86_64 under Rosetta with libdrm_fd_interpose.dylib inserted. Prints one
 * JSON line: per scenario the fstat/ioctl/IOKit-client call counts libdrm made, and the facts the test checks.
 * drmNmxClose is looked up with dlsym, so the same binary also measures a libdrm without it (build 004 and older).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86drm.h>

#include "libdrm_fd_interpose.h"

#define CALLS 1000
#define NODE "/dev/dri/renderD128"
/* any request libdrm passes through unchanged; the stand-in client answers every one with errno 0 */
#define REQUEST DRM_IOCTL_GET_CAP

static int (*nmx_close)(int);
static struct bsxe_fdt_counts mark;

static void begin(void)
{
    bsxe_fdt_get(&mark);
}

/* counts since begin() */
static void delta(struct bsxe_fdt_counts *d)
{
    struct bsxe_fdt_counts now;

    bsxe_fdt_get(&now);
    d->fstat = now.fstat - mark.fstat;
    d->ioctl = now.ioctl - mark.ioctl;
    d->uc_open = now.uc_open - mark.uc_open;
    d->uc_call = now.uc_call - mark.uc_call;
    d->uc_close = now.uc_close - mark.uc_close;
    d->uc_last = now.uc_last;
}

static void put_counts(const char *name, const struct bsxe_fdt_counts *d, int first)
{
    printf("%s\"%s\":{\"fstat\":%lu,\"ioctl\":%lu,\"uc_open\":%lu,\"uc_call\":%lu,\"uc_close\":%lu}", first ? "" : ",",
           name, d->fstat, d->ioctl, d->uc_open, d->uc_call, d->uc_close);
}

static int drm_close(int fd)
{
    return nmx_close ? nmx_close(fd) : close(fd);
}

static int ioctls(int fd, int n, int *last_errno)
{
    struct drm_get_cap cap = { DRM_CAP_SYNCOBJ, 0 };
    int ok = 0;

    *last_errno = 0;
    for (int i = 0; i < n; i++) {
        if (drmIoctl(fd, REQUEST, &cap) == 0)
            ok++;
        else
            *last_errno = errno;
    }
    return ok;
}

static int is_fifo(int fd)
{
    struct stat st;

    return fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode);
}

int main(void)
{
    struct bsxe_fdt_counts open_d, calls_d, info_d, close_d, d;
    drmDevicePtr dev = NULL, devs[4];
    int fd, fd2, ok, err, n;

    nmx_close = (int (*)(int))dlsym(RTLD_DEFAULT, "drmNmxClose");
    printf("{\"calls\":%d,\"drmNmxClose\":%s", CALLS, nmx_close ? "true" : "false");

    /* unbound: an fd libdrm never bound goes straight to ioctl(2) */
    fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    begin();
    ok = ioctls(fd, CALLS, &err);
    delta(&calls_d);
    close(fd);
    printf(",\"unbound\":{\"ok\":%d,\"errno\":%d,", ok, err);
    put_counts("calls", &calls_d, 1);
    printf("}");

    /* token: the node is denied, drmNmxOpen returns a pipe bound to a client; every ioctl goes to that client */
    bsxe_fdt_deny_open(NODE, EACCES);
    begin();
    fd = drmNmxOpen(NODE, O_RDWR | O_CLOEXEC);
    delta(&open_d);
    begin();
    ok = ioctls(fd, CALLS, &err);
    delta(&calls_d);
    begin();
    n = drmGetDevice2(fd, 0, &dev);
    delta(&info_d);
    printf(",\"token\":{\"fd\":%d,\"fifo\":%s,\"cloexec\":%s,\"ok\":%d,\"errno\":%d,\"get_device\":%d", fd,
           fd >= 0 && is_fifo(fd) ? "true" : "false", fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) ? "true" : "false",
           ok, err, n);
    if (n == 0 && dev) {
        printf(",\"node\":\"%s\",\"render\":%s,\"vendor\":%u,\"device\":%u",
               (dev->available_nodes & (1 << DRM_NODE_RENDER)) ? dev->nodes[DRM_NODE_RENDER] : "",
               (dev->available_nodes & (1 << DRM_NODE_RENDER)) ? "true" : "false",
               dev->deviceinfo.pci->vendor_id, dev->deviceinfo.pci->device_id);
        drmFreeDevice(&dev);
    }
    begin();
    drm_close(fd);
    delta(&close_d);
    printf(",");
    put_counts("open", &open_d, 1);
    put_counts("calls", &calls_d, 0);
    put_counts("get_device_counts", &info_d, 0);
    put_counts("close", &close_d, 0);
    printf("}");

    /* after drmNmxClose the same fd number, opened by anyone, starts unbound */
    fd = drmNmxOpen(NODE, O_RDWR | O_CLOEXEC);
    drm_close(fd);
    bsxe_fdt_deny_open(NULL, 0);
    fd2 = open("/dev/null", O_RDWR | O_CLOEXEC);
    begin();
    ok = ioctls(fd2, 1, &err);
    delta(&d);
    close(fd2);
    printf(",\"reopened\":{\"same_fd\":%s,\"errno\":%d,", fd2 == fd ? "true" : "false", err);
    put_counts("calls", &d, 1);
    printf("}");

    /* first EPERM: a character device whose ioctl the sandbox denies is bound on that EPERM, once */
    fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    bsxe_fdt_eperm_ioctls(fd);
    begin();
    ok = ioctls(fd, CALLS, &err);
    delta(&calls_d);
    bsxe_fdt_eperm_ioctls(-1);
    begin();
    drm_close(fd);
    delta(&close_d);
    printf(",\"eperm\":{\"ok\":%d,\"errno\":%d,", ok, err);
    put_counts("calls", &calls_d, 1);
    put_counts("close", &close_d, 0);
    printf("}");

    /* close(2) without drmNmxClose: drmNmxOpen of the same fd number drops the binding left behind */
    bsxe_fdt_deny_open(NODE, EACCES);
    fd = drmNmxOpen(NODE, O_RDWR | O_CLOEXEC);
    close(fd);
    bsxe_fdt_deny_open(NULL, 0);
    begin();
    fd2 = drmNmxOpen("/dev/null", O_RDWR | O_CLOEXEC);
    delta(&open_d);
    begin();
    ok = ioctls(fd2, 1, &err);
    delta(&calls_d);
    drm_close(fd2);
    printf(",\"stale\":{\"same_fd\":%s,\"errno\":%d,", fd2 == fd ? "true" : "false", err);
    put_counts("open", &open_d, 1);
    put_counts("calls", &calls_d, 0);
    printf("}");

    /* /dev/dri denied: drmGetDevices2 describes the render node through a client */
    bsxe_fdt_deny_dri_dir(1);
    begin();
    n = drmGetDevices2(0, devs, 4);
    delta(&d);
    bsxe_fdt_deny_dri_dir(0);
    printf(",\"enumerate\":{\"count\":%d", n);
    if (n == 1) {
        printf(",\"node\":\"%s\",\"vendor\":%u,\"device\":%u",
               (devs[0]->available_nodes & (1 << DRM_NODE_RENDER)) ? devs[0]->nodes[DRM_NODE_RENDER] : "",
               devs[0]->deviceinfo.pci->vendor_id, devs[0]->deviceinfo.pci->device_id);
        drmFreeDevices(devs, n);
    }
    printf(",");
    put_counts("calls", &d, 1);
    printf("}}\n");
    return 0;
}
