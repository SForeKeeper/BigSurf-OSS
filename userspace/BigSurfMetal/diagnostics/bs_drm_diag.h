/* SPDX-License-Identifier: MIT */
#pragma once
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>
#include "nvmtl_log_open.h"   /* copied beside this file by build.py */

/* Diagnostic output is limited to WindowServer and the explicit boot argument. */
static pthread_once_t bs_drm_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t bs_drm_lock = PTHREAD_MUTEX_INITIALIZER;
static bool bs_drm_enabled;
static unsigned bs_drm_count;

static void bs_drm_diag_init(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "WindowServer")) return;
    char args[4097] = {0}; size_t n = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) return;
    const char *p = args;
    const char token[] = "bigsurf-drm-diag=1";
    while ((p = strstr(p, token))) {
        if ((p == args || p[-1] == ' ') && (p[sizeof(token)-1] == '\0' || p[sizeof(token)-1] == ' ')) {
            bs_drm_enabled = true;
            break;
        }
        ++p;
    }
}

static void bs_drm_diag(const char *format, ...)
{
    const int saved = errno;
    pthread_once(&bs_drm_once, bs_drm_diag_init);
    if (!bs_drm_enabled) { errno = saved; return; }
    pthread_mutex_lock(&bs_drm_lock);
    unsigned index = bs_drm_count++;
    if (index <= 254) {
        FILE *f = nvmtl_log_open("/tmp/nvmtl.log");   /* WindowServer may create it: 0666 for the other clients */
        if (f) {
            if (!index) {
                gid_t groups[128]; int count = getgroups(128, groups);
                fprintf(f, "BigSurfDRM credentials pid=%d uid=%u euid=%u gid=%u egid=%u groups_count=%d groups=",
                        getpid(), (unsigned)getuid(), (unsigned)geteuid(), (unsigned)getgid(), (unsigned)getegid(), count);
                for (int i = 0; i < count; ++i) fprintf(f, "%s%u", i ? "," : "", (unsigned)groups[i]);
                fputc('\n', f);
            }
            if (index == 254) fputs("BigSurfDRM overflow\n", f);
            else {
                va_list ap; va_start(ap, format);
                fprintf(f, "BigSurfDRM pid=%d ", getpid());
                vfprintf(f, format, ap); fputc('\n', f);
                va_end(ap);
            }
            fclose(f);
        }
    }
    pthread_mutex_unlock(&bs_drm_lock);
    errno = saved;
}
