/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_BROKER_LOG_H
#define BIGSURF_BROKER_LOG_H
/* One-line diagnostics on stderr, which launchd sends to
 * /Library/Logs/BigSurf/wifi.log (StandardErrorPath). Each line carries the
 * wall clock (it can jump: the Surface's RTC holds local time until the
 * clock is corrected) and the monotonic clock, and is written with a single
 * write(2). Callers must never pass credentials, request bodies or SSIDs. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BS_LOG_PATH "/Library/Logs/BigSurf/wifi.log"

__attribute__((format(printf,2,0)))
static inline void BSLogV(const char *component,const char *format,va_list arguments) {
    char line[512];
    struct timespec wall,mono;
    clock_gettime(CLOCK_REALTIME,&wall);clock_gettime(CLOCK_MONOTONIC,&mono);
    struct tm local;time_t seconds=wall.tv_sec;localtime_r(&seconds,&local);
    size_t n=strftime(line,sizeof(line),"%Y-%m-%d %H:%M:%S %z",&local);
    int used=snprintf(line+n,sizeof(line)-n," mono=%lld.%03ld bigsurf-wifid[%d] %s: ",
                      (long long)mono.tv_sec,mono.tv_nsec/1000000L,(int)getpid(),component);
    if(used<0)return;
    n+=(size_t)used<sizeof(line)-n?(size_t)used:sizeof(line)-n-1;
    used=vsnprintf(line+n,sizeof(line)-n,format,arguments);
    if(used<0)return;
    n+=(size_t)used<sizeof(line)-n?(size_t)used:sizeof(line)-n-1;
    if(n>=sizeof(line)-1)n=sizeof(line)-2;
    line[n++]='\n';
    ssize_t ignored=write(STDERR_FILENO,line,n);(void)ignored;
}
__attribute__((format(printf,2,3)))
static inline void BSLog(const char *component,const char *format,...) {
    va_list arguments;va_start(arguments,format);BSLogV(component,format,arguments);va_end(arguments);
}
#endif
