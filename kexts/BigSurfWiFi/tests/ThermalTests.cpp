// SPDX-License-Identifier: BSD-3-Clause
#include "Thermal.hpp"
#include "SupplicantRecovery.hpp"
#include <cstdio>
#include <cstdlib>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
int main() {
    ThermalHoldoff hold;
    check(!hold.blocked(0),"initial controller is not thermally blocked");
    hold.enter(100);
    check(hold.blocked(0) && hold.blocked(5099),"backwards clock and pre-expiry are blocked");
    check(!hold.blocked(5100) && !hold.blocked(5200),"exact five-second expiry releases holdoff");
    hold.enter(6000);hold.enter(9000);check(hold.blocked(13999) && !hold.blocked(14000),"repeated event restarts full cooling interval");
    hold.enter(UINT64_MAX-10);check(hold.blocked(UINT64_MAX) && hold.blocked(0),"clock overflow cannot expire holdoff early");
    CriticalTemperature critical;uint8_t packet[12]={120,0,0x3f,1};
    check(critical.parse({packet,4},2) && critical.celsius==120 && critical.sensors==63 && critical.scheme==1,"literal CT-kill v2 wire fields");
    packet[2]=64;check(!critical.parse({packet,4},2),"reserved sensor bits reject telemetry");packet[2]=0;
    packet[3]=2;check(!critical.parse({packet,4},2),"unknown scheme rejects telemetry");packet[3]=0;
    check(critical.parse({packet,4},1),"v1 accepts reserved zero bytes");
    check(!critical.parse({packet,3},2) && !critical.parse({packet,5},2) && !critical.parse({nullptr,4},2) && !critical.parse({packet,4},3),"critical malformed sizes/null/version rejected");
    TemperatureReport temperature;put32(packet,47);put32(packet+8,255);
    check(temperature.parse({packet,12},2) && temperature.celsius==47 && temperature.threshold==255,"non-trip temperature retained");
    for(unsigned i=0;i<8;++i){put32(packet+8,i);check(temperature.parse({packet,12},2),"all documented trip indexes accepted");}
    put32(packet+8,8);check(!temperature.parse({packet,12},2),"out-of-range trip rejected");put32(packet+8,0);
    put32(packet,0xffffffff);check(!temperature.parse({packet,12},2),"negative temperature rejected");put32(packet,45);
    check(!temperature.parse({packet,8},2) && !temperature.parse({packet,12},1),"temperature shape/version checked");
    CriticalTemperatureMailbox mailbox;uint8_t output[4]={};size_t length=99;
    check(!mailbox.observe(TemperatureNotification,{packet,12}) && !mailbox.take(output,length),"ordinary temperature is not a critical fault");
    check(mailbox.observe(CriticalTemperatureNotification,{packet,4}) && mailbox.observe(CriticalTemperatureNotification,{nullptr,0}),"critical mailbox accepts event independently of ordinary queue capacity");
    check(mailbox.take(output,length) && length==4 && output[0]==45 && !mailbox.take(output,length),"first critical event copied and consumed once");
    check(mailbox.consumeFault() && !mailbox.consumeFault(),"taking callback bytes cannot acknowledge the controller fault");
    check(mailbox.observe(CriticalTemperatureNotification,{packet,12}) && mailbox.take(output,length) && !length,"malformed critical event still delivered for shutdown");
    mailbox.observe(CriticalTemperatureNotification,{packet,4});mailbox.reset();check(!mailbox.take(output,length),"reset clears old-epoch mailbox");
    check(mailbox.consumeFault() && !mailbox.consumeFault(),"DMA reset preserves critical latch until controller consumes it once");
    ThermalHoldoff restarted;
    mailbox.observe(CriticalTemperatureNotification,{packet,4});mailbox.reset();
    if(mailbox.consumeFault())restarted.enter(1000);
    check(restarted.blocked(5999) && !restarted.blocked(6000),"synchronous restart after reset cannot bypass cooling interval");
    RecoveryBudget budget;BSSupplicantRecovery event={};
    for(unsigned i=1;i<=3;++i)check(budget.begin(Error::Thermal,i,5000*i,event) && event.reason==BS_SUPPLICANT_RECOVERY_THERMAL && event.attempt==i,"thermal uses shared bounded recovery budget");
    check(!budget.begin(Error::Thermal,4,20000,event) && budget.exhausted(),"fourth critical event latches terminal recovery budget");
    SupplicantChannel channel;int owner=0;channel.bind(&owner);event={channel.generation(),BS_SUPPLICANT_RECOVERY_THERMAL,1};
    channel.advance();channel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0);
    check(!publishRecoveryEpoch(channel,event,false),"thermal transition still requires DMA shutdown proof");
    check(publishRecoveryEpoch(channel,event,true),"thermal recovery carries new epoch after DMA stop");
    check(ThermalHoldoff::DurationMs==1000*BS_SUPPLICANT_THERMAL_HOLDOFF_SECONDS,"kernel and service minimum cooling intervals agree");
    std::printf("PASS ThermalTests checks=%u\n",checks);
}
