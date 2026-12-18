/*
 * Host unit tests of io_iokit.c: the kern_return -> errno map and the EINTR repeat,
 * with IOConnectCallMethod and the service lookup replaced by scripted stand-ins (no IOKit service is opened).
 * Expected values are the kext's mappings (glue/xnu/uapi/BigSurfXeAccel.cpp openReturn, admitReturn,
 * statusReturn; glue/core/DrmClientCore.cpp negative errno -> EINTR) and <errno.h>. Prints {"PASS":n,"FAIL":m}.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioccom.h>

#include <IOKit/IOKitLib.h>

#define IOConnectCallMethod fake_call_method
#define IOServiceGetMatchingService fake_get_matching_service
#define IOServiceMatching fake_service_matching
#define IOServiceOpen fake_service_open
#define IOServiceClose fake_service_close
#define IOObjectRelease fake_object_release

struct step {
    kern_return_t kr;
    uint64_t errno_out;
    uint32_t scalar_count;
};

static struct step script[8];
static unsigned script_len, calls;
static kern_return_t open_kr;
static uint64_t seen_cmd;
static size_t seen_in, seen_out;
static unsigned closes;

static kern_return_t fake_call_method(mach_port_t c, uint32_t selector, const uint64_t *in, uint32_t in_count,
                                      const void *in_struct, size_t in_size, uint64_t *out, uint32_t *out_count,
                                      void *out_struct, size_t *out_size)
{
    (void)c;
    (void)in_struct;
    struct step s = calls < script_len ? script[calls] : script[script_len - 1];
    calls++;
    if (selector != 0 || in_count != 1)
        return kIOReturnBadArgument;
    seen_cmd = in[0];
    seen_in = in_size;
    seen_out = out_size ? *out_size : 0;
    if (out_struct && out_size && s.kr == KERN_SUCCESS && s.errno_out == 0)
        memset(out_struct, 0xa5, *out_size);
    else if (out_size)
        *out_size = 0;                  /* XNU copies out only on errno 0 */
    *out = s.errno_out;
    *out_count = s.scalar_count;
    return s.kr;
}

static CFMutableDictionaryRef fake_service_matching(const char *name)
{
    return strcmp(name, "BigSurfXeAccel") == 0 ? (CFMutableDictionaryRef)1 : NULL;
}

static io_service_t fake_get_matching_service(mach_port_t port, CFDictionaryRef matching)
{
    (void)port;
    return matching ? (io_service_t)7 : IO_OBJECT_NULL;
}

static kern_return_t fake_service_open(io_service_t service, task_port_t task, uint32_t type, io_connect_t *out)
{
    (void)service;
    (void)task;
    if (type != 0x42535844u)
        return kIOReturnUnsupported;
    *out = (io_connect_t)9;
    return open_kr;
}

static kern_return_t fake_service_close(io_connect_t c)
{
    (void)c;
    closes++;
    return KERN_SUCCESS;
}

static kern_return_t fake_object_release(io_object_t o)
{
    (void)o;
    return KERN_SUCCESS;
}

#include "io_iokit.c"

int bsxe_kernel_stats(struct bsxe_stats *out)
{
    (void)out;
    return ENOENT;
}

static unsigned pass_count, fail_count;

#define CHECK_EQ(a, b)                                                                                                 \
    do {                                                                                                               \
        long long got_ = (long long)(a), want_ = (long long)(b);                                                       \
        if (got_ == want_) {                                                                                           \
            pass_count++;                                                                                              \
        } else {                                                                                                       \
            fail_count++;                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, got_, want_);              \
        }                                                                                                              \
    } while (0)

static void set_script(unsigned n, const struct step *steps)
{
    memcpy(script, steps, n * sizeof(*steps));
    script_len = n;
    calls = 0;
}

int main(void)
{
    /* kr_errno: every mapping the K3 client can return, plus an unknown code */
    CHECK_EQ(kr_errno(kIOReturnNotPrivileged), EPERM);
    CHECK_EQ(kr_errno(kIOReturnNotPermitted), EPERM);
    CHECK_EQ(kr_errno(kIOReturnNoResources), ENFILE);
    CHECK_EQ(kr_errno(kIOReturnBadArgument), EINVAL);
    CHECK_EQ(kr_errno(kIOReturnNoDevice), ENXIO);
    CHECK_EQ(kr_errno(kIOReturnNotAttached), ENXIO);
    CHECK_EQ(kr_errno(kIOReturnOffline), ENXIO);
    CHECK_EQ(kr_errno(kIOReturnNoMemory), ENOMEM);
    CHECK_EQ(kr_errno(kIOReturnUnsupported), ENOTTY);
    CHECK_EQ(kr_errno(kIOReturnError), EIO);
    CHECK_EQ(kr_errno(kIOReturnTimeout), EIO);

    /* open: the kext's start() errors come back as their errno; success yields a transport */
    struct bsxe_io *io = NULL;
    open_kr = kIOReturnNoResources;
    CHECK_EQ(bsxe_io_open_iokit(&io), ENFILE);
    open_kr = kIOReturnNotPermitted;
    CHECK_EQ(bsxe_io_open_iokit(&io), EPERM);
    open_kr = kIOReturnOffline;
    CHECK_EQ(bsxe_io_open_iokit(&io), ENXIO);
    open_kr = KERN_SUCCESS;
    CHECK_EQ(bsxe_io_open_iokit(&io), 0);
    if (!io)
        return 1;

    unsigned long rw = _IOWR('d', 0x40, char[40]);   /* in and out, 40 bytes */
    unsigned long wo = _IOW('d', 0x41, char[16]);
    unsigned char block[40] = {0};

    /* EINTR (a restarted kernel call) is repeated until the ioctl finishes, with the full block each time */
    const struct step eintr_then_ok[] = {{KERN_SUCCESS, EINTR, 1}, {KERN_SUCCESS, EINTR, 1}, {KERN_SUCCESS, 0, 1}};
    set_script(3, eintr_then_ok);
    CHECK_EQ(io->ops->ioctl(io, rw, block), 0);
    CHECK_EQ(calls, 3);
    CHECK_EQ(seen_cmd, rw);
    CHECK_EQ(seen_in, 40);
    CHECK_EQ(seen_out, 40);
    CHECK_EQ(block[39], 0xa5);

    const struct step eintr_then_etime[] = {{KERN_SUCCESS, EINTR, 1}, {KERN_SUCCESS, ETIME, 1}};
    set_script(2, eintr_then_etime);
    CHECK_EQ(io->ops->ioctl(io, wo, block), ETIME);
    CHECK_EQ(calls, 2);
    CHECK_EQ(seen_out, 0);              /* IOC_IN only: no struct output */
    CHECK_EQ(seen_in, 16);

    /* other errnos pass through unrepeated */
    const struct step enoent[] = {{KERN_SUCCESS, ENOENT, 1}};
    set_script(1, enoent);
    CHECK_EQ(io->ops->ioctl(io, rw, block), ENOENT);
    CHECK_EQ(calls, 1);

    /* a refused selector call is the mapped kern_return, never repeated */
    const struct step bad[] = {{kIOReturnBadArgument, 0, 0}};
    set_script(1, bad);
    CHECK_EQ(io->ops->ioctl(io, rw, block), EINVAL);
    CHECK_EQ(calls, 1);
    const struct step gone[] = {{kIOReturnOffline, 0, 0}};
    set_script(1, gone);
    CHECK_EQ(io->ops->ioctl(io, rw, block), ENXIO);

    /* a malformed reply (no scalar, or a value no errno can be) is EIO */
    const struct step no_scalar[] = {{KERN_SUCCESS, 0, 0}};
    set_script(1, no_scalar);
    CHECK_EQ(io->ops->ioctl(io, rw, block), EIO);
    const struct step huge[] = {{KERN_SUCCESS, 0x80000000u, 1}};
    set_script(1, huge);
    CHECK_EQ(io->ops->ioctl(io, rw, block), EIO);

    io->ops->close(io);
    CHECK_EQ(closes, 1);
    printf("{\"PASS\":%u,\"FAIL\":%u}\n", pass_count, fail_count);
    return fail_count ? 1 : 0;
}
