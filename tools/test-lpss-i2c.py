#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and execute focused tests against the candidate's actual portable code."""
import argparse,hashlib,json,subprocess,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
TEST=r'''
#include <cassert>
#include <cstring>
#include <vector>
#include "BigSurfIdentity.hpp"
#include "BigSurfTiming.hpp"
#include "BigSurfInterrupt.hpp"
#include "BigSurfTransfer.hpp"
#include "SurfaceTouchRoute.hpp"
#include "VoodooI2CACPIResourcesParser/VoodooI2CACPIResourcesParser.hpp"
static std::vector<uint8_t> descriptor(const char* source) {
    // ACPI 6 GPIO descriptor: fixed header 23, one pin at23, source at25.
    std::vector<uint8_t> b(25 + strlen(source) + 1, 0);
    b[0]=0x8c; b[1]=b.size()-3; b[3]=1; b[5]=1; b[7]=2;
    b[14]=23; b[17]=25; b[23]=85;
    memcpy(b.data()+25,source,strlen(source)+1);return b;
}
static bool parse(std::vector<uint8_t> b, const char* expected=nullptr) {
    VoodooI2CACPIResourcesParser p;p.parseACPIResources(b.data(),0,b.size());
    if(expected){assert(p.found_gpio_interrupts);assert(!strcmp(p.gpio_interrupts.resource_source,expected));assert(p.gpio_interrupts.pin_number==85);}
    return p.found_gpio_interrupts;
}
struct GPIORegistrationMock {
    bool registered=false;
    int registrationResult=0, configurationResult=0;
    std::vector<int> calls;
    int registerInterrupt(int pin,int target,int action,int ref) {
        assert(pin==40&&target==7&&action==8&&ref==9);calls.push_back(1);
        if(registrationResult)return registrationResult;
        assert(!registered);registered=true;return 0;
    }
    int setInterruptTypeForPin(int pin,int type) {
        assert(registered&&pin==40&&type==1);calls.push_back(2);return configurationResult;
    }
    int unregisterInterrupt(int pin) {
        assert(registered&&pin==40);calls.push_back(3);registered=false;return 0;
    }
};
// DesignWare pops read commands into received bytes, asserts RX_FULL above
// RX_TL, and latches STOP from only the last command. TX_EMPTY is level-based.
static unsigned readBatches(unsigned txDepth,unsigned rxDepth,unsigned length,bool separateStop=false) {
    using namespace BigSurfI2C;
    const unsigned width=readBatchSize(txDepth,rxDepth);
    const unsigned rxThreshold=width-1;
    unsigned unsent=length,received=0,interrupts=0;
    bool stop=false;
    while(unsent) {
        const unsigned count=readBatchSize(width,unsent);
        assert(count<=txDepth&&count<=rxDepth);
        unsigned outstanding=count,buffered=0;
        for(unsigned i=0;i<count;++i) {
            const auto cmd=takeReadCommand(unsent);
            assert(cmd&DW_IC_DATA_CMD_READ);
            assert(!stop);
            stop=cmd&DW_IC_DATA_CMD_STOP;
            assert(stop==(received+i+1==length));
            ++buffered;
        }
        unsigned status=DW_IC_INTR_TX_EMPTY;
        if(buffered>rxThreshold)status|=DW_IC_INTR_RX_FULL;
        if(stop&&(!separateStop||!(status&DW_IC_INTR_RX_FULL)))status|=DW_IC_INTR_STOP_DET;
        status&=kReadBatchInterruptMask;
        assert(status&&!(status&DW_IC_INTR_TX_EMPTY));
        ++interrupts;
        outstanding-=buffered;received+=buffered;
        assert(outstanding==0);
        if(status&DW_IC_INTR_STOP_DET)
            assert(readBatchComplete(unsent,outstanding,received==length));
        else if(stop) {
            // A final full FIFO can interrupt once before STOP is latched.
            assert(separateStop&&readBatchComplete(unsent,outstanding,received==length));
            ++interrupts;
        } else {
            assert(status==DW_IC_INTR_RX_FULL);
            assert(!readBatchComplete(unsent,outstanding,received==length));
        }
    }
    assert(stop&&received==length);
    return interrupts;
}
int main() {
    // Execute the exact sequencing helper used by the live device nub.
    GPIORegistrationMock unavailable;unavailable.registrationResult=-10;
    assert(bigSurfRegisterGPIOInterrupt(&unavailable,40,1,7,8,9)==-10);
    assert(!unavailable.registered&&unavailable.calls==std::vector<int>({1}));
    GPIORegistrationMock otherOwner;otherOwner.registered=true;otherOwner.registrationResult=-30;
    assert(bigSurfRegisterGPIOInterrupt(&otherOwner,40,1,7,8,9)==-30);
    assert(otherOwner.registered&&otherOwner.calls==std::vector<int>({1}));
    GPIORegistrationMock badConfiguration;badConfiguration.configurationResult=-20;
    assert(bigSurfRegisterGPIOInterrupt(&badConfiguration,40,1,7,8,9)==-20);
    assert(!badConfiguration.registered&&badConfiguration.calls==std::vector<int>({1,2,3}));
    GPIORegistrationMock success;
    assert(bigSurfRegisterGPIOInterrupt(&success,40,1,7,8,9)==0);
    assert(success.registered&&success.calls==std::vector<int>({1,2}));

    // Literal boot-002 ACPI platform specifier: GSI108, shared level flags3.
    const uint8_t apic[]={0x6c,0,0,0,3,0,0,0};uint32_t gsi=0;
    assert(bigSurfAPICDescriptor("io-apic-0",apic,8,gsi)&&gsi==108);
    assert(SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-0",gsi,3));
    assert(!SurfaceTouchRoute::apic("TPL2","MSHW0584","io-apic-0",gsi,3));
    assert(!SurfaceTouchRoute::apic("TPL1","MSHW0585","io-apic-0",gsi,3));
    assert(!SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-1",gsi,3));
    assert(!SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-0",109,3));
    assert(!SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-0",gsi,1));
    assert(SurfaceTouchRoute::matches("TPL1","MSHW0584","\\_SB.GPI1",44,108));
    assert(!SurfaceTouchRoute::matches("TPL1","MSHW0584","\\_SB.GPI5",44,108));
    unsigned firmwareType=0;
    assert(SurfaceTouchRoute::decode(0x80100102,108,true,firmwareType)&&firmwareType==8);
    assert(!SurfaceTouchRoute::decode((1u<<20)|(1u<<8)|(1u<<23),108,true,firmwareType));
    for(unsigned n=0;n<8;++n)assert(!bigSurfAPICDescriptor("io-apic-0",apic,n,gsi));
    assert(!bigSurfAPICDescriptor("io-apic-0",apic,9,gsi));
    assert(!bigSurfAPICDescriptor(nullptr,apic,8,gsi));
    assert(!bigSurfAPICDescriptor("io-apic-0",nullptr,8,gsi));
    for(auto name:{"", "io-apic-", "io-apic-x", "gpio", "io-apic-0.bad"})assert(!bigSurfAPICDescriptor(name,apic,8,gsi));
    const uint8_t bad[]={255,255,255,255,3,0,0,0};assert(!bigSurfAPICDescriptor("io-apic-0",bad,8,gsi));
    const uint8_t high[]={0x34,0x12,0,0,3,0,0,0};assert(bigSurfAPICDescriptor("io-apic-12",high,8,gsi)&&gsi==0x1234);
    assert(bigSurfValidACPIPath("\\_SB.GPI5"));
    assert(bigSurfValidACPIPath("\\_SB.PC00.GPI5"));
    for(auto s:{"", "GPI5", "\\", "\\_SB..GPI5", "\\_SB.gpi5", "\\_SB.GPI55", "\\_SB.GPI5.", "\\_SB.5PI0"}) assert(!bigSurfValidACPIPath(s));
    // Provider order, absence, missing properties and late discovery: same predicate as callback.
    const char* providers[]={"\\_SB.PC00.GPI0",nullptr,"\\_SB.PC00.GPI5","\\_SB.PC00.GPI4"};
    int selected=-1;
    for(int i=0;i<4;++i)if(bigSurfMatchesSource("\\_SB.PC00.GPI5",providers[i])){assert(selected==-1);selected=i;}
    assert(selected==2);
    assert(!bigSurfMatchesSource("\\_SB.PC00.GPI5",nullptr));
    assert(!bigSurfMatchesSource("\\_SB.PC00.GPI5","\\_SB.PC00.GPI50"));
    assert(bigSurfSdaHold(100000,42)==4);
    assert(bigSurfSdaHold(100000,45)==5);
    char canonical[128];
    assert(bigSurfCanonicalACPIPath("\\_SB_.PC00.GPI5", canonical, sizeof(canonical)));
    assert(!strcmp(canonical,"\\_SB.PC00.GPI5"));
    assert(bigSurfCanonicalACPIPath("\\_SB_.AB__.GPI5", canonical, sizeof(canonical)));
    assert(!strcmp(canonical,"\\_SB.AB.GPI5"));
    assert(bigSurfMatchesSource("\\_SB_.PC00.GPI5","\\_SB.PC00.GPI5"));
    assert(bigSurfMatchesSource("\\_SB.PC00.AB__","\\_SB_.PC00.AB"));
    assert(!bigSurfCanonicalACPIPath("\\_SB_.GPI5", canonical, 5));
    auto b=descriptor("\\_SB.PC00.GPI5");assert(parse(b,"\\_SB.PC00.GPI5"));
    // ACPI literal SAM flags0x19 = edge, active high, shared, wake.
    auto edge=b;edge[7]=0x19;VoodooI2CACPIResourcesParser edgeHigh;
    edgeHigh.parseACPIResources(edge.data(),0,edge.size());
    assert(edgeHigh.found_gpio_interrupts&&edgeHigh.gpio_interrupts.irq_type==1&&edgeHigh.gpio_interrupts.wake_interrupt&&edgeHigh.gpio_interrupts.shared_interrupt);
    edge[7]=0x1b;VoodooI2CACPIResourcesParser low;low.parseACPIResources(edge.data(),0,edge.size());
    assert(low.found_gpio_interrupts&&low.gpio_interrupts.irq_type==2);
    for(size_t n=0;n<b.size();++n){auto t=b;t.resize(n);assert(!parse(t));}
    auto t=b;t[17]=255;assert(!parse(t));t=b;t[14]=255;assert(!parse(t));
    t=b;t.back()='X';assert(!parse(t));
    assert(!parse(descriptor("")));assert(!parse(descriptor("GPI5")));assert(!parse(descriptor("\\_SB.gpi5")));
    t=b;t.insert(t.begin(),0x22);t.insert(t.begin()+1,2,0);assert(parse(t,"\\_SB.PC00.GPI5"));
    // Independent DesignWare worked literals at100MHz:417-3,491-1,77-3,151-1.
    assert(vi2c_scl_hcnt(100000,4000,171)==414);
    assert(vi2c_scl_lcnt(100000,4700,208)==490);
    assert(vi2c_scl_hcnt(100000,600,171)==74);
    assert(vi2c_scl_lcnt(100000,1300,208)==150);
    assert(vi2c_scl_hcnt(100000,604,171)==75); // half cycle rounds up
    // #339: DesignWare results as i2c_dw_xfer_common / i2c_dw_handle_tx_abort, from the
    // controller's own error bits (IC_TX_ABRT_SOURCE, STOP_DET mid-transfer, status left set).
    using BigSurfI2C::Outcome; using BigSurfI2C::transferOutcome;
    assert(transferOutcome(0,0,0,0)==Outcome::Success);
    assert(transferOutcome(-1,0,STATUS_READ_IN_PROGRESS,0)==Outcome::MessageError);    // early STOP_DET
    assert(transferOutcome(-1,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ARB_LOST)==Outcome::MessageError);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ABRT_7B_ADDR_NOACK)==Outcome::NoAck);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ABRT_TXDATA_NOACK)==Outcome::NoAck);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ABRT_TXDATA_NOACK|DW_IC_TX_ARB_LOST)==Outcome::NoAck);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ARB_LOST)==Outcome::ArbitrationLost);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ABRT_GCALL_READ)==Outcome::GeneralCallRead);
    assert(transferOutcome(0,DW_IC_ERR_TX_ABRT,0,DW_IC_TX_ABRT_MASTER_DIS)==Outcome::Abort);
    assert(transferOutcome(0,0,STATUS_WRITE_IN_PROGRESS,0)==Outcome::Early);
    assert(readBatches(64,64,67)==2);
    assert(readBatches(32,16,67)==5);
    assert(readBatches(16,32,67)==5);
    assert(readBatches(64,64,1)==1);
    assert(readBatches(64,64,64,true)==2);
    assert(!BigSurfI2C::readBatchComplete(3,0,false));  // STOP before final commands
    assert(!BigSurfI2C::readBatchComplete(0,3,false));  // STOP before all replies
    assert(!BigSurfI2C::readBatchComplete(0,0,false));  // input cursor not drained
    assert(BigSurfI2C::kReadBatchInterruptMask&DW_IC_INTR_TX_ABRT);
}
'''
def main():
 p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path);a=p.parse_args();d=ROOT/'drivers/LPSS/I2C/Dependencies'
 with tempfile.TemporaryDirectory(prefix='bigsurf-i2c-test-') as tmp:
  source=Path(tmp)/'test.cpp';source.write_text(TEST);binary=Path(tmp)/'test'
  subprocess.run(['xcrun','clang++','-std=c++14','-fsanitize=address,undefined','-I',str(d),'-I',str(ROOT/'drivers/LPSS/GPIO'),str(source),str(d/'VoodooI2CACPIResourcesParser/VoodooI2CACPIResourcesParser.cpp'),'-o',str(binary)],check=True)
  subprocess.run([str(binary)],check=True)
  standby = Path(tmp) / 'lpss-standby'
  subprocess.run(['xcrun', 'clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror',
                  '-fsanitize=address,undefined', str(ROOT/'drivers/LPSS/tests/StandbyContextTests.cpp'),
                  '-o', str(standby)], check=True)
  subprocess.run([str(standby)], check=True)
 # Verify live nub uses property matching with retained parser identity and no broad wait.
 nub=(ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CDevice/VoodooI2CDeviceNub.cpp').read_text()
 assert 'match->setObject(gIOPropertyMatchKey, properties)' in nub
 assert 'properties->setObject("BigSurfACPIResourceSource", identity)' in nub
 assert 'withCString(gpio_resource_source)' in nub
 assert 'waitForMatchingService' not in nub
 assert 'addMatchingNotification(gIOFirstMatchNotification' in nub
 assert 'gpio_notifier->remove()' in nub
 assert 'bigSurfMatchesSource(self->gpio_resource_source' in nub
 assert 'bigSurfCanonicalACPIPath(resource_parser.gpio_interrupts.resource_source' in nub
 registration=nub[nub.index('IOReturn VoodooI2CDeviceNub::registerInterrupt'):nub.index('void VoodooI2CDeviceNub::releaseResources')]
 assert 'result=bigSurfRegisterGPIOInterrupt(gpio_controller, gpio_pin, gpio_irq,' in registration
 assert 'registerSurfaceTouchInterrupt(this,apic_route_gsi,direct_irq_level' in registration
 assert 'BigSurfGPIOAPICRoutes' not in nub and 'apic_route_pending' not in nub
 assert 'flags&2' not in nub and 'low=flags' not in nub
 assert 'if(gpio_interrupt_registered) unregisterInterrupt(0)' in nub
 assert 'setInterruptTypeForPin(' not in registration
 driver=(ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CController/VoodooI2CControllerDriver.cpp').read_text()
 pm=driver.split('IOReturn VoodooI2CControllerDriver::setPowerState(',1)[1].split('bool VoodooI2CControllerDriver::start(',1)[0]
 assert pm.index('bus_device.awake=false')<pm.index('stopI2CInterrupt()')
 assert pm.index('nub->controllerReady()')<pm.index('result=initialiseBus()')<pm.index('result=startI2CInterrupt()')<pm.index('bus_device.awake=true')
 assert 'if(result==kIOReturnSuccess) bus_device.awake=true;' in pm
 pci=(ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CController/VoodooI2CPCIController.cpp').read_text()
 resume=pci.split('IOReturn VoodooI2CPCIController::setPowerState(',1)[1].split('void VoodooI2CPCIController::skylakeLPSSResetHack()',1)[0]
 assert resume.index('mapMemory()')<resume.index('skylakeLPSSResetHack()')<resume.index('readRegister(0xfc)')<resume.index('physical_device.awake = true')
 probe=(ROOT/'drivers/LPSS/I2C/Qualification/BigSurfI2CQualification.cpp').read_text()
 assert 'clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)' in probe
 assert 'if(token!=generation)return;' in probe and 'if(token!=self->generation)return;' in probe
 result={'GPIO_registration':'PASS: production-shared helper; failed claim skips configuration, failed configuration unregisters and preserves error, success retains registration', 'PM_structure':'PASS: readiness before bus init/IRQ/awake; remap/reset/readback before PCI awake; privilege and stale completion guards (not runtime)', 'parser':'PASS: ACPI0x19 rising/0x1b falling edge literals, valid absolute source, truncated every length, malformed offsets, missing terminator, relative/invalid source, small descriptor framing','timing':'PASS: independent SS/FS and rounding literals','resource_selection':'PASS: shared exact Surface/APIC policy and firmware polarity decoder; compiled multi-provider/missing/invalid identity predicate; exact dictionary/notification wiring, no route-string or unfiltered fallback','sanitizers':'address,undefined','hardware':'not executed','fixture_sha256':hashlib.sha256(TEST.encode()).hexdigest(),'source_sha256':{str(f.relative_to(ROOT)):hashlib.sha256(f.read_bytes()).hexdigest() for f in [ROOT/'drivers/LPSS/GPIO/SurfaceTouchRoute.hpp',d/'BigSurfInterrupt.hpp',ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CDevice/VoodooI2CDeviceNub.cpp',d/'VoodooI2CACPIResourcesParser/VoodooI2CACPIResourcesParser.cpp',ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CController/VoodooI2CControllerDriver.cpp',ROOT/'drivers/LPSS/I2C/VoodooI2C/VoodooI2CController/VoodooI2CPCIController.cpp',ROOT/'drivers/LPSS/I2C/Qualification/BigSurfI2CQualification.cpp']}}
 if a.evidence:a.evidence.write_text(json.dumps(result,indent=2)+'\n')
 print(json.dumps(result,indent=2))
if __name__=='__main__':main()
