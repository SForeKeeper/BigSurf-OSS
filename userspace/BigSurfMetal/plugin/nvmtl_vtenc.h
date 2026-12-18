#ifndef NVMTL_VTENC_H
#define NVMTL_VTENC_H
#include <string.h>

// Controls in-process VideoToolbox H.264/HEVC encoder registration from libbsvenc_vt.dylib
// beside BigSurfMTLDriver (org.bigsurf.videoencoder.{avc1,hvc1} at VTRating 1000,
// VTQualityRating 100; #466, #773).
//
// Off by default and always disabled in WindowServer, which encodes no video.
// Configured by whole token bigsurf-metal-vtenc=N in kern.bootargs or overridden per process
// (or login session via `launchctl setenv`) by NVMTL_VTENC=N:
//   0 off
//   1 hardware VA-API back end (BSV_ENCVT_VA), registered at +load when VideoToolbox is
//     already linked in the process and retried at Metal device init if dlopened later
//   2 software libavcodec back end (BSV_ENCVT_SW), same two-point registration
//   3 hardware VA-API back end (BSV_ENCVT_VA), eager +load mode (logs if VideoToolbox is
//     not yet loaded at +load, still retrying at Metal device init)
//   4 software libavcodec back end (BSV_ENCVT_SW), eager +load mode
// For the VA back end, NVMTL_VA_LIB overrides /opt/bigsurf-va/lib and NVMTL_DRM_DEVICE
// overrides /dev/dri/renderD128.
enum {
    NVMTL_VTENC_OFF = 0,
    NVMTL_VTENC_VA_INIT = 1,
    NVMTL_VTENC_SW_INIT = 2,
    NVMTL_VTENC_VA_LOAD = 3,
    NVMTL_VTENC_SW_LOAD = 4,
};

// Returns 0..4 when v starts with a single digit ending the token, else -1.
static inline int nvmtl_vtenc_mode_of(const char *v)
{
    if (!v || v[0] < '0' || v[0] > '4') return -1;
    return v[1] == 0 || v[1] == ' ' || v[1] == '\t' || v[1] == '\n' ? v[0] - '0' : -1;
}

// boot_args: kern.bootargs (NULL when unreadable); env: NVMTL_VTENC (NULL when unset);
// progname: getprogname().
static inline int nvmtl_vtenc_decide(const char *boot_args, const char *env, const char *progname)
{
    if (progname && !strcmp(progname, "WindowServer")) return NVMTL_VTENC_OFF;
    if (env) {
        const int m = nvmtl_vtenc_mode_of(env);
        return m < 0 ? NVMTL_VTENC_OFF : m;
    }
    static const char key[] = "bigsurf-metal-vtenc=";
    for (const char *p = boot_args; p && (p = strstr(p, key)) != NULL; p++)
        if (p == boot_args || p[-1] == ' ' || p[-1] == '\t') {
            const int m = nvmtl_vtenc_mode_of(p + sizeof key - 1);
            return m < 0 ? NVMTL_VTENC_OFF : m;
        }
    return NVMTL_VTENC_OFF;
}

static inline int nvmtl_vtenc_va(int mode)
{
    return mode == NVMTL_VTENC_VA_INIT || mode == NVMTL_VTENC_VA_LOAD;
}

static inline int nvmtl_vtenc_at_load(int mode)
{
    return mode == NVMTL_VTENC_VA_LOAD || mode == NVMTL_VTENC_SW_LOAD;
}

static inline const char *nvmtl_vtenc_va_lib(const char *env)
{
    return (env && *env) ? env : "/opt/bigsurf-va/lib";
}

static inline const char *nvmtl_vtenc_drm_device(const char *env)
{
    return (env && *env) ? env : "/dev/dri/renderD128";
}

#endif
