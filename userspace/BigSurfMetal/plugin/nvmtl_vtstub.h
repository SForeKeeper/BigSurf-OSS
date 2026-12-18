#ifndef NVMTL_VTSTUB_H
#define NVMTL_VTSTUB_H
#include <string.h>

// VideoToolbox stub decoder (#112): on an Intel GPU the plugin can register
// libbsvstub.dylib, a decoder that logs what VideoToolbox asks and declines every session. Off by default.
// bigsurf-metal-vtstub=N (a whole kern.bootargs token); NVMTL_VTSTUB=N overrides it (one process, or a login
// session through `launchctl setenv`): 0 off, 1 decline in startSession (logs format and destination attributes),
// 2 decline in the factory. Never in WindowServer, which decodes no video.
enum { NVMTL_VTSTUB_OFF = 0, NVMTL_VTSTUB_SESSION = 1, NVMTL_VTSTUB_FACTORY = 2 };

// A value that is exactly one digit 0-2 ending the token, else -1.
static inline int nvmtl_vtstub_mode_of(const char *v)
{
    if (!v || v[0] < '0' || v[0] > '2') return -1;
    return v[1] == 0 || v[1] == ' ' || v[1] == '\t' || v[1] == '\n' ? v[0] - '0' : -1;
}
// boot_args: kern.bootargs (NULL when unreadable); env: NVMTL_VTSTUB (NULL when unset); progname: getprogname().
static inline int nvmtl_vtstub_decide(const char *boot_args, const char *env, const char *progname)
{
    if (progname && !strcmp(progname, "WindowServer")) return NVMTL_VTSTUB_OFF;
    if (env) { const int m = nvmtl_vtstub_mode_of(env); return m < 0 ? NVMTL_VTSTUB_OFF : m; }
    static const char key[] = "bigsurf-metal-vtstub=";
    for (const char *p = boot_args; p && (p = strstr(p, key)) != NULL; p++)
        if (p == boot_args || p[-1] == ' ' || p[-1] == '\t') {
            const int m = nvmtl_vtstub_mode_of(p + sizeof key - 1);
            return m < 0 ? NVMTL_VTSTUB_OFF : m;
        }
    return NVMTL_VTSTUB_OFF;
}
#endif
