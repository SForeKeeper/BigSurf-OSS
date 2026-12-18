// SPDX-License-Identifier: BSD-3-Clause
// Linux v7.3 c03c1a14507dfaf8b856c2608f9ac216021fc222 wire oracle.
// No Linux headers are included or executed.
#include "Protocol.hpp"
#include "Wire.hpp"
#include "FirmwareImage.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include <sys/errno.h>
using namespace bigsurf;
static unsigned checks=0;
static void check(bool ok,const char *name) {++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);}}
static void protocols() {
    auto normal=wireCommand({0,0x6a}), legacy=wireCommand({0,2}), group=wireCommand({3,8});
    check(normal.group==1&&normal.opcode==0x6a,"long group normalization");
    check(legacy.group==0&&legacy.opcode==2,"legacy command id");check(group.group==3,"explicit group");
    const uint8_t versions[]={0x6a,1,3,99,1,0,99,8,8,3,4,7};
    CommandVersions v{versions,3};
    check(v.command({0,0x6a})==3,"version lookup normalized");
    check(v.notification({0,1})==8&&v.notification({1,1})==99,"notification group preserved");
    check(v.command({3,8})==4&&v.notification({3,8})==7,"explicit versions");
    check(v.command({0,1},5)==5&&v.command({8,8},6)==6,"unsupported fallback");
    uint8_t dst[16]={};const uint8_t data[]={0xaa,0xbb};
    check(encodeCommand(dst,sizeof dst,{1,0x6a},3,0xfe,{data,2}),"encode wide command");
    const uint8_t literal[]={0x6a,1,0xfe,0,2,0,0,3,0xaa,0xbb};
    check(!std::memcmp(dst,literal,sizeof literal),"explicit version header literal");
    check(encodeRuntimeCommand(dst,sizeof dst,{1,0x6a},0xfe,{data,2}) && dst[7]==0,"Linux WIDE_ID header version is zero despite PHY payload version 3");
    check(!encodeCommand(dst,9,{1,1},1,0,{data,2}),"short destination");
    check(!encodeCommand(dst,16,{1,1},1,256,{data,2}),"queue bits forbidden");
    check(!encodeCommand(dst,16,{1,1},1,0,{nullptr,1}),"null payload");
    check(!encodeCommand(dst,16,{1,1},1,0,{data,65536}),"oversize payload");
    uint8_t tfd[256];check(encodeTfd(tfd,0x0807060504030201ULL,20,0x1817161514131211ULL,100),"two TFH TBs");
    const uint8_t tfh[]={2,0,20,0,1,2,3,4,5,6,7,8,100,0,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18};
    check(!std::memcmp(tfd,tfh,sizeof tfh),"Linux TFH fixture");
    for(size_t i=sizeof tfh;i<sizeof tfd;++i)check(tfd[i]==0,"TFH unused bytes zero");
    check(!encodeTfd(tfd,1,21,2,1)&&!encodeTfd(tfd,1,20,2,4093),"TFH bounds");
}
static void ledgers() {
    CommandLedger l;uint16_t s=999;
    check(l.reserve({1,2},s)==Error::None&&s==0,"command reserve");l.release(s);
    check(l.slots[0].pending,"timeout release retains DMA ownership");
    check(!l.complete(0,{1,2},2,Error::None),"stale command epoch");
    check(!l.complete(0,{1,3},1,Error::None)&&!l.complete(256,{1,2},1,Error::None),"wrong opcode or queue");
    check(l.complete(0,{1,2},1,Error::Firmware),"command complete");
    check(!l.complete(0,{1,2},1,Error::None),"duplicate command complete");
    check(l.slots[0].error==Error::Firmware,"firmware error preserved");l.release(0);
    {CommandLedger g;uint16_t q=0;
     check(g.reserve({1,0x6a},q)==Error::None&&g.complete(q,{0,0x6a},1,Error::None),"legacy reply with group 0 completes a LONG_GROUP command");
     check(g.reserve({2,0x03},q)==Error::None&&!g.complete(q,{0,0x03},1,Error::None)&&!g.complete(q,{1,0x03},1,Error::None),"non-legacy group still has to match");}
    for(unsigned i=1;i<256;++i)check(l.reserve({1,2},s)==Error::None&&s==i,"command sequence traversal");
    check(l.reserve({1,2},s)==Error::None&&s==0,"command wrap released slot");
    check(l.reserve({1,2},s)==Error::Busy,"command occupied slot");
    l.reset();check(l.generation==2&&l.write==0&&!l.slots[0].pending,"reset generation ownership");
    check(l.reserve({1,2},s)==Error::None&&!l.complete(s,{1,2},1,Error::None),"old generation after reuse");
    TxLedger t;t.initialize(65534);unsigned n=0;
    for(unsigned i=0;i<255;++i)check(t.reserve(s)&&s==uint16_t(65534+i),"TX sequence wrap");
    check(!t.reserve(s),"TX reserved empty entry");
    check(!t.reclaim(65534,n)&&!t.reclaim(254,n),"TX duplicate or beyond pending");
    check(t.reclaim(0,n)&&n==2&&t.pending==253,"TX cumulative wrapped completion");
    check(!t.reclaim(65535,n),"TX stale out of order completion");
    check(t.reclaim(253,n)&&n==253&&t.pending==0,"TX cumulative end");
    check(!t.reclaim(253,n),"TX duplicate completion");t.initialize(7);check(t.pending==0&&t.read==7&&t.write==7,"TX reset");
}
static void remediationRegressions() {
    // SCAN18 bit 30 is a literal per-band wire oracle from Linux fw/api/scan.h.
    check(scanChannelBandFlag(1)==0x40000000U,"channel 1 is 2.4GHz");
    check(scanChannelBandFlag(14)==0x40000000U,"channel 14 is 2.4GHz");
    check(scanChannelBandFlag(36)==0,"channel 36 is 5GHz");
    check(scanChannelBandFlag(181)==0,"channel 181 is 5GHz");

    CommandLedger ledger;
    uint16_t sequence=0xffff;
    ledger.write=254; ledger.producer=253;
    const uint16_t expectedSequence[]={254,255,0,1};
    const uint16_t expectedProducer[]={254,255,256,257};
    for(unsigned i=0;i<4;++i) {
        check(ledger.reserve({1,2},sequence)==Error::None,"reserve across descriptor wrap");
        check(sequence==expectedSequence[i],"descriptor/header remains 8-bit");
        check(ledger.producer==expectedProducer[i],"producer advances independently through 257");
        check(ledger.complete(sequence,{1,2},ledger.generation,Error::None),"complete wrapped command");
        ledger.release(sequence);
    }
    ledger.write=254; ledger.producer=65534;
    const uint16_t expectedDoorbells[]={65535,0,1,2};
    for(unsigned i=0;i<4;++i) {
        check(ledger.reserve({1,2},sequence)==Error::None,"reserve across producer wrap");
        check(sequence==expectedSequence[i],"wrapped producer does not widen descriptor sequence");
        check(ledger.producer==expectedDoorbells[i],"16-bit producer wraps at 65536");
        check(ledger.complete(sequence,{1,2},ledger.generation,Error::None),"complete producer-wrapped command");
        ledger.release(sequence);
    }

    ledger.reset();
    for(unsigned i=0;i<CommandLedger::Count;++i) {
        check(ledger.reserve({1,2},sequence)==Error::None,"fill command ledger");
        check(ledger.complete(sequence,{1,2},ledger.generation,Error::None),"complete full ledger slot");
        // Keep ownership pending until every slot has been visited.
    }
    check(ledger.reserve({1,2},sequence)==Error::Busy,"full command ledger refuses reserve");
    ledger.reset();
    check(ledger.write==0&&ledger.producer==0&&!ledger.slots[0].pending&&!ledger.slots[255].pending,
          "reset clears full ring ownership and both indices");

    check(configurationAccepted(0,ENETRESET),"WPA config accepts ordinary success");
    check(configurationAccepted(ENETRESET,ENETRESET),"WPA config accepts Darwin ENETRESET");
    check(!configurationAccepted(EINVAL,ENETRESET),"WPA config rejects unrelated Darwin errno");
}
static void layouts() {
    // Literal Linux LINK_CONFIG ADD: identity only, no MODIFY mask or radio
    // parameters before a PHY is bound. Check every byte including reserved.
    const uint8_t linkAddress[6]={2,3,4,5,6,7};
    const auto add=wire::addLink(linkAddress,0,0,0);
    uint8_t expectedLink[208]={};expectedLink[0]=1;expectedLink[12]=0xff;
    std::memcpy(expectedLink+16,linkAddress,6);
    check(!std::memcmp(&add,expectedLink,sizeof(add)),"inactive link ADD matches Linux identity-only payload");
    // Literal SESSION_PROTECTION_NOTIFICATION v3: link, status, start, conf.
    uint8_t session[]={0,0,0,0,1,0,0,0,1,0,0,0,0,0,0,0};
    check(sessionEvent({session,sizeof session},0)==SessionEvent::Started,"session start");
    for(size_t n=0;n<sizeof session;++n)
        check(sessionEvent({session,n},0)==SessionEvent::Malformed,"truncated session event");
    {uint8_t longer[24]={};std::memcpy(longer,session,sizeof session);
     check(sessionEvent({longer,sizeof longer},0)==SessionEvent::Started,"session event accepts appended firmware fields");}
    // Literal SCAN_COMPLETE_UMAC v1: uid 2, status at byte 6.
    uint8_t scan[16]={2,0,0,0,0,0,1,0};
    check(scanCompletion({scan,sizeof scan},2)==ScanCompletion::Completed,"scan completed");
    check(scanCompletion({scan,sizeof scan},1)==ScanCompletion::Ignore,"stale scan UID ignored");
    for(size_t n=0;n<sizeof scan;++n)check(scanCompletion({scan,n},2)==ScanCompletion::Ignore,"short scan completion dropped");
    check(scanCompletion({nullptr,16},2)==ScanCompletion::Ignore,"null scan completion");
    {uint8_t longer[20]={};std::memcpy(longer,scan,sizeof scan);
     check(scanCompletion({longer,sizeof longer},2)==ScanCompletion::Completed,"scan completion accepts appended fields");}
    for(unsigned status=0;status<256;++status) {
        scan[6]=static_cast<uint8_t>(status);
        check(scanCompletion({scan,sizeof scan},2)==(status==1?ScanCompletion::Completed:ScanCompletion::Aborted),
              "every non-completed status ends the scan as aborted, never a firmware fault");
    }
    check(sessionEvent({nullptr,16},0)==SessionEvent::Malformed,"null session event");
    check(sessionEvent({session,16},1)==SessionEvent::Unrelated,"other link session");
    session[12]=1;check(sessionEvent({session,16},0)==SessionEvent::Unrelated,"other protection purpose");session[12]=0;
    session[8]=0;check(sessionEvent({session,16},0)==SessionEvent::Ended,"session end");
    session[4]=0;check(sessionEvent({session,16},0)==SessionEvent::Rejected,"firmware rejects protection");
    session[4]=2;check(sessionEvent({session,16},0)==SessionEvent::Malformed,"invalid session status");
    session[4]=1;session[8]=2;check(sessionEvent({session,16},0)==SessionEvent::Malformed,"invalid session start");
    check(sizeof(wire::SessionProtection)==24 && offsetof(wire::SessionProtection,durationTu)==12,"session command wire layout");
    // Manually derived packed field offsets from fw/api phy-ctxt/mac-cfg/txq/scan.
    check(sizeof(wire::PhyContext)==32&&offsetof(wire::PhyContext,lmac)==16&&offsetof(wire::PhyContext,puncture)==22,"PHY_CONTEXT6 Linux offsets");
    check(sizeof(wire::MacConfiguration)==56&&offsetof(wire::MacConfiguration,address)==12&&offsetof(wire::MacConfiguration,filters)==20&&offsetof(wire::MacConfiguration,nicNotAck)==32,"MAC_CONFIG4 Linux offsets");
    check(sizeof(wire::QueueConfiguration)==36&&offsetof(wire::QueueConfiguration,byteCounts)==20&&offsetof(wire::QueueConfiguration,tfds)==28,"QUEUE_CONFIG3 Linux offsets");
    check(sizeof(wire::ScanRequest)==1948&&offsetof(wire::ScanRequest,channels)==48,"SCAN18 Linux offsets");
    uint8_t nvm[]={0,0,0,0,0,0,0,0,0x34,0x12,0,0,3,0,0,0,1,0,0,0,1,0,0,0,1,0,0,0,0x78,0x56,0x34,0x12};
    wire::Nvm parsed;check(parsed.parse({nvm,sizeof nvm})&&parsed.sku==0x1234&&parsed.count==1&&parsed.channels[0]==0x12345678&&parsed.lar,"NVM5 literal");
    for(size_t i=0;i<sizeof nvm;++i)check(!parsed.parse({nvm,i}),"NVM truncation");
    nvm[12]=4;check(!parsed.parse({nvm,sizeof nvm}),"NVM invalid chain mask");nvm[12]=3;nvm[24]=116;check(!parsed.parse({nvm,sizeof nvm}),"NVM channel bound");
}
static void firmware(const char *path) {
    std::ifstream in(path,std::ios::binary);check(bool(in),"pinned firmware opened");
    std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)),{});be201::Image out;
    check(be201::inspect(f.data(),f.size(),out)==be201::Result::Valid&&out.core==107&&out.commands>0&&out.sections>0&&out.imlLength>0,"actual pinned c107 parser");
    check(out.limits.stations==15 && out.limits.links==4 && out.limits.beacons==1 && out.limits.multicastKeys==5,"pinned c107 resource limits");
    check(out.antenna.tas && out.antenna.ppagAcpi==5 && out.antenna.ppagUefi==5,
          "c107 TAS capability and PPAG BIOS revision ceilings");
    // Firmware variants can independently lower a source's revision ceiling
    // and omit TAS. Read both changes through the production TLV inspector.
    auto variant = f;
    for (size_t pos = 88; pos < variant.size();) {
        const auto type = u32(variant.data()+pos), len = u32(variant.data()+pos+4);
        auto *data = variant.data()+pos+8;
        if (type==73) for (unsigned i=0; i<len; i+=4) {
            if (data[i]==7 && data[i+1]==4) { data[i+2]=2; data[i+3]=4; }
        }
        if (type==30 && u32(data)==1) put32(data+4,u32(data+4) & ~(1U<<21));
        pos += 8 + ((len+3U) & ~3U);
    }
    be201::Image alternate;
    check(be201::inspect(variant.data(),variant.size(),alternate)==be201::Result::Valid &&
          !alternate.antenna.tas && alternate.antenna.ppagAcpi==2 && alternate.antenna.ppagUefi==4,
          "firmware selects each PPAG ceiling and independently gates TAS");
    // Literal pinned c107 calibration oracle: Linux selects TLV74 for Intel BZ.
    // The standalone PNVM has the same SKU, but version 0x752be616 and a shorter
    // second payload; matching the SKU alone cannot establish compatibility.
    check(out.pnvmLength==295956 && out.pnvmOffset<=f.size()-out.pnvmLength,"c107 embedded PNVM bounds and size");
    const auto pnvmOffset=out.pnvmOffset,pnvmLength=out.pnvmLength;
    const auto *embedded=f.data()+pnvmOffset;
    const uint32_t surfaceSku[]={0x61121,0,0};be201::PnvmSelection surface;
    check(be201::selectPnvm(embedded,pnvmLength,surfaceSku,0x46,0x112,surface)==be201::Result::Valid && surface.chunks==2,"Surface SKU selected from embedded PNVM");
    uint32_t pnvmVersion=0;std::vector<size_t> payloadSizes;
    for(size_t pos=surface.begin;pos<surface.end;) {
        const auto type=u32(embedded+pos),length=u32(embedded+pos+4);pos+=8;
        if(type==62 && length==4)pnvmVersion=u32(embedded+pos);
        if(type==19 && u32(embedded+pos)!=0xddddeeee)payloadSizes.push_back(length-4);
        pos+=(length+3U)&~3U;
    }
    check(pnvmVersion==0x7d912a89,"embedded PNVM version matches c107, not the standalone file");
    check(payloadSizes==std::vector<size_t>({1656,27820}),"embedded Surface calibration payload lengths");
    auto noPnvm=f;put32(noPnvm.data()+pnvmOffset-8,0);
    check(be201::inspect(noPnvm.data(),noPnvm.size(),out)==be201::Result::MissingBootData,"runtime c107 cannot silently fall back to external PNVM");
    auto duplicate=f;duplicate.insert(duplicate.end(),f.begin()+pnvmOffset-8,f.begin()+pnvmOffset+pnvmLength);
    check(be201::inspect(duplicate.data(),duplicate.size(),out)==be201::Result::Malformed,"duplicate embedded PNVM rejected");
    auto empty=f;put32(empty.data()+pnvmOffset-4,0);
    check(be201::inspect(empty.data(),empty.size(),out)==be201::Result::Malformed,"empty embedded PNVM rejected");
    check(be201::inspect(f.data(),pnvmOffset+pnvmLength-1,out)==be201::Result::Truncated,"truncated embedded PNVM rejected");
    unsigned contracts=0;bool missedBeaconContract=false,criticalContract=false,temperatureContract=false;
    bool ctdpContract=false,sarContract=false,geographicContract=false,sgomContract=false;
    for(size_t pos=88;pos+8<=f.size();) {
        const auto type=u32(f.data()+pos),length=u32(f.data()+pos+4);pos+=8;
        if(type==48)for(size_t j=pos;j<pos+length;j+=4) {
            const auto expected=runtimeCommandVersion({f[j+1],f[j]});
            if(f[j]==MissedBeaconsNotification.opcode && f[j+1]==MissedBeaconsNotification.group)
                missedBeaconContract=f[j+3]==5;
            if(f[j]==CriticalTemperatureNotification.opcode && f[j+1]==CriticalTemperatureNotification.group)
                criticalContract=f[j+3]==2;
            if(f[j]==TemperatureNotification.opcode && f[j+1]==TemperatureNotification.group)
                temperatureContract=f[j+3]==2;
            if(f[j]==CtdpConfiguration.opcode && f[j+1]==CtdpConfiguration.group)ctdpContract=f[j+2]==1;
            if(f[j]==ReduceTxPower.opcode && f[j+1]==wireCommand(ReduceTxPower).group)sarContract=f[j+2]==11;
            if(f[j]==GeographicSar.opcode && f[j+1]==GeographicSar.group)geographicContract=f[j+2]==6;
            if(f[j]==SarOffsetMapping.opcode && f[j+1]==SarOffsetMapping.group) {
                const CommandVersions advertised{f.data()+pos,length/4};
                sgomContract=f[j+2]==2 && advertised.supportsRuntimeCommand(SarOffsetMapping,99);
            }
            if(expected!=99){check(f[j+2]==expected,"production layout matches pinned firmware command version");++contracts;}
        }
        pos+=(length+3U)&~3U;
    }
    check(contracts>=13,"required runtime command contracts present in c107");
    check(missedBeaconContract,"c107 MLD missed-beacon notification is exact v5");
    check(criticalContract && temperatureContract,"c107 thermal notifications use exact v2 layouts");
    check(ctdpContract && sarContract && geographicContract,"c107 provides exact cTDP v1, SAR v11 and geographic v6 commands");
    check(sgomContract,"transport admits the advertised c107 SAR offset mapping v2");
    const CommandVersions missing{};
    check(!missing.supportsRuntimeCommand(SarOffsetMapping,99) && missing.supportsRuntimeCommand(SarOffsetMapping,2),
          "MLD SGOM can be submitted with its fixed layout when firmware omits the version TLV");
    check(runtimeCommandVersion({0,0x6a})==runtimeCommandVersion({1,0x6a}),"version contract normalizes command group");
    const size_t sizes[]={0,4,87,89,f.size()-1};
    for(auto n:sizes)check(be201::inspect(f.data(),n,out)!=be201::Result::Valid,"firmware truncated boundary");
    auto corrupt=f;corrupt[4]=0;check(be201::inspect(corrupt.data(),corrupt.size(),out)==be201::Result::Header,"firmware magic corruption");
    // PNVM TLVs: SKU64, HW58, SEC_RT19, literal LE header/data.
    const uint8_t pnvm[]={64,0,0,0,12,0,0,0,1,0,0,0,2,0,0,0,3,0,0,0,
        58,0,0,0,4,0,0,0,0x34,0x12,0x78,0x56,
        19,0,0,0,5,0,0,0,0,0,0,0,0xaa,0,0,0};
    const uint32_t sku[]={1,2,3};be201::PnvmSelection selection;
    check(be201::selectPnvm(pnvm,sizeof pnvm,sku,0x1234,0x5678,selection)==be201::Result::Valid&&selection.chunks==1&&selection.end==sizeof pnvm,"PNVM literal selection");
    check(be201::selectPnvm(pnvm,sizeof pnvm,sku,0x1234,0x9999,selection)==be201::Result::MissingBootData,"PNVM hardware mismatch");
    check(be201::selectPnvm(pnvm,sizeof pnvm-1,sku,0x1234,0x5678,selection)==be201::Result::Truncated,"PNVM padding truncation");
    // Literal ALIVE8: status at0, flags at2, SKU at116; fw/api/alive.h.
    std::vector<uint8_t> alive(152);alive[0]=0xfe;alive[1]=0xca;alive[2]=3;alive[116]=0x12;be201::Alive a;
    check(be201::parseAlive(alive.data(),alive.size(),8,a)&&a.flags==3&&a.sku[0]==0x12,"ALIVE8 fixture");
    check(!be201::parseAlive(alive.data(),151,8,a)&&!be201::parseAlive(alive.data(),152,7,a),"ALIVE version length mismatch");
}
int main(int argc,char **argv){check(argc==2,"firmware argument");protocols();ledgers();remediationRegressions();layouts();firmware(argv[1]);std::printf("PASS WiFiCoreTests checks=%u\n",checks);}
