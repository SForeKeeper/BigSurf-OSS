// SPDX-License-Identifier: GPL-2.0-or-later
// Independent literal HCI and PCIe wire fixtures; no reference code is executed.
#include "RuntimeCore.hpp"
#include "FirmwareCore.hpp"
#include "PowerTransition.hpp"
#include "../../BigSurfBluetoothNative/NativeBuild.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace bigsurfbt;
static unsigned checks=0;
static void check(bool ok,const char *name) { ++checks; if (!ok) { std::fprintf(stderr,"FAIL %s\n",name); std::exit(1); } }
static void framing() {
    struct Fixture { PacketType type; bool inbound; std::vector<uint8_t> bytes; };
    const Fixture fixtures[]={
        {PacketType::Command,false,{0x03,0x0c,0x00}}, // HCI Reset
        {PacketType::Event,true,{0x0e,0x04,0x01,0x03,0x0c,0x00}},
        {PacketType::Event,true,{0x0f,0x04,0x00,0x02,0x01,0x04}},
        {PacketType::ACL,false,{0x01,0x20,0x02,0x00,0xaa,0xbb}},
        {PacketType::SCO,true,{0x01,0x00,0x01,0xaa}},
        {PacketType::ISO,true,{0x01,0x00,0x02,0xc0,0xaa,0xbb}},
    };
    for (const auto &f:fixtures) {
        check(packetLength(f.type,f.bytes.data(),f.bytes.size(),f.inbound),"literal frame");
        for (size_t n=0;n<f.bytes.size();++n) check(!packetLength(f.type,f.bytes.data(),n,f.inbound),"truncated frame");
        auto extra=f.bytes; extra.push_back(0); check(!packetLength(f.type,extra.data(),extra.size(),f.inbound),"trailing frame byte");
        if (f.inbound) {
            check(inboundLength(f.type,extra.data(),extra.size())==f.bytes.size(),"inbound trailing bytes trimmed");
            for (size_t n=0;n<f.bytes.size();++n) check(!inboundLength(f.type,f.bytes.data(),n),"inbound truncated frame");
        }
    }
    uint8_t empty[]={0,0,0,0};
    check(!packetLength(PacketType::Command,empty,3,true),"inbound command forbidden");
    check(!packetLength(PacketType::Event,empty,2,false),"outbound event forbidden");
    check(!packetLength(PacketType::ACL,nullptr,4,true),"null frame");
    check(!packetLength(PacketType(99),empty,4,true),"unknown type");
    std::vector<uint8_t> huge(4085); check(!packetLength(PacketType::ACL,huge.data(),huge.size(),true),"oversize frame");
}
static void ledgerTests() {
    Ledger l; uint16_t index=999; Pending p;
    check(!l.allocate(PacketType::ACL,7,0,100,index),"zero token");
    check(l.allocate(PacketType::Command,7,1,100,index)&&index==0,"first command");
    check(!l.allocate(PacketType::Command,7,2,100,index),"credit exhaustion");
    check(!l.complete(0x81000001,8,p)&&l.count==1,"stale generation");
    check(!l.allocate(PacketType::ACL,7,2,100,index) && l.count==1 && l.writable()==0,"one transfer in flight, as Linux send_sync");
    // Linux never faults on the raw URBD0 word; tfd_index may be index+1 (32).
    check(l.complete(32,7,p)&&p.token==1&&p.deadline==100,"out-of-range tfd_index still reclaims the oldest slot");
    check(l.commandCredits==0,"DMA does not restore HCI credits");
    check(!l.complete(0x81000001,7,p),"duplicate completion");
    const uint8_t cc[]={0x0e,4,3,3,0x0c,0}; l.observeEvent(cc,sizeof cc); check(l.commandCredits==3,"command complete credits");
    const uint8_t cs[]={0x0f,4,0,2,1,4}; l.observeEvent(cs,sizeof cs); check(l.commandCredits==2,"command status credits");
    const uint8_t bad[]={0x0f,4,0,99,1}; l.observeEvent(bad,sizeof bad); check(l.commandCredits==2,"truncated status ignored");
    check(!l.allocate(PacketType::ACL,7,1,100,index),"completed token reuse");
    l.clear();
    for (unsigned i=0;i<be201bt::TxCount+1;++i) {
        check(l.writable()==1&&l.allocate(PacketType::ACL,9,i+1,500,index)&&index==i%be201bt::TxCount,"serial slot walk");
        check(!l.allocate(PacketType::ACL,9,1000+i,500,index),"second transfer refused while one is in flight");
        check(l.complete(i%be201bt::TxCount+1,9,p)&&p.token==i+1,"in-order completion across wrap, including tfd_index 32");
    }
    check(l.allocate(PacketType::ACL,9,100,500,index)&&index==1,"wrapped slot reused");
    unsigned cancelled=0; for (const auto &s:l.slots) if(s.active) ++cancelled;
    check(cancelled==1,"pending cancellation inventory"); l.clear();
    check(l.count==0&&l.next==0&&l.commandCredits==1&&l.writable()==1,"clear reset state");
    check(!l.complete(0x81000001,9,p),"completion after clear");
    check(l.allocate(PacketType::ACL,10,1,600,index),"new generation token namespace");
    check(!l.complete(0x81000001,9,p),"old epoch after slot reuse");
}
static void commandDeadlines() {
    CommandLedger commands;Ledger dma;Pending completed;uint16_t slot=0;
    check(commands.add(0x1001,2000,1) && dma.allocate(PacketType::Command,1,1,1000,slot),"command owns independent DMA and HCI deadlines");
    check(dma.complete(0,1,completed) && !dma.count && commands.count==1,"DMA completion leaves HCI response pending");
    check(!commands.expired(1999) && commands.expired(2000),"missing HCI response expires at exact deadline after DMA reclaim");
    const uint8_t unrelated[]={0x0e,4,1,9,0x10,0};commands.observeEvent(unrelated,sizeof unrelated);
    check(commands.expired(2001),"unrelated event cannot cancel HCI timeout");
    const uint8_t complete[]={0x0e,4,1,1,0x10,0};commands.observeEvent(complete,sizeof complete);
    check(!commands.expired(UINT64_MAX),"actual response retires deadline");
    check(commands.add(0x1001,3000,2) && commands.add(0x1001,4000,3),"same opcode submissions retain distinct rollback identities");
    check(!commands.add(0x1009,5000,2) && commands.count==2,"duplicate submission token cannot alias rollback identity");
    check(commands.cancel(3) && commands.count==1 && commands.expired(3000),"failed newer submission cannot cancel older opcode deadline");
    check(!commands.cancel(0) && !commands.cancel(3),"missing or zero rollback token leaves outstanding command intact");
    commands.clear();check(!commands.expired(UINT64_MAX),"reset clears command deadlines");
    check(commands.add(0x1009,1000,4) && commands.add(0x1001,2000,5) && commands.cancel(4) &&
        commands.add(0x1001,3000,6),"new duplicate opcode reuses earlier storage hole");
    commands.observeEvent(complete,sizeof complete);
    check(commands.count==1 && !commands.expired(2000) && commands.expired(3000),"opcode response retires oldest request independent of storage index");
}
static void consumerLifetime() {
    ConsumerBinding binding; Ledger dma; CommandLedger commands;
    uint16_t slot=0; Pending completed;
    const uint64_t generation=7;
    check(binding.attach(dma,commands),"first consumer binds online");
    const uint64_t first=binding.active;
    check(!binding.attach(dma,commands),"second simultaneous consumer rejected");
    check(commands.add(0x1001,2000,1) &&
        dma.allocate(PacketType::Command,generation,1,1000,slot,first),"consumer token owns live DMA and HCI request");
    binding.detach();
    check(!binding.accepts(first) && !binding.accepts(0),"unbind invalidates callback ownership");
    check(dma.count==1 && dma.slots[slot].active && dma.slots[slot].binding==first &&
        dma.slots[slot].generation==generation && dma.next==1 && dma.lastToken==1 &&
        dma.commandCredits==0 && commands.count==1,"unbind preserves firmware-visible ring and real credits/deadlines");
    check(!binding.attach(dma,commands),"rebind cannot reuse live DMA");
    check(dma.complete(1,generation,completed) && completed.binding==first && completed.token==1,
        "unclaimed real completion still reclaims old DMA");
    check(!binding.accepts(completed.binding) && !binding.attach(dma,commands),
        "DMA completion neither delivers stale callback nor proves HCI drained");
    check(commands.expired(2000),"missing old HCI response retains real timeout fault");
    // This is the production RX order: capture destination BEFORE retiring the
    // final HCI response. Rebind can run as soon as that ledger entry disappears.
    const uint64_t oldRX=binding.active;
    const uint8_t cc[]={0x0e,4,3,1,0x10,0};
    dma.observeEvent(cc,sizeof cc); commands.observeEvent(cc,sizeof cc);
    check(binding.attach(dma,commands) && binding.active!=first,"rebind after both real completions");
    check(dma.next==1 && dma.commandCredits==3 && dma.lastToken==0,
        "rebind preserves ring cursor and hardware credits but restarts consumer tokens");
    check(!binding.accepts(completed.binding) && !binding.accepts(oldRX),
        "late old TX callback and final old HCI response never reach new consumer");
    const uint64_t second=binding.active;
    check(commands.add(0x1009,4000,1) &&
        dma.allocate(PacketType::Command,generation,1,3000,slot,second) && slot==1,
        "new consumer reuses token1 without reusing old ring entry");
    check(dma.complete(2,generation,completed) && binding.accepts(completed.binding),
        "new completion reaches only new consumer");
    const uint8_t cs[]={0x0f,4,0,2,9,0x10};
    dma.observeEvent(cs,sizeof cs); commands.observeEvent(cs,sizeof cs);
    check(!commands.count && dma.commandCredits==2,"Command Status also drains outstanding command ownership");
    // True fault/power/reset decisions remain independent of consumer lifetime.
    using be201bt::PowerWork;
    binding.detach();
    check(be201bt::choosePowerWork(true,true,true,false,false,false,State::Online)==PowerWork::None,
        "consumer absence alone leaves operational firmware online");
    check(be201bt::choosePowerWork(true,false,true,false,true,false,State::Failed)==PowerWork::Fail,
        "true transport fault still tears down");
    check(be201bt::choosePowerWork(true,false,false,false,false,false,State::Online)==PowerWork::Stop &&
        be201bt::suspendTarget(be201bt::SleepTypePowerOff)==be201bt::DxState::D3Cold,
        "explicit power off still stops and system poweroff still chooses D3cold");
    check(!be201bt::mayReleaseDma(true,false,false) && be201bt::mayReleaseDma(true,true,true),
        "removal still requires reset and mastering quiescence before DMA release");
    check(binding.attach(dma,commands),"consumer reconnects before explicit reset");
    const Pending reset={true,generation,2,0,PacketType::Command,binding.active};
    check(be201bt::choosePowerWork(true,true,true,false,false,true,State::Recovering)==PowerWork::Reset &&
        binding.accepts(reset.binding),"explicit HCI reset retains its active completion owner");
    dma.clear(); commands.clear();
    check(binding.accepts(reset.binding) && dma.next==0 && dma.commandCredits==1,
        "explicit reset can still restart rings without detaching its consumer");
    binding.detach(); binding.serial=UINT64_MAX;
    check(!binding.attach(dma,commands),"binding identity never wraps into stale ownership");
}
static void wireAndFirmware() {
    // Linux btintel_pcie.h: 38 DWORD context, 16-byte TFD/FRBD,
    // Linux checks only low16 tfd_index bounds; upper fields remain evidence.
    for(unsigned raw=0;raw<65536;++raw)
        check(be201bt::validTxCompletion(raw)==(raw<32),"all low16 completion index encodings match Linux bound");
    for(uint32_t raw:{0u,1u,31u,0x00ff001fu,0xffff0000u})
        check(be201bt::validTxCompletion(raw),"valid low16 independent of upper completion fields");
    check(sizeof(be201bt::Context)==152&&offsetof(be201bt::Context,rxDescriptors)==80,"Linux context layout");
    check(sizeof(be201bt::TransferDescriptor)==16&&sizeof(be201bt::FreeDescriptor)==16,"Linux descriptors");
    check(!be201bt::validIndex(32,32)&&be201bt::validIndex(31,32),"index bounds");
    check(!be201bt::receiveLength(5)&&be201bt::receiveLength(6)&&be201bt::receiveLength(4088)&&!be201bt::receiveLength(4089),"RX envelope bounds");
    std::vector<uint8_t> event={0x0e,0,1,5,0xfc,0,0x10,4,1,2,3,4,0x11,4,5,6,7,8,0x12,4,9,10,11,12,0x1c,1,4};
    event[1]=uint8_t(event.size()-2); be201bt::Version v;
    check(be201bt::parseVersion(event.data(),event.size(),v)&&v.cnviTop==0x04030201&&v.image==4,"version TLV literal");
    for(size_t n=0;n<event.size();++n) check(!be201bt::parseVersion(event.data(),n,v),"truncated version TLV");
    event.push_back(0x12);event.push_back(4);event.insert(event.end(),{1,2,3,4});event[1]=uint8_t(event.size()-2);
    check(!be201bt::parseVersion(event.data(),event.size(),v),"duplicate mandatory TLV");
    const uint8_t ddc[]={2,1,2,3,3,4,5}; check(be201bt::ddc(ddc,sizeof ddc),"DDC records");
    check(!be201bt::ddc(ddc,sizeof ddc-1),"truncated DDC");
    const uint8_t fragment[]={1,0xfc,1,0xaa}; check(be201bt::payloadFragment(fragment,4)==4,"aligned SFI command");
    check(be201bt::payloadFragment(fragment,3)==0,"truncated SFI command");
    uint32_t boot=0; check(!be201bt::sfi(fragment,4,boot),"short SFI rejected");
}
static void nativeBuildGuard() {
    const char target[]="Darwin Kernel Version 25.6.0: root:xnu-12377.161.15.700.19~2/RELEASE_X86_64";
    check(hasTargetKernelBuild(target,sizeof(target)),"exact Tahoe kernel build fixture");
    const char wrongXnu[]="Darwin Kernel Version 25.6.0: root:xnu-12377.161.15.700.20~2/RELEASE_X86_64";
    check(!hasTargetKernelBuild(wrongXnu,sizeof(wrongXnu)),"wrong xnu build rejected");
    const char wrongKernelRevisionTag[]="Darwin Kernel Version 25.6.0: root:xnu-12377.161.15.700.19~3/RELEASE_X86_64";
    check(!hasTargetKernelBuild(wrongKernelRevisionTag,sizeof(wrongKernelRevisionTag)),"wrong kernel revision tag rejected");
    check(!hasTargetKernelBuild(target,sizeof(target)-3),"target truncated before complete suffix");
    check(!hasTargetKernelBuild(target,1),"too-short bound rejected");
    check(!hasTargetKernelBuild(target,0),"empty bound rejected");
    check(!hasTargetKernelBuild(nullptr,sizeof(target)),"null version rejected");
    const char empty[]="";
    check(!hasTargetKernelBuild(empty,sizeof(empty)),"empty version rejected");
}
int main() { framing();ledgerTests();commandDeadlines();consumerLifetime();wireAndFirmware();nativeBuildGuard();std::printf("PASS RuntimeCoreTests checks=%u\n",checks); }
