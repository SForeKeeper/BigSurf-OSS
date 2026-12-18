/* SPDX-License-Identifier: MIT
 * Actual hevcencode executable host check. Build twice: a narrow interposer
 * (-DBVA_EXECUTABLE_INTERPOSER -dynamiclib -undefined dynamic_lookup), and a
 * synthetic producer linked with the production Mach/transport implementation.
 * Only /dev/null is opened; trap the first VA entry, exercise the executable's
 * actual prepared input/import/VPP/teardown with existing VA doubles, then exit
 * before any real VA initialization or codec/GPU execution.
 */
#ifdef BVA_EXECUTABLE_INTERPOSER
#include "bva_hevc_input.h"
#include <va/va_drm.h>
#include <va/va_vpp.h>
#include <fcntl.h>
#include <limits.h>
#define vaCreateSurfaces doubled_vaCreateSurfaces
#define vaSyncSurface doubled_vaSyncSurface
#define vaDestroySurfaces doubled_vaDestroySurfaces
#define vaCreateConfig doubled_vaCreateConfig
#define vaCreateContext doubled_vaCreateContext
#define vaCreateBuffer doubled_vaCreateBuffer
#define vaBeginPicture doubled_vaBeginPicture
#define vaRenderPicture doubled_vaRenderPicture
#define vaEndPicture doubled_vaEndPicture
#define vaDestroyBuffer doubled_vaDestroyBuffer
#define vaDestroyContext doubled_vaDestroyContext
#define vaDestroyConfig doubled_vaDestroyConfig
#define main unused_standalone_adapter_test_main
#include "HevcInputTests.c"
#undef main
#undef vaCreateSurfaces
#undef vaSyncSurface
#undef vaDestroySurfaces
#undef vaCreateConfig
#undef vaCreateContext
#undef vaCreateBuffer
#undef vaBeginPicture
#undef vaRenderPicture
#undef vaEndPicture
#undef vaDestroyBuffer
#undef vaDestroyContext
#undef vaDestroyConfig
static VADisplay first_va_entry(int fd)
{
    char path[PATH_MAX];
    assert(!fcntl(fd, F_GETPATH, path) && !strcmp(path, "/dev/null"));
    assert(!imported && !converted && !native_destroyed && !source_destroyed && !synced);
    // These symbols resolve to the actual tested executable, not an adapter
    // copy. Missing/late main-entry prepare makes its setup fail immediately.
    VASurfaceID outputs[4];
    bva_hevc_setup(NULL, outputs, 4, 128, 64, NULL, 0, 0, 1);
    assert(imported == 1 && converted == 4 && source_destroyed == 1 && !native_destroyed);
    bva_hevc_close();
    assert(native_destroyed == 1 && synced == 9);
    fputs("HevcExecutableTests: actual executable prepared Mach snapshot BEFORE first VA entry; import/VPP/teardown passed; no GPU\n", stderr);
    _exit(0);
}
#define INTERPOSE(replacement, original) \
    __attribute__((used)) static const struct { const void *replacement; const void *original; } \
    interpose_##original __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(uintptr_t)&replacement, (const void *)(uintptr_t)&original }
INTERPOSE(first_va_entry, vaGetDisplayDRM);
INTERPOSE(doubled_vaCreateSurfaces, vaCreateSurfaces);
INTERPOSE(doubled_vaSyncSurface, vaSyncSurface);
INTERPOSE(doubled_vaDestroySurfaces, vaDestroySurfaces);
INTERPOSE(doubled_vaCreateConfig, vaCreateConfig);
INTERPOSE(doubled_vaCreateContext, vaCreateContext);
INTERPOSE(doubled_vaCreateBuffer, vaCreateBuffer);
INTERPOSE(doubled_vaBeginPicture, vaBeginPicture);
INTERPOSE(doubled_vaRenderPicture, vaRenderPicture);
INTERPOSE(doubled_vaEndPicture, vaEndPicture);
INTERPOSE(doubled_vaDestroyBuffer, vaDestroyBuffer);
INTERPOSE(doubled_vaDestroyContext, vaDestroyContext);
INTERPOSE(doubled_vaDestroyConfig, vaDestroyConfig);
#else
#include "bva_capture_transport.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static void property(CFMutableDictionaryRef d, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    CFDictionarySetValue(d, key, n); CFRelease(n);
}
int main(int argc, char **argv)
{
    assert(argc == 4); // actual executable, interposer, fresh test output
    CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    property(p, kIOSurfaceWidth, 128); property(p, kIOSurfaceHeight, 64);
    property(p, kIOSurfaceBytesPerElement, 4); property(p, kIOSurfaceBytesPerRow, 512);
    property(p, kIOSurfacePixelFormat, 0x42475241);
    IOSurfaceRef surface = IOSurfaceCreate(p); CFRelease(p); assert(surface);
    assert(!IOSurfaceLock(surface, 0, NULL));
    memset(IOSurfaceGetBaseAddress(surface), 0x5a, 512 * 64);
    assert(!IOSurfaceUnlock(surface, 0, NULL));
    char id[32]; snprintf(id, sizeof(id), "%u", IOSurfaceGetID(surface));
    assert(!setenv("BIGSURF_VA_IOSURFACE_ID", id, 1));
    assert(!setenv("BIGSURF_VA_IOSURFACE_READY_FD", "0", 1));
    assert(!setenv("BIGSURF_VA_SURFACE_MACH", "1", 1));
    assert(!setenv("DYLD_INSERT_LIBRARIES", argv[2], 1));
    int fds[2]; assert(!pipe(fds));
    unsigned char ready = 1; assert(write(fds[1], &ready, 1) == 1); close(fds[1]);
    char *args[] = {argv[1], "--display", "drm", "--device", "/dev/null", "-w", "128", "-h", "64", "-n", "300",
        "-o", argv[3], "--rcmode", "CQP", "--initialqp", "26", "--intra_period", "30", "--idr_period", "30",
        "--ip_period", "1", "--p2b", "0", "--lowpower", "0", "--syncmode", NULL};
    bva_capture_channel channel; assert(!bva_capture_parent_channel(&channel));
    pid_t pid = bva_capture_spawn(&channel, argv[1], args, environ, fds[0], 1, 2);
    assert(pid > 0); close(fds[0]);
    assert(!bva_capture_parent_connect(&channel, bva_capture_now() + 2));
    assert(!bva_capture_send_surface(&channel, surface, 1, bva_capture_now() + 2));
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    bva_capture_channel_close(&channel);
    assert(!IOSurfaceGetUseCount(surface)); CFRelease(surface);
    puts("HevcExecutableTests: separate-process actual binary validation passed");
    return 0;
}
#endif
