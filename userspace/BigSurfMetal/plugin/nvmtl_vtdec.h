#ifndef NVMTL_VTDEC_H
#define NVMTL_VTDEC_H
#include <string.h>

// The VideoToolbox decoder (#112): on an Intel GPU the plugin can register
// libbsvdec_vt.dylib (avc1/avc3/hvc1/hev1 at VTRating 1000) from beside itself. Off by default.
// bigsurf-metal-vtdec=N (a whole kern.bootargs token); NVMTL_VTDEC=N overrides it (one process, or a login session
// through `launchctl setenv`):
//   0 off
//   1 vulkan back end (the media engine through the plugin's own ICD), registered at Metal device init
//   2 sw back end (libavcodec on the CPU), registered at Metal device init
//   3 vulkan back end, registered in the plugin's +load (PLAN 3.3 X2's fallback, when device init comes after the
//     process's first decoder selection)
//   4 sw back end, registered in +load
// With the vulkan back end the plugin adds video-decode to ANV_DEBUG in +load, before its own Vulkan instance: ANV
// reads ANV_DEBUG once per process and offers its video queue only with it. Never in WindowServer, which decodes no
// video. When this is on, the V0 stub (bigsurf-metal-vtstub) is not registered: both would claim the same codecs.
enum { NVMTL_VTDEC_OFF = 0, NVMTL_VTDEC_VK_INIT = 1, NVMTL_VTDEC_SW_INIT = 2, NVMTL_VTDEC_VK_LOAD = 3, NVMTL_VTDEC_SW_LOAD = 4 };

// A value that is exactly one digit 0-4 ending the token, else -1.
static inline int nvmtl_vtdec_mode_of(const char *v)
{
    if (!v || v[0] < '0' || v[0] > '4') return -1;
    return v[1] == 0 || v[1] == ' ' || v[1] == '\t' || v[1] == '\n' ? v[0] - '0' : -1;
}
// boot_args: kern.bootargs (NULL when unreadable); env: NVMTL_VTDEC (NULL when unset); progname: getprogname().
static inline int nvmtl_vtdec_decide(const char *boot_args, const char *env, const char *progname)
{
    if (progname && !strcmp(progname, "WindowServer")) return NVMTL_VTDEC_OFF;
    if (env) { const int m = nvmtl_vtdec_mode_of(env); return m < 0 ? NVMTL_VTDEC_OFF : m; }
    static const char key[] = "bigsurf-metal-vtdec=";
    for (const char *p = boot_args; p && (p = strstr(p, key)) != NULL; p++)
        if (p == boot_args || p[-1] == ' ' || p[-1] == '\t') {
            const int m = nvmtl_vtdec_mode_of(p + sizeof key - 1);
            return m < 0 ? NVMTL_VTDEC_OFF : m;
        }
    return NVMTL_VTDEC_OFF;
}
static inline int nvmtl_vtdec_vulkan(int mode) { return mode == NVMTL_VTDEC_VK_INIT || mode == NVMTL_VTDEC_VK_LOAD; }
static inline int nvmtl_vtdec_at_load(int mode) { return mode == NVMTL_VTDEC_VK_LOAD || mode == NVMTL_VTDEC_SW_LOAD; }

// The decoder's lines that nvlog's cap of 8 lines per format must not drop (NVMTLDevice.m nvmtl_vtdec_log). Each
// kind shares one format across every session of a process: a session's idle and end lines and the exit note come
// once per session; the `picture ring` lines and the `picture pts` line that follows each (#428 V2, #963: which
// picture went out when, and its sample and presentation time) come only while bigsurf-present-trace=1 is set.
static inline int nvmtl_vtdec_keeps(const char *line)
{
    return strstr(line, " picture ring ") || strstr(line, " picture pts ") || strstr(line, " ends in ") || strstr(line, " idle in ")
        || strstr(line, " before process exit");
}

// ANV_DEBUG with video-decode added: cur (NULL when unset) into out. Returns 0 when cur already has it (nothing to
// set), 1 when out holds the new value, -1 when it does not fit.
static inline int nvmtl_vtdec_anv_debug(const char *cur, char *out, size_t cap)
{
    if (cur) {
        for (const char *p = cur; (p = strstr(p, "video-decode")) != NULL; p++) {
            const char e = p[sizeof "video-decode" - 1];
            if ((p == cur || p[-1] == ',') && (e == 0 || e == ',')) return 0;
        }
    }
    const size_t n = cur && *cur ? strlen(cur) : 0;
    if (n + 1 + sizeof "video-decode" > cap) return -1;
    if (n) { memcpy(out, cur, n); out[n] = ','; memcpy(out + n + 1, "video-decode", sizeof "video-decode"); }
    else memcpy(out, "video-decode", sizeof "video-decode");
    return 1;
}
#endif
