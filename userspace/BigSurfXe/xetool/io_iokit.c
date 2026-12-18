/*
 * Transport over the BigSurfXe user client for sandboxed callers: provider class BigSurfXeAccel,
 * connection type 'BSXD', selector 0 = one ioctl. Scalar in: the command word. Struct in: the argument block when
 * the command has IOC_IN; struct out: the same block when it has IOC_OUT (both IOCPARM_LEN(cmd) bytes). The call is
 * synchronous, so nested user pointers in the block refer to this process.
 *
 * Errno convention: the method returns kIOReturnSuccess whenever the ioctl ran,
 * with the ioctl's errno (0 or positive) as the one scalar output, and the struct output is copied back only when
 * that errno is 0 (XNU's ioctl copy-out rule). A negative kernel code (ERESTART) arrives as EINTR; the call is
 * repeated then, as libdrm's drmIoctl does, so a caller never sees EINTR from this transport (bsxe-xe's absolute
 * deadlines make the repeat exact; a relative ufence timeout restarts whole, which drmIoctl does too). A kern_return
 * failure means the selector or the open itself refused the call; kr_errno maps it back to the errno the kext
 * started from (BigSurfXeAccel.cpp openReturn/admitReturn/statusReturn).
 */
#include "bsxe_io.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/ioccom.h>
#include <time.h>

#include <IOKit/IOKitLib.h>

#define BSXE_USER_CLIENT_TYPE 0x42535844u   /* 'BSXD' */

struct io_iokit {
    struct bsxe_io base;
    io_connect_t connection;
};

static int kr_errno(kern_return_t kr)
{
    switch (kr) {
    case kIOReturnNotPrivileged:
    case kIOReturnNotPermitted:
        return EPERM;
    case kIOReturnNoResources:          /* OpenTable full (ENFILE in start()) */
        return ENFILE;
    case kIOReturnBadArgument:
        return EINVAL;
    case kIOReturnNoDevice:
    case kIOReturnNotAttached:
    case kIOReturnOffline:
        return ENXIO;
    case kIOReturnNoMemory:
        return ENOMEM;
    case kIOReturnUnsupported:
        return ENOTTY;
    default:
        return EIO;
    }
}

static int iokit_ioctl(struct bsxe_io *io, unsigned long cmd, void *arg)
{
    struct io_iokit *self = (struct io_iokit *)io;
    size_t len = IOCPARM_LEN(cmd);
    for (;;) {
        uint64_t scalar = (uint64_t)cmd, result = 0;
        uint32_t result_count = 1;
        size_t out_len = (cmd & IOC_OUT) ? len : 0;
        kern_return_t kr = IOConnectCallMethod(self->connection, 0, &scalar, 1, (cmd & IOC_IN) ? arg : NULL,
                                               (cmd & IOC_IN) ? len : 0, &result, &result_count,
                                               out_len ? arg : NULL, out_len ? &out_len : NULL);
        if (kr != kIOReturnSuccess)
            return kr_errno(kr);
        if (result_count != 1 || result > 0x7fffffffu)
            return EIO;
        if (result != EINTR)
            return (int)result;
    }
}

static uint64_t iokit_now_ns(struct bsxe_io *io)
{
    (void)io;
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int iokit_stats(struct bsxe_io *io, struct bsxe_stats *out)
{
    (void)io;
    return bsxe_kernel_stats(out);
}

static void iokit_sleep_ms(struct bsxe_io *io, unsigned ms)
{
    (void)io;
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void iokit_close(struct bsxe_io *io)
{
    struct io_iokit *self = (struct io_iokit *)io;
    IOServiceClose(self->connection);
    free(self);
}

static const struct bsxe_io_ops iokit_ops = {
    .name = "iokit", .ioctl = iokit_ioctl, .now_ns = iokit_now_ns, .stats = iokit_stats,
    .sleep_ms = iokit_sleep_ms, .close = iokit_close,
};

int bsxe_io_open_iokit(struct bsxe_io **out)
{
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfXeAccel"));
    if (service == IO_OBJECT_NULL)
        return ENOENT;
    struct io_iokit *self = calloc(1, sizeof(*self));
    if (!self) {
        IOObjectRelease(service);
        return ENOMEM;
    }
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), BSXE_USER_CLIENT_TYPE, &self->connection);
    IOObjectRelease(service);
    if (kr != kIOReturnSuccess) {
        free(self);
        return kr_errno(kr);
    }
    self->base.ops = &iokit_ops;
    *out = &self->base;
    return 0;
}
