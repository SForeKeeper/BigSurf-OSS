// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantChannel.hpp"
#include <cstdio>
#include <cstdlib>
using namespace bigsurf;
static unsigned checks=0;
static void check(bool ok,const char *name){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);}}
int main() {
    SupplicantChannel channel;int a=0,b=0;
    const auto initial=channel.generation();
    check(!channel.bind(nullptr),"null owner rejected");
    check(channel.bind(&a)&&channel.generation()>initial,"exclusive bind advances epoch");
    check(!channel.bind(&b),"second owner denied");
    BSSupplicantRequest request={BS_SUPPLICANT_ABI_VERSION,sizeof(BSSupplicantRequest),channel.generation()};
    check(channel.accepts(&a,request),"owner current request accepted");
    check(!channel.accepts(&b,request),"foreign owner denied");
    request.version++;check(!channel.accepts(&a,request),"unknown protocol denied");request.version--;
    request.size--;check(!channel.accepts(&a,request),"short ABI denied");request.size++;
    uint8_t frame[]={0x80,0,0,0};
    check(!channel.push(2,nullptr,1),"invalid frame pointer rejected");
    check(!channel.push(2,frame,4097),"oversized frame rejected before read");
    for(unsigned i=0;i<32;++i)check(channel.push(2,frame,4,5180,i),"bounded enqueue");
    check(!channel.push(2,frame,4),"overflow rejected without overwrite");
    uint64_t sequence=0;
    for(unsigned i=0;i<32;++i){
        const auto *event=channel.front();
        check(event && event->flags==i && event->sequence>sequence && event->generation==request.generation &&
            event->frequency==5180 && event->data[0]==0x80 && event->length==4,"FIFO metadata and payload retained");
        sequence=event->sequence;channel.pop();
    }
    check(!channel.front() && channel.queued()==0,"queue drains");
    for(unsigned i=0;i<100;++i){check(channel.push(2,frame,4),"queue wraps");channel.pop();}
    check(channel.push(2,frame,4),"pending before reset");
    check(channel.advance() && !channel.front(),"reset drops previous epoch events");
    check(!channel.accepts(&a,request),"stale request denied after reset");
    request.generation=channel.generation();check(channel.accepts(&a,request),"lease survives reset with fresh epoch");
    channel.unbind(&b);check(channel.owns(&a),"foreign close cannot release lease");
    channel.unbind(&a);check(!channel.bound() && !channel.accepts(&a,request),"owner close invalidates lease");
    check(!channel.push(2,frame,4),"no events for absent consumer");
    check(channel.bind(&b) && !channel.accepts(&b,request),"replacement owner cannot reuse epoch");
    // kit102 startup: a scan before the owner drains fills only the
    // droppable share; SCAN_DONE and the current association's EAPOL fit.
    {
        SupplicantChannel c;int o=0;check(c.bind(&o),"fresh owner");
        unsigned offered=0;while(c.offer(BS_SUPPLICANT_EVENT_SCAN_FRAME,frame,4))++offered;
        check(offered==SupplicantChannel::Capacity-SupplicantChannel::Reserve && c.queued()==24,"scan frames stop at the reserve");
        check(c.dropped(BS_SUPPLICANT_EVENT_SCAN_FRAME)==1,"refused scan frame counted");
        for(int i=0;i<5;++i)c.offer(BS_SUPPLICANT_EVENT_MGMT_RX,frame,4);
        check(c.dropped(BS_SUPPLICANT_EVENT_MGMT_RX)==5 && c.queued()==24,"unrelated management also droppable and counted");
        check(c.push(BS_SUPPLICANT_EVENT_SCAN_DONE,nullptr,0),"SCAN_DONE always fits behind a full scan");
        for(unsigned i=0;i<7;++i)check(c.push(BS_SUPPLICANT_EVENT_EAPOL_RX,frame,4),"EAPOL uses the reserve");
        check(c.queued()==32 && !c.push(BS_SUPPLICANT_EVENT_EAPOL_RX,frame,4) && c.dropped(BS_SUPPLICANT_EVENT_EAPOL_RX)==1,
              "a full queue refuses and counts EAPOL without overwriting");
        check(!c.dropped(BS_SUPPLICANT_EVENT_SCAN_DONE) && !c.dropped(99),"per-kind counters, bounded kind index");
        c.pop();check(!c.offer(BS_SUPPLICANT_EVENT_SCAN_FRAME,frame,4) && c.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0),
              "drained slot goes to a priority event, not a scan frame");
        SupplicantChannel unbound;check(!unbound.offer(2,frame,4) && !unbound.dropped(2),"no counting without a consumer");
    }
    std::printf("PASS SupplicantChannelTests checks=%u\n",checks);
}
