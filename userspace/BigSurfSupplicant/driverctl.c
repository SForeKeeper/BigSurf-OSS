/* SPDX-License-Identifier: BSD-3-Clause */
#include "DriverConnection.h"
#include "ScanDisplay.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
int main(int argc,char **argv) {
    if(argc!=2 || (!strcmp(argv[1],"--help"))) {
        puts("Usage: bigsurf-wifictl status|scan\nscan binds the privileged client and powers the radio; owner-present Surface test only.");
        return argc==2?0:2;
    }
    if(strcmp(argv[1],"status") && strcmp(argv[1],"scan")){fputs("Unknown command\n",stderr);return 2;}
    struct BSDriverConnection driver;
    IOReturn result=BSDriverOpen(&driver);
    if(result!=kIOReturnSuccess){fprintf(stderr,"Open: 0x%x\n",result);return 1;}
    if(!strcmp(argv[1],"status")) {
        printf("ABI %u generation %llu capabilities 0x%x bound %u authorized %u queued %u\n",
            driver.status.version,(unsigned long long)driver.status.generation,driver.status.capabilities,
            driver.status.bound,driver.status.authorized,driver.status.queuedEvents);
    } else {
        result=BSDriverBind(&driver);
        if(result==kIOReturnSuccess)result=BSDriverScan(&driver);
        unsigned attempts=0;int done=0;
        while(result==kIOReturnSuccess && !done && attempts++<2000) {
            struct BSSupplicantEvent event;
            result=BSDriverReadEvent(&driver,&event);
            if(result==kIOReturnNotReady){result=kIOReturnSuccess;usleep(10000);continue;}
            if(result!=kIOReturnSuccess)break;
            printf("event %u generation %llu frequency %u bytes %u flags %u\n",event.kind,
                (unsigned long long)event.generation,event.frequency,event.length,event.flags);
            const uint8_t *ssid=NULL;size_t ssidLength=0;
            if(BSScanSSID(&event,&ssid,&ssidLength)) {
                printf("bss %02x:%02x:%02x:%02x:%02x:%02x frequency %u signal %d ssid_hex ",
                    event.data[16],event.data[17],event.data[18],event.data[19],event.data[20],event.data[21],
                    event.frequency,event.signalDbm);
                // Hex preserves binary/hidden SSIDs and cannot inject terminal controls.
                for(size_t i=0;i<ssidLength;++i)printf("%02x",ssid[i]);
                putchar('\n');
            }
            if(event.kind==BS_SUPPLICANT_EVENT_SCAN_DONE)done=1;
            if(event.kind==BS_SUPPLICANT_EVENT_ERROR){result=kIOReturnIOError;break;}
        }
        if(result==kIOReturnSuccess && !done)result=kIOReturnTimeout;
    }
    BSDriverClose(&driver);
    if(result!=kIOReturnSuccess)fprintf(stderr,"Request: 0x%x\n",result);
    return result==kIOReturnSuccess?0:1;
}
