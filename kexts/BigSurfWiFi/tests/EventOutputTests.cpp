// SPDX-License-Identifier: BSD-3-Clause
#include "EventOutput.hpp"
#include "SupplicantABI.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks=0;
static void check(bool value,const char *label) {
    ++checks;if(!value){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}
}
struct Descriptor {
    unsigned prepared=0,written=0,completed=0;
    int prepareResult=0,completeResult=0;bool shortWrite=false;
    size_t length=sizeof(BSSupplicantEvent);
    unsigned char bytes[sizeof(BSSupplicantEvent)]={};
    size_t getLength() const {return length;}
    int prepare(){++prepared;return prepareResult;}
    size_t writeBytes(size_t offset,const void *source,size_t size){
        check(prepared==1 && !completed && offset==0,"write only while descriptor prepared");
        ++written;if(shortWrite)--size;std::memcpy(bytes,source,size);return size;
    }
    int complete(){++completed;return completeResult;}
};
int main() {
    BSSupplicantEvent event={};event.version=1;event.kind=BS_SUPPLICANT_EVENT_SCAN_FRAME;
    event.length=BS_SUPPLICANT_MAX_FRAME;
    for(size_t i=0;i<sizeof(event.data);++i)event.data[i]=static_cast<unsigned char>(i);
    check(sizeof(event)==4144 && sizeof(event)>4096,"event buffer forces IOKit out-of-line output");
    Descriptor d;
    check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event))==EventOutputResult::Copied,"maximum event copied");
    check(!std::memcmp(&event,d.bytes,sizeof(event)) && d.prepared==1 && d.completed==1,"all event bytes delivered and preparation balanced");
    d={};
    const size_t header=offsetof(BSSupplicantEvent,data);
    check(copyEventToDescriptor(d,&event,header,sizeof(event))==EventOutputResult::Copied,"small event still uses supplied out-of-line descriptor");
    check(!std::memcmp(&event,d.bytes,header) && d.completed==1,"small event output correct");
    d={};check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event)-1)==EventOutputResult::NoSpace,"advertised output too short");
    check(!d.prepared && !d.written && !d.completed,"short capacity has no descriptor operations");
    d={};d.length=sizeof(event)-1;
    check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event))==EventOutputResult::NoSpace,"actual descriptor too short");
    check(!d.prepared && !d.written && !d.completed,"short descriptor has no operations");
    d={};d.prepareResult=-1;
    check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event))==EventOutputResult::PrepareFailed,"prepare failure returned");
    check(d.prepared==1 && !d.written && !d.completed,"failed prepare must not write or complete");
    d={};d.shortWrite=true;
    check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event))==EventOutputResult::WriteFailed,"short write cannot consume event");
    check(d.prepared==1 && d.written==1 && d.completed==1,"short write still completes preparation");
    d={};d.completeResult=-1;
    check(copyEventToDescriptor(d,&event,sizeof(event),sizeof(event))==EventOutputResult::CompleteFailed,"completion failure cannot consume event");
    check(d.prepared==1 && d.written==1 && d.completed==1,"completion attempted once");
    std::printf("PASS EventOutputTests checks=%u\n",checks);
}
