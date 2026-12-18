/* SPDX-License-Identifier: BSD-3-Clause */
#include "ServiceRuntime.h"
#include "BrokerDaemon.h"
#include "DriverConnection.h"
#include "NetworkConfig.h"
#include <unistd.h>
#include <stdio.h>
#define BIGSURF_SERVICE_ROOT "/Library/Application Support/BigSurf/WiFi"
int main(int argc,char **argv) {
    (void)argv;
    if(argc!=1 || getuid()!=0 || geteuid()!=0){fputs("BigSurf service requires launchd root context and no arguments\n",stderr);return 78;}
    struct BSServiceRuntime runtime;
    if(BSServicePrepare(BIGSURF_SERVICE_ROOT,&runtime)) {
        fputs("BigSurf service configuration or instance lock rejected\n",stderr);return 78;
    }
    struct BSDriverConnection connection;
    IOReturn opened=kIOReturnNotFound;
    for(unsigned attempt=0;attempt<30;++attempt) {
        opened=BSDriverOpen(&connection);if(opened==kIOReturnSuccess)break;
        if(attempt<29)sleep(1);
    }
    if(opened!=kIOReturnSuccess) {
        fputs("BigSurf interface unavailable\n",stderr);BSServiceClose(&runtime);return 69;
    }
    if(runtime.requiresDirectedScan && !(connection.status.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST)) {
        BSDriverClose(&connection);BSServiceClose(&runtime);
        fputs("BigSurf hidden profiles require typed scan support\n",stderr);return 78;
    }
    if(connection.status.bound) {
        BSDriverClose(&connection);BSServiceClose(&runtime);
        fputs("BigSurf interface already has an authentication owner\n",stderr);return 75;
    }
    char name[sizeof(connection.identity.interfaceName)];
    __builtin_memcpy(name,connection.identity.interfaceName,sizeof(name));BSDriverClose(&connection);
    int network=BSNetworkEnsure(name);
    if(network!=BS_NETWORK_EXISTING && network!=BS_NETWORK_CREATED) {
        BSServiceClose(&runtime);
        if(network==BS_NETWORK_COMMITTED_NOT_APPLIED) {
            fputs("BigSurf network service was committed but changes were not applied; restart macOS networking before retrying\n",stderr);
            return 70;
        }
        fputs("BigSurf network service could not be provisioned\n",stderr);
        return network==BS_NETWORK_BUSY?75:network==BS_NETWORK_PERMISSION?77:69;
    }
    /* The read-only discovery connection is closed. The broker keeps the
     * instance lock for its lifetime, supervises one supplicant child (the
     * only binder) and serves typed control; it returns only on startup
     * failure, and exits from its SIGTERM handler otherwise. */
    int status=BSBrokerRun(&runtime,name);BSServiceClose(&runtime);
    if(status==71)fputs("BigSurf supplicant could not start\n",stderr);
    return status;
}
