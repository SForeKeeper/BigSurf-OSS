// SPDX-License-Identifier: BSD-3-Clause
// Firmware start after a kernel panic left the BE201 running: the bounded
// whole-sequence retry (Linux mld/mld.c:430), the failed-start register
// capture and iwl_pcie_prepare_card_hw, against a BZ register model.
#include "FirmwareImage.hpp"
#include "FirmwareStart.hpp"
#include "DmaStop.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>
using namespace be201;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}

// BZ CSR block. `stale`: firmware state a previous kernel left behind; a ROM
// start then raises SW_ERR_BZ (MSI-X HW cause bit 5) before ALIVE. Only the
// stop sequence clears it: SW reset after the bus-master stop (Linux
// iwl_pcie_gen2_apm_stop: stop_master, then sw_reset). The SW reset inside
// resetAndActivate, with the master running, leaves it.
struct Device {
    std::map<uint32_t,uint32_t> regs,prph;
    // `bit25AtAlive`: a healthy start raises bit 25 in CSR_INT and the MSI-X HW
    // cause after the clear and goes ALIVE a millisecond later (Surface run R4:
    // both 0x02000000, IML_RESP 1, no error ids). `swErrAtStart`: the firmware
    // fails, SW_ERR_BZ (bit 5) in both registers, no ALIVE.
    bool bit25AtAlive=false,swErrAtStart=false,aliveDue=false;
    bool stale=false,gone=false,goneAfterStop=false,stopAcks=true,ownNeedsWake=false,masterStopped=false,pciMaster=true;
    unsigned reads=0,writes=0,romStarts=0,resets=0;uint64_t delayed=0;uint32_t prphAddress=0;
    uint32_t read(uint32_t reg) {
        ++reads;if(gone)return UINT32_MAX;
        if(reg==0x24) {
            uint32_t v=regs[0x24];
            if(v&(1U<<21))v|=1U<<20;
            if(masterStopped && stopAcks)v|=1U<<28;
            return v;
        }
        if(reg==0x450)return prph[prphAddress];
        return regs[reg];
    }
    void write(uint32_t reg,uint32_t value) {
        ++writes;if(gone)return;
        switch(reg) {
        case 0: {
            uint32_t v=value;
            if(ownNeedsWake && !((value&0x08000000U) && (regs[0x250]&0x80000000U)))v&=~0x00400000U;
            regs[0]=v;break;
        }
        case 8: case 0x2808: regs[reg]&=~value;break;
        case 0x448: prphAddress=value&0xffffff;break;
        case 0x24:
            if(value&(1U<<31)) {
                ++resets;if(masterStopped)stale=false;
                regs[0x24]=0;masterStopped=false;regs[0]&=~0x00400000U;break;
            }
            if(value&(1U<<29))masterStopped=true;
            if((value&(1U<<7)) && !(regs[0x24]&(1U<<7))) {
                ++romStarts;
                if(stale)regs[0x2808]|=1U<<5;
                else if(swErrAtStart){regs[8]|=1U<<5;regs[0x2808]|=1U<<5;}
                else if(bit25AtAlive){regs[8]|=1U<<25;regs[0x2808]|=1U<<25;aliveDue=true;}
                else {regs[8]|=1;regs[0x2808]|=1;}
            }
            regs[0x24]=value&~((1U<<29)|(1U<<28)|(1U<<20));break;
        default: regs[reg]=value;
        }
    }
    void delay(unsigned us){delayed+=us;if(aliveDue){aliveDue=false;regs[8]|=1;regs[0x2808]|=1;}}
    void disablePciMaster(){pciMaster=false;}
    uint16_t pciCommand(){return gone?UINT16_MAX:pciMaster?6:2;}
};

// One attempt as bootFirmware runs it: reset and activate, ROM start, poll
// the causes, and on a failure capture the registers once per start.
struct Start {
    Device &dev;StartFailureRegisters capture;unsigned boots=0,stops=0,captures=0;bool captured=false;
    explicit Start(Device &device):dev(device){}
    bool boot() {
        ++boots;
        if(resetAndActivate(dev)!=ResetResult::Ready)return false;
        dev.write(8,UINT32_MAX);dev.write(0x2808,UINT32_MAX);  // FirmwareBoot.cpp clears both before ROM start
        dev.write(0x24,dev.read(0x24)|(1U<<7));
        for(unsigned polls=0;polls<3000;++polls) {
            const uint32_t cause=dev.read(8),hw=dev.read(0x2808);
            if(cause==UINT32_MAX || hw==UINT32_MAX)break;
            if(firmwareStartError(cause,hw))break;
            if((cause|hw)&1)return true;
            dev.delay(1000);
        }
        if(!captured){captured=true;++captures;captureStartFailure(dev,boots,capture);}
        return false;
    }
    bool stop(){++stops;const bool safe=bigsurf::stopBzDma(dev,true,true).safe();if(dev.goneAfterStop)dev.gone=true;dev.pciMaster=true;return safe;}
    bool present(){return dev.pciCommand()!=UINT16_MAX;}
};

static void ordinaryBoot() {
    Device dev;Start start{dev};StartCounters counters;
    check(startWithRetry(start,counters),"a clean device starts");
    check(counters.attempts==1 && counters.retries==0 && start.boots==1 && start.stops==0 && !start.captured,
          "ordinary boot: one attempt, no stop, nothing captured");
    // Budget: prepare (3) and the two-pass reset/activate stay bounded.
    check(dev.romStarts==1 && dev.reads+dev.writes<=32,"one ROM start, reset/activate, ROM start and one poll within 32 accesses");
}
static void leftRunningRecovers() {
    Device dev;dev.stale=true;dev.prph[0xd038c4]=0x00300002;dev.prph[0xd038c0]=0x1;
    Start start{dev};StartCounters counters;
    check(startWithRetry(start,counters),"second attempt starts after the stop resets the device");
    check(counters.attempts==2 && counters.retries==1 && start.boots==2 && start.stops==1 && dev.romStarts==2,
          "recovered start: attempts 2, retries 1, one stop between the boots");
    check(start.captures==1 && start.capture.attempt==1 && start.capture.periphery,"first failed attempt captured once");
    check((start.capture.msixHwCause&(1U<<5)) && start.capture.sbCpu2==0x00300002 && start.capture.sbCpu1==1 &&
          (start.capture.gpControl&(1U<<7)),"capture holds the unacknowledged SW_ERR_BZ, IML/ROM status and ROM start");
}
static void permanentFailure() {
    Device dev;dev.stale=true;dev.stopAcks=true;
    // A stop that cannot clear the fault: the model's reset never sees a stopped master.
    struct Stuck:Start {using Start::Start;bool stop(){++stops;bigsurf::stopBzDma(dev,true,true);dev.stale=true;dev.pciMaster=true;return true;}};
    Stuck start{dev};StartCounters counters;
    check(!startWithRetry(start,counters),"a device that never reaches ALIVE fails the start");
    check(counters.attempts==firmwareLoadAttempts && counters.retries==firmwareLoadAttempts-1 && start.boots==3 && start.stops==3,
          "bounded: three attempts, each followed by a stop");
    check(start.captures==1,"one capture per start");
    const unsigned retries=counters.retries;Device clean;Start again{clean};
    check(startWithRetry(again,counters) && counters.attempts==1 && counters.retries==retries,"retries accumulate, attempts are per start");
}
static void stopNotAcknowledged() {
    Device dev;dev.stale=true;dev.stopAcks=false;Start start{dev};StartCounters counters;
    check(!startWithRetry(start,counters) && start.boots==1 && start.stops==1 && counters.retries==0,
          "no retry while DMA stop is unacknowledged");
}
static void deviceGone() {
    Device dev;dev.stale=true;dev.goneAfterStop=true;Start start{dev};StartCounters counters;
    check(!startWithRetry(start,counters) && start.boots==1 && counters.retries==0,"no retry once the device left the bus");
}
static void captureBudget() {
    Device dev;dev.regs[0x24]=1U<<7;StartFailureRegisters r;
    captureStartFailure(dev,1,r);
    // 7 CSR reads, grab 1R+1W+1R, 6 periphery reads (W+R), release 1R+1W.
    check(dev.reads+dev.writes==24 && r.periphery && !(dev.regs[0x24]&(1U<<21)),"capture: 24 accesses, MAC access released");
    Device gone;gone.gone=true;captureStartFailure(gone,2,r);
    check(gone.reads+gone.writes==7 && !r.periphery && r.gpControl==UINT32_MAX,"capture of an all-ones device: CSR reads only");
}
// MSI mode: CSR_INT SW_ERR is bit 25 (Linux CSR_INT_BIT_SW_ERR); bit 5 is
// SW_ERR_BZ only in the MSI-X HW cause register.
static void errorBits() {
    check(firmwareStartError(1U<<5,0) && firmwareStartError(1U<<29,0),"CSR_INT SW_ERR_BZ (5) and HW_ERR (29) end the wait");
    check(firmwareStartError(0,1U<<5) && firmwareStartError(0,1U<<29),"MSI-X HW cause SW_ERR_BZ (5) and HW_ERR (29) end the wait");
    check(!firmwareStartError(1U<<25,1U<<25) && !firmwareStartError(1,1),"bit 25 (pre-BZ SW_ERR) and ALIVE are not errors on BZ");
}
// Run R4: bit 25 in both registers at the first poll after the clear, ALIVE
// at the next; kext -114 stopped there with boot-firmware-error 3 times.
static void bit25BeforeAlive() {
    Device dev;dev.bit25AtAlive=true;Start start{dev};StartCounters counters;
    check(startWithRetry(start,counters) && counters.attempts==1 && counters.retries==0 && !start.captured,
          "bit 25 then ALIVE: one attempt, nothing captured");
    check(dev.regs[8]==((1U<<25)|1) && !dev.aliveDue,"bit 25 raised before ALIVE, both pending at the end");
}
// A cause latched before the start is cleared with it, as Linux clears CSR_INT
// before nic_init (trans-gen2.c:525,558).
static void latchedBeforeClear() {
    Device dev;dev.regs[8]=(1U<<25)|(1U<<5);dev.regs[0x2808]=1U<<5;Start start{dev};StartCounters counters;
    check(startWithRetry(start,counters) && counters.attempts==1,"bits latched before the clear do not end the start");
}
// A real firmware error raised after the clear still ends every attempt.
static void errorAfterClear() {
    Device dev;dev.swErrAtStart=true;Start start{dev};StartCounters counters;
    check(!startWithRetry(start,counters) && counters.attempts==3 && start.captures==1 && start.capture.interrupt==(1U<<5),
          "SW_ERR_BZ after the clear: 3 attempts, captured once with CSR_INT bit 5");
}
static void prepareCard() {
    Device ready;check(prepareCardHw(ready) && ready.reads+ready.writes==3,"ready card: 1R+1W+1R");
    Device wake;wake.ownNeedsWake=true;
    check(prepareCardHw(wake) && (wake.regs[0x250]&0x80000000U) && (wake.regs[0]&0x08000000U),
          "PCI_OWN_SET after link PM disable and WAKE_ME, as iwl_pcie_prepare_card_hw");
    struct Never:Device {uint32_t read(uint32_t reg){uint32_t v=Device::read(reg);return reg==0?v&~0x00400000U:v;}} never;
    check(!prepareCardHw(never) && never.delayed<=2200000,"never ready: false within ten bounded rounds");
    Device gone;gone.gone=true;check(!prepareCardHw(gone) && gone.reads==1,"all-ones card: one read");
}
int main() {
    ordinaryBoot();leftRunningRecovers();permanentFailure();stopNotAcknowledged();deviceGone();captureBudget();prepareCard();errorBits();bit25BeforeAlive();latchedBeforeClear();errorAfterClear();
    std::printf("PASS FirmwareStartTests checks=%u\n",checks);
}
