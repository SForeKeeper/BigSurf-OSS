/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SCAN_DISPLAY_H
#define BIGSURF_SCAN_DISPLAY_H
#include "SupplicantABI.h"
#include <stddef.h>
/* A display-only view of a complete beacon/probe-response SSID element. */
static inline int BSScanSSID(const struct BSSupplicantEvent *event,
                             const uint8_t **ssid,size_t *length) {
    *ssid=NULL;*length=0;
    if(!event || event->kind!=BS_SUPPLICANT_EVENT_SCAN_FRAME ||
       event->length<36 || event->length>BS_SUPPLICANT_MAX_FRAME ||
       (event->data[0]!=0x80 && event->data[0]!=0x50))return 0;
    for(size_t pos=36;pos<event->length;) {
        if(event->length-pos<2)return 0;
        const unsigned id=event->data[pos],size=event->data[pos+1];pos+=2;
        if(size>event->length-pos)return 0;
        if(id==0){
            if(*ssid || size>32)return 0;
            *ssid=event->data+pos;*length=size;
        }
        pos+=size;
    }
    return *ssid!=NULL;
}
#endif
