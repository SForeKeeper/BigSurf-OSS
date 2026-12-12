/* SPDX-License-Identifier: MIT */
#include "bva_hevc_input.h"
#include "bva_input.h"
#include <va/va_vpp.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include "bva_iosurface.h"
#include "bva_capture_transport.h"
#include <mach/mach.h>
#include <poll.h>
#endif
static bva_input *inputs;
static unsigned count, imports, vp_passes, uploads, native_count;
static VASurfaceID *native_surfaces;
static VADisplay native_display;
static void *mapping;
static size_t mapping_size;
static bva_layout file_layout;
#ifdef __APPLE__
static bva_iosurface snapshot;
static int ready_fd, ready;
static mach_port_t snapshot_right;
#endif
static void fatal(const char *why)
{
    fprintf(stderr, "#461 input: %s\n", why);
    /* Exit rather than drop pages potentially still referenced by a failed VA
     * operation. Process teardown owns recovery for this command-line tool. */
    exit(1);
}
static void check(VAStatus status, const char *what)
{
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "#461 %s: VAStatus=%d\n", what, status);
        fatal("VA operation failed");
    }
}
int bva_hevc_enabled(void)
{
    return getenv("BIGSURF_VA_USERPTR") || getenv("BIGSURF_VA_IOSURFACE_ID");
}
void bva_hevc_note_upload(void) { ++uploads; }
static void noop(void *p) { (void)p; }
static int done(void *p) { (void)p; return 0; }
static int layout(void *p, bva_layout *out) { *out = *(bva_layout *)p; return 0; }
static const bva_source_ops file_ops = {noop, done, done, layout, noop, noop};
#ifdef __APPLE__
static unsigned long number(const char *name, unsigned long max)
{
    const char *s = getenv(name);
    char *end;
    if (!s || !*s || *s == '-') fatal(name);
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || *end || n > max) fatal(name);
    return n;
}
static int wait_snapshot(void *p)
{
    (void)p;
    if (ready) return 0;
    struct pollfd fd = {ready_fd, POLLIN, 0};
    int n;
    do { n = poll(&fd, 1, 10000); } while (n < 0 && errno == EINTR);
    if (n <= 0 || !(fd.revents & POLLIN)) return -1;
    unsigned char byte = 0;
    ssize_t r;
    do { r = read(ready_fd, &byte, 1); } while (r < 0 && errno == EINTR);
    ready = r == 1 && byte == 1;
    return !ready;
}
#endif
void bva_hevc_prepare(void)
{
#ifdef __APPLE__
    if (!getenv("BIGSURF_VA_IOSURFACE_ID")) return;
    const char *mode = getenv("BIGSURF_VA_SURFACE_MACH");
    if (!mode || strcmp(mode, "1")) fatal("snapshot requires private Mach transport; ID-only input is not supported");
    bva_capture_channel channel;
    double deadline = bva_capture_now() + 20;
    if (bva_capture_child_connect(&channel, deadline)) fatal("snapshot private Mach check-in failed");
    snapshot.surface = bva_capture_receive_surface(&channel, 1, deadline, &snapshot_right);
    bva_capture_channel_close(&channel);
    if (!snapshot.surface) fatal("snapshot Mach surface lookup failed");
    if (IOSurfaceGetID(snapshot.surface) != number("BIGSURF_VA_IOSURFACE_ID", UINT32_MAX)) fatal("snapshot surface ID metadata mismatch");
    ready_fd = (int)number("BIGSURF_VA_IOSURFACE_READY_FD", INT_MAX);
    if (wait_snapshot(NULL)) fatal("snapshot producer completion failed");
    fprintf(stderr, "#461 snapshot private_mach=1 prepared_before_va=1 cpu_pixel_copies=0\n");
#endif
}
static void vp(VADisplay d, VASurfaceID input, VASurfaceID *output, unsigned n,
               unsigned w, unsigned h)
{
    VAConfigID config;
    VAContextID context;
    check(vaCreateConfig(d, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config), "VP config");
    check(vaCreateContext(d, config, w, h, VA_PROGRESSIVE, output, n, &context), "VP context");
    for (unsigned i = 0; i < n; ++i) {
        VARectangle rect = {0, 0, (unsigned short)w, (unsigned short)h};
        VAProcPipelineParameterBuffer p = {0};
        p.surface = input;
        p.surface_region = &rect;
        p.output_region = &rect;
        p.surface_color_standard = VAProcColorStandardSRGB;
        p.output_color_standard = VAProcColorStandardBT709;
        p.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
        p.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
        VABufferID buffer;
        check(vaCreateBuffer(d, context, VAProcPipelineParameterBufferType, sizeof(p), 1, &p, &buffer), "VP buffer");
        check(vaBeginPicture(d, context, output[i]), "VP begin");
        check(vaRenderPicture(d, context, &buffer, 1), "VP render");
        check(vaEndPicture(d, context), "VP end");
        check(vaSyncSurface(d, output[i]), "VP completion");
        check(vaDestroyBuffer(d, buffer), "VP buffer destroy");
        ++vp_passes;
    }
    check(vaDestroyContext(d, context), "VP context destroy");
    check(vaDestroyConfig(d, config), "VP config destroy");
}
void bva_hevc_setup(VADisplay d, VASurfaceID *surfaces, unsigned n, unsigned w, unsigned h,
                    FILE *file, unsigned frames, unsigned fourcc, int syncmode)
{
    if (!syncmode || !w || !h || w > USHRT_MAX || h > USHRT_MAX)
        fatal("requires --syncmode and dimensions <=65535");
    const bva_source_ops *ops = &file_ops;
    void *source = &file_layout;
    if (getenv("BIGSURF_VA_IOSURFACE_ID")) {
        if (getenv("BIGSURF_VA_USERPTR") || file) fatal("IOSurface mode excludes file/userptr mode");
#ifdef __APPLE__
        if (!snapshot.surface) fatal("snapshot Mach input was not prepared before VA startup");
        snapshot.wait_producer = wait_snapshot;
        if (IOSurfaceGetWidth(snapshot.surface) != w || IOSurfaceGetHeight(snapshot.surface) != h)
            fatal("IOSurface dimensions differ from encode dimensions");
        ops = &bva_iosurface_ops;
        source = &snapshot;
#else
        fatal("IOSurface input requires macOS");
#endif
    } else {
        if (!file || frames != 1 || fourcc != VA_FOURCC_NV12)
            fatal("userptr mode requires exactly one source NV12 frame");
        uint64_t size = (uint64_t)w * h * 3 / 2;
        struct stat st;
        long page = sysconf(_SC_PAGESIZE);
        if ((w & 1) || (h & 1) || page <= 0 || size > UINT32_MAX ||
            size % (unsigned long)page || fstat(fileno(file), &st) || st.st_size != (off_t)size)
            fatal("file must contain one page-multiple frame; use 1920x1088");
        mapping_size = (size_t)size;
        mapping = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(file), 0);
        if (mapping == MAP_FAILED) fatal("source mmap failed");
        file_layout = (bva_layout){.base = (uintptr_t)mapping, .size = mapping_size,
            .page_size = (size_t)page, .fourcc = VA_FOURCC_NV12, .width = w, .height = h,
            .planes = 2, .pitch = {w, w}, .offset = {0, (size_t)w * h}};
    }
    inputs = calloc(n, sizeof(*inputs));
    if (!inputs) fatal("allocation failed");
    count = n;
#ifdef __APPLE__
    if (source == &snapshot && IOSurfaceGetPixelFormat(snapshot.surface) == 0x42475241u)
        count = 1;
#endif
    /* Snapshot BGRA always uses a GPU VP pass. NV12 imports are direct.
     * No CPU conversion or vaPutImage fallback is permitted in either branch. */
    for (unsigned i = 0; i < count; ++i) {
        bva_result r = bva_input_open(&inputs[i], d, ops, source);
        if (r != BVA_OK) {
            fprintf(stderr, "#461 import result=%d VAStatus=%d\n", r, inputs[i].va_status);
            fatal(r == BVA_NEEDS_ALIAS ? "layout needs offset-preserving GPU alias/staging" : "userptr import failed");
        }
        ++imports;
    }
#ifdef __APPLE__
    if (source == &snapshot && IOSurfaceGetPixelFormat(snapshot.surface) == 0x42475241u) {
        check(vaCreateSurfaces(d, VA_RT_FORMAT_YUV420, w, h, surfaces, n, NULL, 0), "VP destination surfaces");
        native_surfaces = surfaces;
        native_count = n;
        native_display = d;
        vp(d, inputs[0].surface, surfaces, n, w, h);
        for (unsigned i = 0; i < count; ++i)
            if (bva_input_close(&inputs[i]) != BVA_OK) fatal("VP source release failed");
        return;
    }
#else
    (void)vp;
#endif
    for (unsigned i = 0; i < n; ++i) surfaces[i] = inputs[i].surface;
}
void bva_hevc_close(void)
{
    if (native_count) {
        for (unsigned i = 0; i < native_count; ++i)
            check(vaSyncSurface(native_display, native_surfaces[i]), "VP output encode completion");
        check(vaDestroySurfaces(native_display, native_surfaces, native_count), "VP output destroy");
        native_count = 0;
    }
    for (unsigned i = 0; i < count; ++i)
        if (bva_input_close(&inputs[i]) != BVA_OK) fatal("source release failed");
    free(inputs);
    inputs = NULL;
    count = 0;
    if (mapping) { munmap(mapping, mapping_size); mapping = NULL; }
#ifdef __APPLE__
    if (snapshot.surface) { CFRelease(snapshot.surface); snapshot.surface = NULL; }
    if (snapshot_right) { mach_port_deallocate(mach_task_self(), snapshot_right); snapshot_right = MACH_PORT_NULL; }
#endif
    printf("#461 input imports=%u gpu_vp_passes=%u cpu_upload_calls=%u\n", imports, vp_passes, uploads);
    if (uploads) fatal("zero-CPU-copy mode reached an upload");
}
