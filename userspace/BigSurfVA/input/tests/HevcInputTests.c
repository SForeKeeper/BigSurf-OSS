/* SPDX-License-Identifier: MIT
 * Execute the existing-encoder consumer's BGRA import, VAProc submission and
 * teardown with actual IOSurface ownership and VA command doubles.
 */
#include "bva_hevc_input.h"
#include "bva_capture_transport.h"
#include <string.h>
#include <sys/wait.h>
extern char **environ;
#include <IOSurface/IOSurface.h>
#include <va/va_vpp.h>
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
static IOSurfaceRef source;
static unsigned imported, converted, native_destroyed, source_destroyed, synced;
VAStatus vaCreateSurfaces(VADisplay d, unsigned f, unsigned w, unsigned h, VASurfaceID *ids,
                         unsigned n, VASurfaceAttrib *a, unsigned na)
{
    (void)d; assert(w == 128 && h == 64);
    if (a) {
        assert(na == 3 && n == 1 && f == VA_RT_FORMAT_RGB32);
        assert(a[1].value.value.i == VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR);
        VASurfaceAttribExternalBuffers *b = a[2].value.value.p;
        assert(b->pixel_format == VA_FOURCC_BGRA && b->num_planes == 1);
        assert(b->buffers[0] && b->pitches[0] == 512 && b->offsets[0] == 0);
        assert(b->data_size >= 512 * 64);
        const unsigned char *pixels = (void *)(uintptr_t)b->buffers[0];
        assert(pixels[0] == 0x5a && pixels[512 * 63 + 511] == 0x5a);
        ids[0] = 42; ++imported;
    } else {
        assert(na == 0 && f == VA_RT_FORMAT_YUV420 && n == 4);
        for (unsigned i = 0; i < n; ++i) ids[i] = 100 + i;
    }
    return VA_STATUS_SUCCESS;
}
VAStatus vaSyncSurface(VADisplay d, VASurfaceID id)
{
    (void)d; assert(id == 42 || (id >= 100 && id < 104)); ++synced;
    return VA_STATUS_SUCCESS;
}
VAStatus vaDestroySurfaces(VADisplay d, VASurfaceID *ids, int n)
{
    (void)d;
    if (n == 1) {
        assert(ids[0] == 42 && converted == 4);
        ++source_destroyed;
    } else {
        assert(n == 4 && source_destroyed == 1);
        ++native_destroyed;
    }
    return VA_STATUS_SUCCESS;
}
VAStatus vaCreateConfig(VADisplay d, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n, VAConfigID *id)
{
    (void)d; assert(p == VAProfileNone && e == VAEntrypointVideoProc && !a && !n);
    *id = 2000; return VA_STATUS_SUCCESS;
}
VAStatus vaCreateContext(VADisplay d, VAConfigID id, int w, int h, int flags,
                        VASurfaceID *targets, int n, VAContextID *ctx)
{
    (void)d; assert(id == 2000 && w == 128 && h == 64 && flags == VA_PROGRESSIVE && n == 4 && targets[0] == 100);
    *ctx = 2001; return VA_STATUS_SUCCESS;
}
VAStatus vaCreateBuffer(VADisplay d, VAContextID ctx, VABufferType type, unsigned size,
                       unsigned n, void *data, VABufferID *id)
{
    (void)d; assert(ctx == 2001 && type == VAProcPipelineParameterBufferType && size == sizeof(VAProcPipelineParameterBuffer) && n == 1);
    VAProcPipelineParameterBuffer *p = data;
    assert(p->surface == 42 && p->surface_region->width == 128 && p->surface_region->height == 64);
    assert(p->surface_color_standard == VAProcColorStandardSRGB && p->output_color_standard == VAProcColorStandardBT709);
    assert(p->input_color_properties.color_range == VA_SOURCE_RANGE_FULL && p->output_color_properties.color_range == VA_SOURCE_RANGE_REDUCED);
    *id = 3000; return VA_STATUS_SUCCESS;
}
VAStatus vaBeginPicture(VADisplay d, VAContextID c, VASurfaceID id)
{
    (void)d; assert(c == 2001 && id == 100 + converted); return VA_STATUS_SUCCESS;
}
VAStatus vaRenderPicture(VADisplay d, VAContextID c, VABufferID *ids, int n)
{
    (void)d; assert(c == 2001 && n == 1 && ids[0] == 3000); return VA_STATUS_SUCCESS;
}
VAStatus vaEndPicture(VADisplay d, VAContextID c)
{
    (void)d; assert(c == 2001); ++converted; return VA_STATUS_SUCCESS;
}
VAStatus vaDestroyBuffer(VADisplay d, VABufferID id) { (void)d; assert(id == 3000); return VA_STATUS_SUCCESS; }
VAStatus vaDestroyContext(VADisplay d, VAContextID id) { (void)d; assert(id == 2001); return VA_STATUS_SUCCESS; }
VAStatus vaDestroyConfig(VADisplay d, VAConfigID id) { (void)d; assert(id == 2000); return VA_STATUS_SUCCESS; }
static void setnum(CFMutableDictionaryRef d, CFStringRef key, int64_t value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    CFDictionarySetValue(d, key, n); CFRelease(n);
}
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--consume")) {
        // This is a separate process with VA command doubles. The real adapter
        // must check in and receive the default non-global surface BEFORE VA.
        bva_hevc_prepare();
        VASurfaceID outputs[4];
        bva_hevc_setup(NULL, outputs, 4, 128, 64, NULL, 0, 0, 1);
        assert(imported == 1 && converted == 4 && source_destroyed == 1 && !native_destroyed);
        bva_hevc_close(); assert(native_destroyed == 1 && synced == 9);
        return 0;
    }
    CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    setnum(p, kIOSurfaceWidth, 128); setnum(p, kIOSurfaceHeight, 64);
    setnum(p, kIOSurfaceBytesPerElement, 4); setnum(p, kIOSurfaceBytesPerRow, 512);
    setnum(p, kIOSurfacePixelFormat, 0x42475241);
    source = IOSurfaceCreate(p); CFRelease(p); assert(source);
    assert(!IOSurfaceLock(source, 0, NULL));
    memset(IOSurfaceGetBaseAddress(source), 0x5a, 512 * 64);
    assert(!IOSurfaceUnlock(source, 0, NULL));
    char value[32]; int fds[2]; assert(pipe(fds) == 0);
    snprintf(value, sizeof(value), "%u", IOSurfaceGetID(source));
    assert(setenv("BIGSURF_VA_IOSURFACE_ID", value, 1) == 0);
    assert(setenv("BIGSURF_VA_IOSURFACE_READY_FD", "0", 1) == 0);
    assert(setenv("BIGSURF_VA_SURFACE_MACH", "1", 1) == 0);
    const unsigned char done = 1;
    assert(write(fds[1], &done, 1) == 1); close(fds[1]);
    bva_capture_channel channel; assert(!bva_capture_parent_channel(&channel));
    char *args[] = {argv[0], "--consume", NULL};
    pid_t pid = bva_capture_spawn(&channel, argv[0], args, environ, fds[0], 1, 2);
    assert(pid > 0); close(fds[0]);
    assert(!bva_capture_parent_connect(&channel, bva_capture_now() + 2));
    assert(!bva_capture_send_surface(&channel, source, 1, bva_capture_now() + 2));
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    bva_capture_channel_close(&channel);
    assert(IOSurfaceGetUseCount(source) == 0); CFRelease(source);
    puts("HevcInputTests: separate-process non-global Mach snapshot, BGRA import and VAProc lifecycle passed");
    return 0;
}
