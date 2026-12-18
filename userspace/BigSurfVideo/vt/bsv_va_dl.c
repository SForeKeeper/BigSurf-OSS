// Runtime dlopen dispatch table satisfying the libva and libva-drm entry points called
// by FFmpeg n9.0.2's libavutil/hwcontext_vaapi.c and libavcodec/vaapi_encode*.c (#772).
// All va* definitions have hidden Mach-O visibility (and libbsvenc_vt.dylib links with
// an explicit export list) so they resolve only within this dylib and never collide
// with a host process that links its own libva or FFmpeg.
#include "bsv_va_dl.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_str.h>

#define BSV_VA_DEFAULT_DIR "/opt/bigsurf-va/lib"
#define BSV_VA_HIDDEN __attribute__((visibility("hidden")))

typedef struct {
    VADisplay (*vaGetDisplayDRM)(int fd);
    VAStatus (*vaInitialize)(VADisplay dpy, int *major_version, int *minor_version);
    VAStatus (*vaTerminate)(VADisplay dpy);
    const char *(*vaErrorStr)(VAStatus error_status);
    const char *(*vaProfileStr)(VAProfile profile);
    const char *(*vaEntrypointStr)(VAEntrypoint entrypoint);
    VAMessageCallback (*vaSetErrorCallback)(VADisplay dpy, VAMessageCallback cb, void *ctx);
    VAMessageCallback (*vaSetInfoCallback)(VADisplay dpy, VAMessageCallback cb, void *ctx);
    VAStatus (*vaSetDriverName)(VADisplay dpy, char *driver_name);
    const char *(*vaQueryVendorString)(VADisplay dpy);
    int (*vaMaxNumProfiles)(VADisplay dpy);
    int (*vaMaxNumEntrypoints)(VADisplay dpy);
    int (*vaMaxNumImageFormats)(VADisplay dpy);
    VAStatus (*vaQueryConfigProfiles)(VADisplay dpy, VAProfile *profile_list, int *num_profiles);
    VAStatus (*vaQueryConfigEntrypoints)(VADisplay dpy, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints);
    VAStatus (*vaGetConfigAttributes)(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs);
    VAStatus (*vaCreateConfig)(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id);
    VAStatus (*vaDestroyConfig)(VADisplay dpy, VAConfigID config_id);
    VAStatus (*vaQuerySurfaceAttributes)(VADisplay dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int *num_attribs);
    VAStatus (*vaCreateSurfaces)(VADisplay dpy, unsigned int format, unsigned int width, unsigned int height, VASurfaceID *surfaces, unsigned int num_surfaces, VASurfaceAttrib *attrib_list, unsigned int num_attribs);
    VAStatus (*vaDestroySurfaces)(VADisplay dpy, VASurfaceID *surfaces, int num_surfaces);
    VAStatus (*vaCreateContext)(VADisplay dpy, VAConfigID config_id, int picture_width, int picture_height, int flag, VASurfaceID *render_targets, int num_render_targets, VAContextID *context);
    VAStatus (*vaDestroyContext)(VADisplay dpy, VAContextID context);
    VAStatus (*vaCreateBuffer)(VADisplay dpy, VAContextID context, VABufferType type, unsigned int size, unsigned int num_elements, void *data, VABufferID *buf_id);
    VAStatus (*vaDestroyBuffer)(VADisplay dpy, VABufferID buffer_id);
    VAStatus (*vaMapBuffer)(VADisplay dpy, VABufferID buf_id, void **pbuf);
    VAStatus (*vaMapBuffer2)(VADisplay dpy, VABufferID buf_id, void **pbuf, uint32_t flags);
    VAStatus (*vaUnmapBuffer)(VADisplay dpy, VABufferID buf_id);
    VAStatus (*vaAcquireBufferHandle)(VADisplay dpy, VABufferID buf_id, VABufferInfo *buf_info);
    VAStatus (*vaReleaseBufferHandle)(VADisplay dpy, VABufferID buf_id);
    VAStatus (*vaExportSurfaceHandle)(VADisplay dpy, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void *descriptor);
    VAStatus (*vaBeginPicture)(VADisplay dpy, VAContextID context, VASurfaceID render_target);
    VAStatus (*vaRenderPicture)(VADisplay dpy, VAContextID context, VABufferID *buffers, int num_buffers);
    VAStatus (*vaEndPicture)(VADisplay dpy, VAContextID context);
    VAStatus (*vaSyncSurface)(VADisplay dpy, VASurfaceID render_target);
    VAStatus (*vaSyncBuffer)(VADisplay dpy, VABufferID buf_id, uint64_t timeout_ns);
    VAStatus (*vaQueryImageFormats)(VADisplay dpy, VAImageFormat *format_list, int *num_formats);
    VAStatus (*vaCreateImage)(VADisplay dpy, VAImageFormat *format, int width, int height, VAImage *image);
    VAStatus (*vaDeriveImage)(VADisplay dpy, VASurfaceID surface, VAImage *image);
    VAStatus (*vaDestroyImage)(VADisplay dpy, VAImageID image);
    VAStatus (*vaPutImage)(VADisplay dpy, VASurfaceID surface, VAImageID image, int src_x, int src_y, unsigned int src_width, unsigned int src_height, int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height);
    VAStatus (*vaGetImage)(VADisplay dpy, VASurfaceID surface, int x, int y, unsigned int width, unsigned int height, VAImageID image);
} bsv_va_table;

static pthread_mutex_t g_va_lock = PTHREAD_MUTEX_INITIALIZER;
static bsv_va_table g_va;
static int g_va_loaded;
static char g_va_loaded_path[1024];

static int has_suffix(const char *s, const char *suf)
{
    size_t ns = strlen(s), nf = strlen(suf);
    return ns >= nf && !strcmp(s + ns - nf, suf);
}

static void *resolve_sym(void *h1, void *h2, const char *name)
{
    void *p = h1 ? dlsym(h1, name) : NULL;
    if (!p && h2) p = dlsym(h2, name);
    return p;
}

int bsv_va_load(const char *va_path, bsv_va_log_fn log)
{
    const char *target = (va_path && *va_path) ? va_path : BSV_VA_DEFAULT_DIR;
    pthread_mutex_lock(&g_va_lock);
    if (g_va_loaded) {
        int same = !strcmp(g_va_loaded_path, target);
        pthread_mutex_unlock(&g_va_lock);
        if (!same && log)
            log("bsvenc_vt: libva already loaded from %s; keeping it (requested %s)", g_va_loaded_path, target);
        return 0;
    }

    void *va_handle = NULL, *drm_handle = NULL;
    if (has_suffix(target, ".dylib") || has_suffix(target, ".so")) {
        va_handle = dlopen(target, RTLD_NOW | RTLD_LOCAL);
        if (!va_handle) {
            if (log) log("bsvenc_vt: dlopen %s failed: %s", target, dlerror());
            pthread_mutex_unlock(&g_va_lock);
            return -1;
        }
        drm_handle = va_handle;
    } else {
        // Preload libdrm and libigdgmm from the same prefix when present: libva-drm.2.dylib
        // and iHD_drv_video.so carry absolute /opt/bigsurf-va/lib install names, which dyld
        // satisfies from already-loaded images even when staged outside /opt/bigsurf-va.
        static const char *const deps[] = { "libdrm.2.dylib", "libigdgmm.12.dylib" };
        char path[1200];
        for (size_t i = 0; i < sizeof deps / sizeof deps[0]; ++i) {
            snprintf(path, sizeof path, "%s/%s", target, deps[i]);
            struct stat st;
            if (stat(path, &st) == 0) (void)dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        }
        snprintf(path, sizeof path, "%s/dri", target);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode) && !getenv("LIBVA_DRIVERS_PATH"))
            setenv("LIBVA_DRIVERS_PATH", path, 0);

        snprintf(path, sizeof path, "%s/libva.2.dylib", target);
        va_handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (!va_handle) {
            if (log) log("bsvenc_vt: dlopen %s failed: %s", path, dlerror());
            pthread_mutex_unlock(&g_va_lock);
            return -1;
        }
        snprintf(path, sizeof path, "%s/libva-drm.2.dylib", target);
        drm_handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!drm_handle) {
            if (log) log("bsvenc_vt: dlopen %s failed: %s", path, dlerror());
            pthread_mutex_unlock(&g_va_lock);
            return -1;
        }
    }

    bsv_va_table t;
    memset(&t, 0, sizeof t);
#define REQ(fn) do { \
    *(void **)&t.fn = resolve_sym(va_handle, drm_handle, #fn); \
    if (!t.fn) { \
        if (log) log("bsvenc_vt: %s missing required symbol %s", target, #fn); \
        pthread_mutex_unlock(&g_va_lock); \
        return -1; \
    } \
} while (0)
#define OPT(fn) do { *(void **)&t.fn = resolve_sym(va_handle, drm_handle, #fn); } while (0)

    REQ(vaGetDisplayDRM);
    REQ(vaInitialize);
    REQ(vaTerminate);
    REQ(vaErrorStr);
    OPT(vaProfileStr);
    OPT(vaEntrypointStr);
    OPT(vaSetErrorCallback);
    OPT(vaSetInfoCallback);
    OPT(vaSetDriverName);
    REQ(vaQueryVendorString);
    REQ(vaMaxNumProfiles);
    REQ(vaMaxNumEntrypoints);
    REQ(vaMaxNumImageFormats);
    REQ(vaQueryConfigProfiles);
    REQ(vaQueryConfigEntrypoints);
    REQ(vaGetConfigAttributes);
    REQ(vaCreateConfig);
    REQ(vaDestroyConfig);
    REQ(vaQuerySurfaceAttributes);
    REQ(vaCreateSurfaces);
    REQ(vaDestroySurfaces);
    REQ(vaCreateContext);
    REQ(vaDestroyContext);
    REQ(vaCreateBuffer);
    REQ(vaDestroyBuffer);
    REQ(vaMapBuffer);
    OPT(vaMapBuffer2);
    REQ(vaUnmapBuffer);
    OPT(vaAcquireBufferHandle);
    OPT(vaReleaseBufferHandle);
    OPT(vaExportSurfaceHandle);
    REQ(vaBeginPicture);
    REQ(vaRenderPicture);
    REQ(vaEndPicture);
    REQ(vaSyncSurface);
    OPT(vaSyncBuffer);
    REQ(vaQueryImageFormats);
    REQ(vaCreateImage);
    REQ(vaDeriveImage);
    REQ(vaDestroyImage);
    REQ(vaPutImage);
    REQ(vaGetImage);
#undef REQ
#undef OPT

    g_va = t;
    strlcpy(g_va_loaded_path, target, sizeof g_va_loaded_path);
    g_va_loaded = 1;
    pthread_mutex_unlock(&g_va_lock);
    return 0;
}

BSV_VA_HIDDEN VADisplay vaGetDisplayDRM(int fd)
{
    return g_va.vaGetDisplayDRM ? g_va.vaGetDisplayDRM(fd) : NULL;
}

BSV_VA_HIDDEN VAStatus vaInitialize(VADisplay dpy, int *major_version, int *minor_version)
{
    return g_va.vaInitialize ? g_va.vaInitialize(dpy, major_version, minor_version) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaTerminate(VADisplay dpy)
{
    return g_va.vaTerminate ? g_va.vaTerminate(dpy) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN const char *vaErrorStr(VAStatus error_status)
{
    return g_va.vaErrorStr ? g_va.vaErrorStr(error_status) : "libva not loaded";
}

BSV_VA_HIDDEN const char *vaProfileStr(VAProfile profile)
{
    return g_va.vaProfileStr ? g_va.vaProfileStr(profile) : "VAProfile";
}

BSV_VA_HIDDEN const char *vaEntrypointStr(VAEntrypoint entrypoint)
{
    return g_va.vaEntrypointStr ? g_va.vaEntrypointStr(entrypoint) : "VAEntrypoint";
}

BSV_VA_HIDDEN VAMessageCallback vaSetErrorCallback(VADisplay dpy, VAMessageCallback cb, void *ctx)
{
    return g_va.vaSetErrorCallback ? g_va.vaSetErrorCallback(dpy, cb, ctx) : NULL;
}

BSV_VA_HIDDEN VAMessageCallback vaSetInfoCallback(VADisplay dpy, VAMessageCallback cb, void *ctx)
{
    return g_va.vaSetInfoCallback ? g_va.vaSetInfoCallback(dpy, cb, ctx) : NULL;
}

BSV_VA_HIDDEN VAStatus vaSetDriverName(VADisplay dpy, char *driver_name)
{
    return g_va.vaSetDriverName ? g_va.vaSetDriverName(dpy, driver_name) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN const char *vaQueryVendorString(VADisplay dpy)
{
    return g_va.vaQueryVendorString ? g_va.vaQueryVendorString(dpy) : NULL;
}

BSV_VA_HIDDEN int vaMaxNumProfiles(VADisplay dpy)
{
    return g_va.vaMaxNumProfiles ? g_va.vaMaxNumProfiles(dpy) : 0;
}

BSV_VA_HIDDEN int vaMaxNumEntrypoints(VADisplay dpy)
{
    return g_va.vaMaxNumEntrypoints ? g_va.vaMaxNumEntrypoints(dpy) : 0;
}

BSV_VA_HIDDEN int vaMaxNumImageFormats(VADisplay dpy)
{
    return g_va.vaMaxNumImageFormats ? g_va.vaMaxNumImageFormats(dpy) : 0;
}

BSV_VA_HIDDEN VAStatus vaQueryConfigProfiles(VADisplay dpy, VAProfile *profile_list, int *num_profiles)
{
    return g_va.vaQueryConfigProfiles ? g_va.vaQueryConfigProfiles(dpy, profile_list, num_profiles) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaQueryConfigEntrypoints(VADisplay dpy, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints)
{
    return g_va.vaQueryConfigEntrypoints ? g_va.vaQueryConfigEntrypoints(dpy, profile, entrypoint_list, num_entrypoints) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaGetConfigAttributes(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs)
{
    return g_va.vaGetConfigAttributes ? g_va.vaGetConfigAttributes(dpy, profile, entrypoint, attrib_list, num_attribs) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaCreateConfig(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id)
{
    return g_va.vaCreateConfig ? g_va.vaCreateConfig(dpy, profile, entrypoint, attrib_list, num_attribs, config_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDestroyConfig(VADisplay dpy, VAConfigID config_id)
{
    return g_va.vaDestroyConfig ? g_va.vaDestroyConfig(dpy, config_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaQuerySurfaceAttributes(VADisplay dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int *num_attribs)
{
    return g_va.vaQuerySurfaceAttributes ? g_va.vaQuerySurfaceAttributes(dpy, config, attrib_list, num_attribs) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaCreateSurfaces(VADisplay dpy, unsigned int format, unsigned int width, unsigned int height, VASurfaceID *surfaces, unsigned int num_surfaces, VASurfaceAttrib *attrib_list, unsigned int num_attribs)
{
    return g_va.vaCreateSurfaces ? g_va.vaCreateSurfaces(dpy, format, width, height, surfaces, num_surfaces, attrib_list, num_attribs) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDestroySurfaces(VADisplay dpy, VASurfaceID *surfaces, int num_surfaces)
{
    return g_va.vaDestroySurfaces ? g_va.vaDestroySurfaces(dpy, surfaces, num_surfaces) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaCreateContext(VADisplay dpy, VAConfigID config_id, int picture_width, int picture_height, int flag, VASurfaceID *render_targets, int num_render_targets, VAContextID *context)
{
    return g_va.vaCreateContext ? g_va.vaCreateContext(dpy, config_id, picture_width, picture_height, flag, render_targets, num_render_targets, context) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDestroyContext(VADisplay dpy, VAContextID context)
{
    return g_va.vaDestroyContext ? g_va.vaDestroyContext(dpy, context) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaCreateBuffer(VADisplay dpy, VAContextID context, VABufferType type, unsigned int size, unsigned int num_elements, void *data, VABufferID *buf_id)
{
    return g_va.vaCreateBuffer ? g_va.vaCreateBuffer(dpy, context, type, size, num_elements, data, buf_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDestroyBuffer(VADisplay dpy, VABufferID buffer_id)
{
    return g_va.vaDestroyBuffer ? g_va.vaDestroyBuffer(dpy, buffer_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaMapBuffer(VADisplay dpy, VABufferID buf_id, void **pbuf)
{
    return g_va.vaMapBuffer ? g_va.vaMapBuffer(dpy, buf_id, pbuf) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaMapBuffer2(VADisplay dpy, VABufferID buf_id, void **pbuf, uint32_t flags)
{
    if (g_va.vaMapBuffer2) return g_va.vaMapBuffer2(dpy, buf_id, pbuf, flags);
    return g_va.vaMapBuffer ? g_va.vaMapBuffer(dpy, buf_id, pbuf) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaUnmapBuffer(VADisplay dpy, VABufferID buf_id)
{
    return g_va.vaUnmapBuffer ? g_va.vaUnmapBuffer(dpy, buf_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaAcquireBufferHandle(VADisplay dpy, VABufferID buf_id, VABufferInfo *buf_info)
{
    return g_va.vaAcquireBufferHandle ? g_va.vaAcquireBufferHandle(dpy, buf_id, buf_info) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaReleaseBufferHandle(VADisplay dpy, VABufferID buf_id)
{
    return g_va.vaReleaseBufferHandle ? g_va.vaReleaseBufferHandle(dpy, buf_id) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaExportSurfaceHandle(VADisplay dpy, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void *descriptor)
{
    return g_va.vaExportSurfaceHandle ? g_va.vaExportSurfaceHandle(dpy, surface_id, mem_type, flags, descriptor) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaBeginPicture(VADisplay dpy, VAContextID context, VASurfaceID render_target)
{
    return g_va.vaBeginPicture ? g_va.vaBeginPicture(dpy, context, render_target) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaRenderPicture(VADisplay dpy, VAContextID context, VABufferID *buffers, int num_buffers)
{
    return g_va.vaRenderPicture ? g_va.vaRenderPicture(dpy, context, buffers, num_buffers) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaEndPicture(VADisplay dpy, VAContextID context)
{
    return g_va.vaEndPicture ? g_va.vaEndPicture(dpy, context) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaSyncSurface(VADisplay dpy, VASurfaceID render_target)
{
    return g_va.vaSyncSurface ? g_va.vaSyncSurface(dpy, render_target) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaSyncBuffer(VADisplay dpy, VABufferID buf_id, uint64_t timeout_ns)
{
    return g_va.vaSyncBuffer ? g_va.vaSyncBuffer(dpy, buf_id, timeout_ns) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaQueryImageFormats(VADisplay dpy, VAImageFormat *format_list, int *num_formats)
{
    return g_va.vaQueryImageFormats ? g_va.vaQueryImageFormats(dpy, format_list, num_formats) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaCreateImage(VADisplay dpy, VAImageFormat *format, int width, int height, VAImage *image)
{
    return g_va.vaCreateImage ? g_va.vaCreateImage(dpy, format, width, height, image) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDeriveImage(VADisplay dpy, VASurfaceID surface, VAImage *image)
{
    return g_va.vaDeriveImage ? g_va.vaDeriveImage(dpy, surface, image) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaDestroyImage(VADisplay dpy, VAImageID image)
{
    return g_va.vaDestroyImage ? g_va.vaDestroyImage(dpy, image) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaPutImage(VADisplay dpy, VASurfaceID surface, VAImageID image, int src_x, int src_y, unsigned int src_width, unsigned int src_height, int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height)
{
    return g_va.vaPutImage ? g_va.vaPutImage(dpy, surface, image, src_x, src_y, src_width, src_height, dest_x, dest_y, dest_width, dest_height) : VA_STATUS_ERROR_UNIMPLEMENTED;
}

BSV_VA_HIDDEN VAStatus vaGetImage(VADisplay dpy, VASurfaceID surface, int x, int y, unsigned int width, unsigned int height, VAImageID image)
{
    return g_va.vaGetImage ? g_va.vaGetImage(dpy, surface, x, y, width, height, image) : VA_STATUS_ERROR_UNIMPLEMENTED;
}
