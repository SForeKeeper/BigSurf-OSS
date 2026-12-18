/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ServiceRuntime.h"
#include "../DriverConnection.h"
#include "../NetworkConfig.h"
#include "../BrokerDaemon.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int BSServiceMain(int argc,char **argv);
static unsigned checks;
static void check(int yes,const char *why){++checks;if(!yes){fprintf(stderr,"FAIL %s\n",why);exit(1);}}
static uid_t fakeUid=0,fakeEuid=0;
static int prepareResult,prepareCount,closeRuntimeCount,openCount,closeDriverCount;
static unsigned sleepCount,capabilities;
static int openSuccessOn=1;
static int hiddenRequired,bound,networkResult,networkCount,execCount,execReturn;
static int driverClosed,ensureSawClosed;
static char ensuredName[sizeof(((struct BSSupplicantIdentity *)0)->interfaceName)];

uid_t getuid(void){return fakeUid;}
uid_t geteuid(void){return fakeEuid;}
unsigned int sleep(unsigned int seconds){(void)seconds;++sleepCount;return 0;}
int BSServicePrepare(const char *root,struct BSServiceRuntime *runtime){
    check(!strcmp(root,"/Library/Application Support/BigSurf/WiFi"),"production root passed to prepare");
    ++prepareCount;runtime->lock=41;runtime->requiresDirectedScan=hiddenRequired;return prepareResult;
}
void BSServiceClose(struct BSServiceRuntime *runtime){++closeRuntimeCount;runtime->lock=-1;}
IOReturn BSDriverOpen(struct BSDriverConnection *connection){
    ++openCount;memset(connection,0,sizeof(*connection));
    if(openCount!=openSuccessOn)return kIOReturnNotFound;
    connection->status.capabilities=capabilities;connection->status.bound=(uint32_t)bound;
    memcpy(connection->identity.interfaceName,"en7",4);return kIOReturnSuccess;
}
void BSDriverClose(struct BSDriverConnection *connection){
    ++closeDriverCount;driverClosed=1;memset(connection,0,sizeof(*connection));
}
int BSNetworkEnsure(const char *name){
    ++networkCount;ensureSawClosed=driverClosed;
    snprintf(ensuredName,sizeof(ensuredName),"%s",name);return networkResult;
}
/* The production entry now hands the prepared runtime to the broker, which
 * supervises the supplicant child; its startup status passes through. */
int BSBrokerRun(struct BSServiceRuntime *runtime,const char *name){
    check(runtime->lock==41,"prepared runtime retained through broker start");
    check(driverClosed,"discovery driver closed before broker start");
    check(!strcmp(name,"en7"),"copied validated interface passed to broker");
    ++execCount;return execReturn;
}

static void reset(void){
    fakeUid=fakeEuid=0;prepareResult=0;prepareCount=closeRuntimeCount=openCount=closeDriverCount=0;
    sleepCount=0;openSuccessOn=1;capabilities=BS_SUPPLICANT_CAP_SCAN_REQUEST;
    hiddenRequired=bound=0;networkResult=BS_NETWORK_EXISTING;networkCount=execCount=0;
    execReturn=71;driverClosed=ensureSawClosed=0;ensuredName[0]=0;
}
static int run(int argc){char *argv[]={(char *)"bigsurf-wifid",NULL};return BSServiceMain(argc,argv);}
static void testEntryGuards(void){
    reset();check(run(2)==78 && !prepareCount && !openCount,"argument guard precedes preparation and discovery");
    reset();fakeUid=501;check(run(1)==78 && !prepareCount && !openCount,"uid guard precedes preparation and discovery");
    reset();fakeEuid=501;check(run(1)==78 && !prepareCount && !openCount,"euid guard precedes preparation and discovery");
    reset();prepareResult=-1;check(run(1)==78 && prepareCount==1 && !openCount && !closeRuntimeCount,
          "prepare rejection stops before driver discovery");
}
static void testDiscoveryAndExistingGuards(void){
    reset();openSuccessOn=31;
    check(run(1)==69 && openCount==30 && sleepCount==29 && closeRuntimeCount==1 && !networkCount && !execCount,
          "discovery failure exhausts bounded retries and closes runtime");
    reset();hiddenRequired=1;capabilities=0;
    check(run(1)==78 && openCount==1 && closeDriverCount==1 && closeRuntimeCount==1 && !networkCount && !execCount,
          "hidden profile guard closes driver/runtime before provisioning");
    reset();bound=1;
    check(run(1)==75 && openCount==1 && closeDriverCount==1 && closeRuntimeCount==1 && !networkCount && !execCount,
          "existing authentication owner guard closes driver/runtime before provisioning");
}
static void testSuccessfulProvisioning(void){
    for(int result=BS_NETWORK_EXISTING;result<=BS_NETWORK_CREATED;++result){
        reset();networkResult=result;
        check(run(1)==71 && openCount==1 && closeDriverCount==1 && networkCount==1 && execCount==1 &&
              closeRuntimeCount==1 && ensureSawClosed && !strcmp(ensuredName,"en7"),
              "existing/created service provisions after close and reaches the broker");
    }
    const int statuses[]={69,78};
    for(unsigned i=0;i<2;++i){
        reset();execReturn=statuses[i];
        check(run(1)==statuses[i] && execCount==1 && closeRuntimeCount==1,
              "broker startup status passes through and the runtime lock is closed");
    }
}
static void testProvisionFailures(void){
    const int failures[]={BS_NETWORK_INVALID,BS_NETWORK_PERMISSION,BS_NETWORK_BUSY,BS_NETWORK_FAILED,
                          BS_NETWORK_COMMITTED_NOT_APPLIED};
    for(unsigned i=0;i<sizeof(failures)/sizeof(failures[0]);++i){
        reset();networkResult=failures[i];
        const int expected=failures[i]==BS_NETWORK_COMMITTED_NOT_APPLIED?70:
            failures[i]==BS_NETWORK_PERMISSION?77:failures[i]==BS_NETWORK_BUSY?75:69;
        int result;
        FILE *diagnostic=NULL;int savedStderr=-1;
        if(failures[i]==BS_NETWORK_COMMITTED_NOT_APPLIED){
            diagnostic=tmpfile();check(diagnostic!=NULL,"partial-apply diagnostic capture created");
            fflush(stderr);savedStderr=dup(STDERR_FILENO);
            check(savedStderr>=0 && dup2(fileno(diagnostic),STDERR_FILENO)>=0,"partial-apply diagnostic capture installed");
        }
        result=run(1);
        if(diagnostic){
            fflush(stderr);check(dup2(savedStderr,STDERR_FILENO)>=0,"partial-apply diagnostic capture restored");
            close(savedStderr);rewind(diagnostic);char text[256]={0};
            size_t length=fread(text,1,sizeof(text)-1,diagnostic);text[length]=0;fclose(diagnostic);
            check(strstr(text,"committed but changes were not applied")!=NULL,
                  "partial apply reports committed-but-not-applied state distinctly");
        }
        check(result==expected && openCount==1 && closeDriverCount==1 && networkCount==1 && !execCount &&
              closeRuntimeCount==1 && ensureSawClosed && !strcmp(ensuredName,"en7"),
              "provisioning failure closes runtime and never starts supplicant");
    }
}
int main(void){
    testEntryGuards();testDiscoveryAndExistingGuards();testSuccessfulProvisioning();testProvisionFailures();
    printf("PASS ServiceMainTests checks=%u\n",checks);return 0;
}
