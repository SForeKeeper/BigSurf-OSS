/* SPDX-License-Identifier: BSD-3-Clause */
#include "BrokerDaemon.h"
#include "BrokerLog.h"
#include "DriverConnection.h"
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* Production broker hooks: the native Mach-service ControlServer and an
 * unbound IOKit observer. The observer only opens the user client and reads
 * STATUS/RADIO_STATUS (plus, while no owner is bound, the controller's
 * SupplicantBound/RuntimeFailure/RecoveryBudgetExhausted/RecoveryState
 * IORegistry properties); it never binds, takes a lease or mutates the
 * driver, so the supervised supplicant remains the sole authentication owner. */
static pthread_mutex_t observerLock=PTHREAD_MUTEX_INITIALIZER;
static struct BSDriverConnection observer;
static int observerOpen;

/* Read-only IORegistry properties of the BigSurfWiFi controller. They are
 * history (they survive rebinds) and only classify an already observed lease
 * loss; absent properties read as 0. */
static uint32_t numberProperty(io_service_t service,CFStringRef key) {
    CFTypeRef value=IORegistryEntryCreateCFProperty(service,key,kCFAllocatorDefault,0);
    uint32_t result=0;
    if(value && CFGetTypeID(value)==CFBooleanGetTypeID())result=CFBooleanGetValue((CFBooleanRef)value)?1U:0U;
    else if(value && CFGetTypeID(value)==CFNumberGetTypeID()) {
        long long number=0;
        if(CFNumberGetValue((CFNumberRef)value,kCFNumberLongLongType,&number) && number>0)
            result=number>UINT32_MAX?UINT32_MAX:(uint32_t)number;
    }
    if(value)CFRelease(value);
    return result;
}
static void readHealth(struct BSBrokerDriverObservation *o) {
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("BigSurfWiFi"));
    if(!service)return;
    o->registryBound=numberProperty(service,CFSTR("SupplicantBound"));
    o->runtimeFailure=numberProperty(service,CFSTR("RuntimeFailure"));
    o->recoveryExhausted=numberProperty(service,CFSTR("RecoveryBudgetExhausted"));
    CFTypeRef state=IORegistryEntryCreateCFProperty(service,CFSTR("RecoveryState"),kCFAllocatorDefault,0);
    if(state && CFGetTypeID(state)==CFStringGetTypeID())
        o->recoveryFailed=CFEqual(state,CFSTR("failed")) || CFEqual(state,CFSTR("failed-dma-quarantined"));
    if(state)CFRelease(state);
    IOObjectRelease(service);o->healthValid=1;
}
static int observe(void *context,struct BSBrokerDriverObservation *o) {
    (void)context;memset(o,0,sizeof(*o));
    int result=-1;
    pthread_mutex_lock(&observerLock);
    if(!observerOpen && BSDriverOpen(&observer)==kIOReturnSuccess)observerOpen=1;
    if(observerOpen && BSDriverRefresh(&observer)==kIOReturnSuccess) {
        o->capabilities=observer.status.capabilities;o->bound=observer.status.bound;
        o->authorized=observer.status.authorized;o->generation=observer.status.generation;
        struct BSSupplicantRadioStatus radio;
        if((o->capabilities&BS_SUPPLICANT_CAP_RADIO_POWER) &&
           BSDriverRadioStatus(&observer,&radio)==kIOReturnSuccess) {
            o->radioValid=1;o->radioIntent=radio.intent;o->radioState=radio.state;
        }
        /* Only a lease-less kernel needs its fault history. */
        if(!o->bound)readHealth(o);
        result=0;
    } else if(observerOpen) {
        BSDriverClose(&observer);observerOpen=0; /* reopen on the next observation */
    }
    pthread_mutex_unlock(&observerLock);
    return result;
}
static BSControlServer *startServer(void *context,const struct BSControlServerConfig *config) {
    (void)context;
    BSControlServer *server=BSControlServerCreate(config);
    if(server && BSControlServerStart(server)) {
        BSControlServerStop(server);BSControlServerRelease(server);server=NULL;
    }
    return server;
}
/* launchd opens BS_LOG_PATH as stderr (StandardErrorPath). newsyslog
 * (/etc/newsyslog.d/org.bigsurf.wifi.conf, flag N: no signal) renames it when
 * it grows; once a minute the broker notices and reopens the path, so lines
 * never keep going to the rotated file. Only when stderr is that file. */
static void watchLog(void) {
    struct stat out,path;
    if(fstat(STDERR_FILENO,&out) || !S_ISREG(out.st_mode) || lstat(BS_LOG_PATH,&path) ||
       out.st_dev!=path.st_dev || out.st_ino!=path.st_ino)return;
    dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,
                                                   dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
    if(!timer)return;
    dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,60LL*NSEC_PER_SEC),60ULL*NSEC_PER_SEC,
                              5ULL*NSEC_PER_SEC);
    dispatch_source_set_event_handler(timer,^{
        struct stat current,named;
        if(fstat(STDERR_FILENO,&current))return;
        if(!lstat(BS_LOG_PATH,&named) && named.st_dev==current.st_dev && named.st_ino==current.st_ino)return;
        int fd=open(BS_LOG_PATH,O_WRONLY|O_APPEND|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0644);
        if(fd<0)return;
        struct stat opened;
        if(fstat(fd,&opened) || !S_ISREG(opened.st_mode) || opened.st_nlink!=1){close(fd);return;}
        (void)fchmod(fd,0644); /* the daemon's umask is 077 */
        if(dup2(fd,STDERR_FILENO)>=0)BSLog("broker","log reopened after rotation");
        close(fd);
    });
    dispatch_resume(timer); /* lives for the process */
}
int BSBrokerRun(struct BSServiceRuntime *runtime,const char *interfaceName) {
    static const struct BSBrokerDaemonHooks hooks={NULL,startServer,observe,NULL};
    struct timespec wall;clock_gettime(CLOCK_REALTIME,&wall);
    BSLog("broker","starting: interface %s, control protocol %u, wall clock %lld",interfaceName,
          BS_CONTROL_VERSION,(long long)wall.tv_sec);
    watchLog();
    return BSBrokerRunWithHooks(runtime,interfaceName,&hooks);
}
