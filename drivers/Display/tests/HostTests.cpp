// SPDX-License-Identifier: MIT
// Offline component tests. Models implement wire/register semantics, not PHY reality.
#include "../DisplayCore.hpp"
#include "../LunarNative.hpp"
#include "../InheritedPlane.hpp"
#include "../InheritedPower.hpp"
#include "../InheritedFeatures.hpp"
#include "../InheritedTiming.hpp"
#include "../InheritedWatermarks.hpp"
#include "../GlobalDdb.hpp"
#include "../LunarBandwidth.hpp"
#include "../FlipQueuePause.hpp"
#include "../DisplayIo.hpp"
#include "../DisplayCoreOwner.hpp"
#include "../InheritedC10Owner.hpp"
#include "../InheritedResources.hpp"
#include "../InheritedPolicy.hpp"
#include "../InheritedScanout.hpp"
#include "../InheritedProbe.hpp"
#include "../TakeoverFallback.hpp"
#include "../InitialRamScanout.hpp"
#include "../DisplayProbe.hpp"
#include <type_traits>
#include <sys/mman.h>
#include "../../GPU/GpuRegisters.hpp"
#include "../LinearWatermarks.hpp"
#include "../LinearPrefill.hpp"
#include "../LunarClocks.hpp"
#include "../RamHandoff.hpp"
#include "HandoffPorts.hpp"
#include "../RamAperture.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
using namespace BigSurfDisplay;
using Bytes = std::vector<uint8_t>;
static unsigned passed = 0, failed = 0;
static void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }
#define CHECK(...) require(bool((__VA_ARGS__)), #__VA_ARGS__)
#define IS(call, expected) CHECK((call) == Status::expected)
static void test(const std::string &name, const std::function<void()> &body) {
    try { body(); ++passed; std::printf("{\"case\":\"%s\",\"verdict\":\"PASS\"}\n", name.c_str()); }
    catch (const std::exception &error) {
        ++failed;
        // Assertion text is controlled source text, escaped by avoiding JSON string data.
        std::fprintf(stderr, "%s: %s\n", name.c_str(), error.what());
        std::printf("{\"case\":\"%s\",\"verdict\":\"FAIL\"}\n", name.c_str());
    }
    std::fflush(stdout); // Preserve every completed verdict if a later case times out.
}
struct Event { char kind; uint32_t address, value; };
struct Trace {
    std::vector<Event> events;
    void push(char kind, uint32_t address, uint32_t value) { events.push_back({kind,address,value}); }
    size_t writes(uint32_t address) const {
        return std::count_if(events.begin(), events.end(), [=](Event e) { return e.kind=='W' && e.address==address; });
    }
    size_t reads(uint32_t address) const {
        return std::count_if(events.begin(), events.end(), [=](Event e) { return e.kind=='R' && e.address==address; });
    }
    std::vector<uint32_t> values(uint32_t address) const {
        std::vector<uint32_t> result;
        for (auto e: events) if (e.kind=='W' && e.address==address) result.push_back(e.value);
        return result;
    }
};
struct Clock : Delay {
    Trace *trace; uint64_t elapsed=0; std::vector<uint32_t> waits;
    explicit Clock(Trace *t=nullptr):trace(t) {}
    uint64_t nowUs() override {return elapsed;}
    void sleepUs(uint32_t value) override {
        elapsed+=value; waits.push_back(value); if (trace) trace->push('D',0,value);
    }
};
struct Memory : Registers {
    Trace trace; std::map<uint32_t,uint32_t> data;
    unsigned operations=0, failAt=0; bool permanent=false;
    std::function<uint32_t(uint32_t,uint32_t)> onRead;
    std::function<void(uint32_t,uint32_t)> onWrite;
    bool fault() { ++operations; return failAt && (permanent ? operations>=failAt : operations==failAt); }
    Status read32(uint32_t address, uint32_t &value) override {
        if (fault()) { trace.push('E',address,0); return Status::IO; }
        value=data[address]; if(onRead) value=onRead(address,value);
        trace.push('R',address,value); return Status::Ok;
    }
    Status write32(uint32_t address, uint32_t value) override {
        if (fault()) { trace.push('E',address,value); return Status::IO; }
        trace.push('W',address,value); data[address]=value;
        if(onWrite) onWrite(address,value); return Status::Ok;
    }
};
static Mode panelMode() { return {2880,1920,3000,1975,2928,2960,1925,1930,355500000,true,false}; }
static void checksum(Bytes &edid, size_t block = 0) {
    unsigned sum = 0;
    for (size_t i = block * 128; i < block * 128 + 127; ++i) sum += edid[i];
    edid[block * 128 + 127] = uint8_t(-sum);
}
static Bytes panelEdid() {
    Bytes result(128);
    const uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    std::copy(header, header + 8, result.begin());
    result[18] = 1; result[19] = 4;
    const uint8_t dtd[] = {0xde,0x8a,0x40,0x78,0xb0,0x80,0x37,0x70,0x30,0x20,0x55,0,0,0,0,0,0,0x1a};
    std::copy(dtd, dtd + 18, result.begin() + 54);
    checksum(result);
    return result;
}
static void arithmeticTests() {
    test("math.add_edges",[]{uint64_t out=7; CHECK(add(UINT64_MAX,0,out)&&out==UINT64_MAX); CHECK(!add(UINT64_MAX,1,out)); CHECK(add(0,0,out)&&!out);});
    test("math.multiply_edges",[]{uint64_t out=7; CHECK(multiply(UINT64_MAX,0,out)&&!out); CHECK(multiply(UINT64_MAX,1,out)&&out==UINT64_MAX); CHECK(!multiply(UINT64_MAX,2,out));});
    test("ranges.half_open_empty_overflow",[]{CHECK(contains({10,10},{10,10}));CHECK(!contains({10,10},{20,1}));CHECK(!contains({10,10},{10,0}));CHECK(!overlaps({10,10},{20,1}));CHECK(overlaps({10,11},{20,1}));CHECK(overlaps({UINT64_MAX,2},{0,1}));CHECK(!contains({UINT64_MAX,2},{UINT64_MAX,1}));});
    const ConsoleVideo valid{0x2000800001ULL,12288,2880,1920,32,1,0,0,0};
    test("console.above4g_physical_flag",[=]{Scanout out{};IS(normalizeConsoleVideo(valid,out),Ok);CHECK(out.base==0x2000800000ULL&&out.length==23592960&&out.rowBytes==12288&&out.format==PixelFormat::XRGB8888);});
    for(unsigned variant=0;variant<12;++variant) test("console.reject_variant_"+std::to_string(variant),[=]{
        ConsoleVideo v=valid;Status expected=Status::Unsupported;
        switch(variant){case 0:v.rotation=1;break;case 1:v.depth=24;break;case 2:v.display=0;break;case 3:v.display=2;break;case 4:v.base|=2;break;case 5:v.width=UINT64_MAX;break;case 6:v.base=UINT64_MAX-2;v.offset=8;expected=Status::Overflow;break;case 7:v.rowBytes=UINT64_MAX;expected=Status::Overflow;break;case 8:v.length=100;expected=Status::Invalid;break;case 9:v.length=100;v.offset=101;expected=Status::Invalid;break;case 10:v.width=0;expected=Status::Invalid;break;case 11:v.height=0;expected=Status::Invalid;break;}
        Scanout out{};CHECK(normalizeConsoleVideo(v,out)==expected);
    });
    for(unsigned variant=0;variant<12;++variant)test("scanout.bounds_variant_"+std::to_string(variant),[=]{
        Scanout s{0x2000800000ULL,23592960,12288,2880,1920,32,PixelFormat::XRGB8888};
        Range aperture{0x2000000000ULL,0x10000000},mmio{0x100000000ULL,0x1000000};Status expected=Status::Invalid;
        switch(variant){case 0:expected=Status::Ok;break;case 1:s.length--;break;case 2:s.rowBytes=11516;break;case 3:s.base++;break;case 4:s.rowBytes++;break;case 5:s.depth=24;break;case 6:s.format=PixelFormat::Unknown;break;case 7:aperture={s.base,s.length-1};break;case 8:mmio={s.base+s.length-1,1};break;case 9:aperture={s.base,s.length};expected=Status::Ok;break;case 10:s.rowBytes=uint64_t(UINT32_MAX)+1;break;case 11:s.base=UINT64_MAX-3;break;}
        CHECK(validateScanout(s,aperture,mmio)==expected);
    });
    test("ranges.page_round_overflow",[]{uint64_t padded;CHECK(!add(UINT64_MAX-4094,4095,padded));CHECK(add(23592960,4095,padded));CHECK((padded&~4095ULL)==23592960);});
}
static void edidTests() {
    test("edid.literal_panel_dtd",[]{auto e=panelEdid();Mode m{};IS(parseEdidDetailedTiming(e.data(),e.size(),0,m),Ok);CHECK(m.width==2880&&m.height==1920&&m.hTotal==3000&&m.vTotal==1975&&m.hSyncStart==2928&&m.hSyncEnd==2960&&m.vSyncStart==1925&&m.vSyncEnd==1930&&m.pixelClockHz==355500000&&m.hPositive&&!m.vPositive);uint32_t hz;IS(refreshMilliHz(m,hz),Ok);CHECK(hz==60000);});
    for(unsigned variant=0;variant<11;++variant)test("edid.reject_variant_"+std::to_string(variant),[=]{auto e=panelEdid();Status expected=Status::Unsupported;unsigned index=0;switch(variant){case 0:e[0]=1;expected=Status::Protocol;break;case 1:e[20]++;expected=Status::Protocol;break;case 2:e[18]=2;checksum(e);break;case 3:e[19]=5;checksum(e);break;case 4:e[126]=1;checksum(e);break;case 5:e[71]|=0x80;checksum(e);break;case 6:e[71]&=~0x18;checksum(e);break;case 7:e[54]=e[55]=0;checksum(e);break;case 8:index=4;expected=Status::Invalid;break;case 9:e.resize(127);expected=Status::Invalid;break;case 10:e[63]=0;checksum(e);expected=Status::Invalid;break;}Mode m{};CHECK(parseEdidDetailedTiming(e.data(),e.size(),index,m)==expected);});
    test("edid.extension_checksum",[]{auto e=panelEdid();e.resize(256);e[126]=1;checksum(e);e[128]=0x70;checksum(e,1);IS(validateEdid(e.data(),e.size()),Ok);e[140]++;IS(validateEdid(e.data(),e.size()),Protocol);});
    test("mode.clock_overflow_and_order",[]{auto m=panelMode();m.pixelClockHz=UINT64_MAX;uint32_t hz;IS(refreshMilliHz(m,hz),Overflow);m=panelMode();m.hSyncStart=m.width-1;IS(validateMode(m),Invalid);});
}
struct Lease : C10MessageLease {
    Status portStatus=Status::Ok;
    mutable unsigned portChecks=0;
    Status c10MessageReady(C10Port)const override{++portChecks;return portStatus;}
};
struct Message {unsigned lane,command,address,value;};
// Register encodings independently taken from intel_cx0_phy_regs.h at the pin.
// Writes to response are W1C; read ACKs, pending and reset are hardware actions.
struct NativeModel : Memory {
    uint32_t base,ddi;std::map<std::pair<unsigned,unsigned>,uint8_t> phy;
    std::vector<Message> messages;unsigned resets=0,badReplies=0,delayReads=0;
    bool noSoc=false,noRef=false,noPll=false,noReset=false,noUpdate=false,noD2D=false,noResponse=false;
    uint32_t nextAck=4;std::map<uint32_t,unsigned> countdown;
    explicit NativeModel(unsigned port=0):base(port?0x16fc00:0x16fa00),ddi(port?0x64100:0x64000){
        data[base]=1U<<24;data[base+0x58]=0x40000000;data[base+0x5c]=0x20000000;
        onWrite=[this](uint32_t a,uint32_t v){
            for(unsigned lane=0;lane<2;++lane){
                uint32_t msg=base+0x40+lane*4,response=base+0x48+lane*4;
                if(a==response){data[a]=0;return;} // only ready/error bits are relevant to subsequent transactions
                if(a!=msg)continue;
                if(v==0x8000){++resets;data[a]=noReset?v:0;return;}
                CHECK(v&0x80000000);unsigned command=(v>>27)&15,address=v&0xfff,value=(v>>16)&255;
                CHECK(command>=1&&command<=3);CHECK(!(data[response]&0x80008000));
                messages.push_back({lane,command,address,value});data[a]=delayReads?v:0;countdown[a]=delayReads;
                if(command==3)value=phy[{lane,address}];else phy[{lane,address}]=uint8_t(value);
                uint32_t ack=command==3?4:5;
                if(badReplies){--badReplies;ack=7;}
                data[response]=noResponse?0:((command==1)?0:0x80000000|(ack<<27)|(value<<16));
                return;
            }
            if(a==base+4){
                data[a]=(v&~0x33000000U)|((v>>2)&0x30000000U);
                if(noReset)data[a]&=~0x30000000U;
                if(noUpdate)data[a]|=v&0x03000000U;
            }
            if(a==base+0x60){data[a]=v&~0x55000000U;if(!noRef)data[a]|=(v&0x22000000U)>>1;if(!noPll)data[a]|=(v&0x88000000U)>>1;}
            if(a==ddi && !noD2D && (v&0x20000000))data[a]|=0x10000000;
        };
        onRead=[this](uint32_t a,uint32_t v){if(countdown[a]){--countdown[a];if(!countdown[a])data[a]=v&~0x80000000U;}if(a==base&&noSoc)v&=~(1U<<24);return v;};
    }
    uint8_t value(unsigned lane,unsigned address)const{auto found=phy.find({lane,address});return found==phy.end()?0:found->second;}
};
static C10MessageProfile profile(unsigned port=0,bool reversal=false){return {true,port?C10Port::B:C10Port::A,reversal,38400};}
// Test-owned literal tables, transcribed independently from the pinned reference.
static const uint32_t pllRates[]={162000,216000,243000,270000,324000,432000,540000,675000,810000};
static const uint8_t pllBytes[][20]={
 {180,0,48,1,38,12,152,70,1,1,0,0,192,0,0,2,132,79,229,35},
 {4,0,162,1,51,16,117,179,1,1,0,0,0,0,0,2,133,15,230,35},
 {52,0,218,1,57,18,227,233,1,1,0,0,32,0,0,2,133,143,230,35},
 {244,0,248,0,32,10,41,16,1,1,0,0,160,0,0,1,132,79,229,35},
 {180,0,48,1,38,12,152,70,1,1,0,0,192,0,0,1,133,79,230,35},
 {4,0,162,1,51,16,117,179,1,1,0,0,0,0,0,1,133,15,230,35},
 {244,0,248,0,32,10,41,16,1,1,0,0,160,0,0,0,132,79,229,35},
 {180,0,62,1,168,12,51,84,1,1,0,0,200,0,0,0,133,143,230,35},
 {52,0,132,1,48,15,61,152,1,1,0,0,240,0,0,0,132,15,229,35}
};
struct ReadLease : C10MessageLease {
    Status result=Status::Ok;mutable unsigned checks=0;unsigned revokeAt=0;
    Status c10MessageReady(C10Port)const override {
        ++checks;return revokeAt && checks>=revokeAt?Status::Ownership:result;
    }
};
static void activeClockFixture(NativeModel &r,unsigned rate,bool ssc,unsigned lanes,bool reversal) {
    r.data[r.base]=0x01000000|(reversal?0x10000:0);
    r.data[r.base+4]=0x00220020;
    r.data[r.base+0x60]=(reversal?0x0f008500:0xf0008400)|(ssc?1:0);
    r.data[r.ddi]=0xb0000000|((lanes-1)<<1);
    for(unsigned i=0;i<20;++i)r.phy[{0,0xc00+i}]=!ssc&&i>=4&&i<=8?0:pllBytes[rate][i];
    r.phy[{0,0xc20}]=0x21;r.phy[{0,0xc30}]=0x10;r.phy[{0,0xc70}]=2;
    for(unsigned tx=0;tx<4;++tx) {
        bool enabled=reversal?tx>=4-lanes:tx<lanes;
        r.phy[{tx/2,0x402+(tx%2)*0x200}]=enabled?0:0x40;
    }
}
static void c10ReadoutTests() {
    test("c10read.all_table_frequencies_ports_lanes_and_reversal",[]{
        for(unsigned port=0;port<2;++port)for(unsigned rate=0;rate<9;++rate)
        for(bool ssc:{false,true})for(unsigned lanes:{1U,2U,4U})for(bool reversal:{false,true}) {
            NativeModel r(port);ReadLease lease;Clock delay;activeClockFixture(r,rate,ssc,lanes,reversal);
            C10ActiveClock out;IS(readActiveC10Clock(r,delay,lease,profile(port,reversal),out),Ok);
            CHECK(out.pll.rateKHz==pllRates[rate] && out.pll.ssc==ssc && out.lanes==lanes && out.laneReversal==reversal);
            CHECK(out.port==(port?C10Port::B:C10Port::A));
            for(auto e:r.trace.events)if(e.kind=='W') {
                CHECK(e.address==r.base+0x58 || e.address==r.base+0x5c ||
                      e.address==r.base+0x40 || e.address==r.base+0x44 ||
                      e.address==r.base+0x48 || e.address==r.base+0x4c);
            }
            unsigned writes=0;
            for(auto m:r.messages)if(m.command!=3) {
                ++writes;CHECK(m.command==2 && m.lane==0 && m.address==0xc70 && m.value==6);
            }
            CHECK(writes==1 && r.value(0,0xc70)==6);
        }
    });
    test("c10read.fractional_decode_limits_and_transactional_output",[]{
        C10PllState state{};state.common=0x21;state.tx=0x10;state.pll[0]=0x10;
        state.pll[9]=3;state.pll[12]=0x80;state.pll[13]=1;
        uint32_t rate=7;bool ssc=true;
        IS(decodeC10DpPll(state,rate,ssc),Ok);CHECK(rate==63360 && !ssc);
        state.pll[15]=7;IS(decodeC10DpPll(state,rate,ssc),Ok);CHECK(rate==495);
        for(unsigned invalid=0;invalid<5;++invalid) {
            auto bad=state;rate=7;ssc=true;Status expected=Status::Invalid;
            if(invalid==0)bad.pll[9]=0;
            if(invalid==1)bad.pll[13]=3;
            if(invalid==2){bad.pll[15]|=8;expected=Status::Unsupported;}
            if(invalid==3){bad.common=0;expected=Status::Unsupported;}
            if(invalid==4){bad.tx=0;expected=Status::Unsupported;}
            CHECK(decodeC10DpPll(bad,rate,ssc)==expected);CHECK(rate==7 && ssc);
        }
        state.pll[0]=0;state.pll[9]=0;state.pll[13]=255;
        IS(decodeC10DpPll(state,rate,ssc),Ok);CHECK(rate==480); // fractional bytes ignored
    });
    test("c10read.pending_vdr_commit_never_replayed",[]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        r.phy[{0,0xc70}]=3;C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),Busy);CHECK(out.pll.rateKHz==7);
        for(auto m:r.messages)CHECK(m.command==3);
    });
    struct InvalidPort {uint32_t offset,value;Status result;};
    const InvalidPort invalid[]={
        {0,0,Status::NotReady},{0,0x01010000,Status::Ownership},
        {4,0x80000000,Status::Busy},{4,0x10000000,Status::Busy},{4,0x01000000,Status::Busy},
        {0x60,0x70008400,Status::NotReady},{0x60,0xf0000400,Status::Unsupported},
        {0x60,0xf0008500,Status::Unsupported},{0x60,0xf0048400,Status::Unsupported},
        {0x60,0xf0008402,Status::Unsupported}};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)test("c10read.invalid_port_"+std::to_string(i),[=]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        r.data[r.base+invalid[i].offset]=invalid[i].value;C10ActiveClock out;out.pll.rateKHz=7;
        CHECK(readActiveC10Clock(r,delay,lease,profile(),out)==invalid[i].result);
        CHECK(out.pll.rateKHz==7 && r.messages.empty());
        for(auto e:r.trace.events)CHECK(e.kind=='R');
    });
    test("c10read.invalid_ddi_and_ssc_disagreement",[]{
        for(unsigned i=0;i<5;++i) {
            NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
            Status expected=Status::NotReady;
            if(i==0)r.data[r.ddi]&=~0x80000000U;
            if(i==1)r.data[r.base]|=0x80;
            if(i==2){r.data[r.ddi]=0x80000004;expected=Status::Unsupported;}
            if(i==3){r.data[r.base+0x60]|=1;expected=Status::Ownership;}
            if(i==4){r.phy[{1,0x602}]=0x40;expected=Status::Ownership;}
            C10ActiveClock out;out.pll.rateKHz=7;
            CHECK(readActiveC10Clock(r,delay,lease,profile(),out)==expected);CHECK(out.pll.rateKHz==7);
        }
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,true,4,false);
        C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),Ok);CHECK(out.pll.ssc && out.pll.rateKHz!=7);
    });
    for(unsigned byte=0;byte<22;++byte)test("c10read.changed_phy_byte_"+std::to_string(byte),[=]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        const auto address=byte<20?0xc00+byte:byte==20?0xc20:0xc30;unsigned reads=0;
        auto write=r.onWrite;
        r.onWrite=[&](uint32_t a,uint32_t v){
            if(a==r.base+0x40 && ((v>>27)&15)==3 && (v&0xfff)==address && ++reads==2)
                r.phy[{0,address}]^=0x80;
            write(a,v);
        };
        C10ActiveClock out;out.pll.rateKHz=7;
        const auto status=readActiveC10Clock(r,delay,lease,profile(),out);
        CHECK(status!=Status::Ok && out.pll.rateKHz==7);
    });
    for(unsigned reg=0;reg<4;++reg)test("c10read.changed_mmio_"+std::to_string(reg),[=]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        const uint32_t addresses[]={r.base,r.base+4,r.base+0x60,r.ddi};unsigned reads=0;
        auto read=r.onRead;
        r.onRead=[&](uint32_t a,uint32_t v){auto result=read(a,v);return a==addresses[reg] && ++reads>=3?result^0x100000:result;};
        C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),Busy);CHECK(out.pll.rateKHz==7);
    });
    unsigned operations=0,checks=0;
    test("c10read.inaccessible_mmio_and_wire_timeout",[]{
        for(unsigned reg=0;reg<4;++reg) {
            NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
            const uint32_t addresses[]={r.base,r.base+4,r.base+0x60,r.ddi};
            r.data[addresses[reg]]=0xffffffff;C10ActiveClock out;out.pll.rateKHz=7;
            IS(readActiveC10Clock(r,delay,lease,profile(),out),IO);CHECK(out.pll.rateKHz==7 && r.messages.empty());
        }
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        r.noResponse=true;C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),Timeout);
        CHECK(out.pll.rateKHz==7 && delay.elapsed==3000 && r.messages.size()==3);
        for(auto m:r.messages)CHECK(m.command==3);
    });
    {NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);C10ActiveClock out;
     IS(readActiveC10Clock(r,delay,lease,profile(),out),Ok);operations=r.operations;checks=lease.checks;}
    for(unsigned point=1;point<=operations;++point)test("c10read.persistent_io_failure_"+std::to_string(point),[=]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        r.failAt=point;r.permanent=true;C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),IO);CHECK(out.pll.rateKHz==7);
        for(auto m:r.messages)if(m.command!=3)CHECK(m.address==0xc70 && m.value==6);
    });
    for(unsigned point=1;point<=checks;++point)test("c10read.lease_loss_"+std::to_string(point),[=]{
        NativeModel r;ReadLease lease;Clock delay;activeClockFixture(r,6,false,4,false);
        lease.revokeAt=point;C10ActiveClock out;out.pll.rateKHz=7;
        IS(readActiveC10Clock(r,delay,lease,profile(),out),Ownership);CHECK(out.pll.rateKHz==7);
    });
}
struct DemandModel : Memory {
    unsigned requests=0,remaining=0,completeAfter=2;bool stuck=false;
    DemandModel(){onWrite=[this](uint32_t a,uint32_t v){if(a==0x45234&&(v&0x80000000)){++requests;remaining=completeAfter;}};onRead=[this](uint32_t a,uint32_t v){if(a==0x45234&&(v&0x80000000)&&!stuck&&remaining){if(!--remaining){data[a]=v&~0x80000000;return data[a];}}return v;};}
};
static PmDemandParams demand(){return {0x1234,5,0,2,3,4,5,654,540,6};}
struct CoreLease : DisplayCoreLease {
    Status status=Status::Ok;
    Status displayReady() const override {return status;}
};
static void demandTests(){
    test("pmdemand.core_only_lease_fresh_ack_of_inherited_parameters",[]{
        DemandModel r;Clock delay;PmDemand pm(r,delay,true);
        r.data[0x45230]=0x1234d0bc;r.data[0x45234]=0x28ea1ced;
        // Exact requested words, including unrelated reserved bits, predate us.
        IS(pm.post(demand()),Ok);CHECK(r.requests==0);
        IS(pm.post(demand(),true),Ok);CHECK(r.requests==1 && delay.elapsed==10);
        CHECK(r.data[0x45230]==0x1234d0bc && r.data[0x45234]==0x28ea1ced);
        CHECK(r.trace.writes(0x45230)==0 && r.trace.writes(0x45234)==1);
        IS(pm.pre(demand(),demand(),true),Ok);CHECK(r.requests==2);
        PmDemandParams observed{};IS(pm.read(observed),Ok);CHECK(observed.qclkBandwidth==0x1234);
    });
    for(unsigned point=1;point<=8;++point)test("pmdemand.fresh_ack_failure_retry_"+std::to_string(point),[=]{
        DemandModel r;Clock delay;PmDemand pm(r,delay,true);
        r.data[0x45230]=0x1234d0bc;r.data[0x45234]=0x28ea1ced;r.failAt=point;
        IS(pm.post(demand(),true),IO);r.failAt=0;PmDemandParams observed{};
        const auto requests=r.requests;
        if(point>=5) {
            auto before=r.operations;IS(pm.read(observed),NotReady);CHECK(r.operations==before);
            // No force flag needed on retry: uncertain request remains dirty.
            IS(pm.post(demand()),Ok);CHECK(r.requests==requests+1);
        } else {
            IS(pm.read(observed),Ok);IS(pm.post(demand(),true),Ok);CHECK(r.requests==requests+1);
        }
        IS(pm.read(observed),Ok);CHECK(observed.qclkBandwidth==0x1234 && observed.phys==4);
        CHECK(r.data[0x45230]==0x1234d0bc && r.data[0x45234]==0x28ea1ced);
    });
    test("pmdemand.fresh_equal_request_must_complete",[]{
        DemandModel r;Clock delay;PmDemand pm(r,delay,true);
        r.data[0x45230]=0x1234d0bc;r.data[0x45234]=0x28ea1ced;r.stuck=true;
        IS(pm.post(demand(),true),Timeout);CHECK(r.requests==1 && delay.elapsed==10000);
        PmDemandParams observed{};IS(pm.read(observed),NotReady);
        r.stuck=false;IS(pm.post(demand()),Ok);CHECK(r.requests==2);IS(pm.read(observed),Ok);
    });
    test("pmdemand.literal_fields_and_reserved_decode",[]{uint32_t a,b;auto p=demand();p.qclkIndex=9;IS(encodePmDemand(p,a,b),Ok);CHECK(a==0x123459b4&&b==0x28e21c65);PmDemandParams out{};IS(decodePmDemand(a|0x8008,b|0x80080088,out),Ok);CHECK(out.qclkBandwidth==0x1234&&out.voltageIndex==5&&out.qclkIndex==9&&out.pipes==2&&out.dbufs==3&&out.phys==4&&out.plls==5&&out.cdclkMHz==654&&out.ddiMHz==540&&out.scalers==6);});
    for(unsigned field=0;field<10;++field)test("pmdemand.field_overflow_"+std::to_string(field),[=]{auto p=demand();uint32_t *fields[]={&p.qclkBandwidth,&p.voltageIndex,&p.qclkIndex,&p.pipes,&p.dbufs,&p.phys,&p.plls,&p.cdclkMHz,&p.ddiMHz,&p.scalers};const uint32_t limits[]={65535,7,15,3,3,7,7,2047,2047,7};*fields[field]=limits[field]+1;uint32_t a=0,b=0;IS(encodePmDemand(p,a,b),Overflow);});
    test("pmdemand.pre_max_post_and_reserved_bits",[]{DemandModel r;Clock c;PmDemand pm(r,c,true);r.data[0x45230]=0x8008;r.data[0x45234]=0x80088;auto old=demand(),next=old;old.qclkIndex=9;old.qclkBandwidth=0x2000;old.cdclkMHz=700;next.pipes=1;next.phys=5;IS(pm.pre(old,next),Ok);CHECK(r.data[0x45230]==0x2000d9bd&&r.data[0x45234]==0x2bca1cedU);IS(pm.post(next),Ok);CHECK(r.data[0x45230]==0x1234d07d&&r.data[0x45234]==0x28ea1ced);CHECK(r.requests==2&&c.elapsed==20);});
    test("pmdemand.dbuf_preserves_other_fields",[]{DemandModel r;Clock c;PmDemand pm(r,c,true);r.data[0x45230]=0x12345984;r.data[0x45234]=0x28e21c65;IS(pm.programDbufs(3),Ok);CHECK(r.data[0x45230]==0x123459b4&&r.data[0x45234]==0x28e21c65&&r.requests==1);IS(pm.programDbufs(4),Overflow);});
    test("pmdemand.noop_and_new_qclk_policy",[]{DemandModel r;Clock c;PmDemand pm(r,c,true);auto p=demand();IS(pm.post(p),Ok);unsigned requests=r.requests;IS(pm.post(p),Ok);CHECK(r.requests==requests);p.qclkIndex=1;IS(pm.post(p),Unsupported);IS(pm.pre(demand(),p),Unsupported);});
    for(unsigned variant:{0U,1U,3U})test("pmdemand.prior_busy_or_lease_"+std::to_string(variant),[=]{DemandModel r;Clock c;if(variant==0){r.data[0x45234]=1U<<31;r.stuck=true;}if(variant==1)r.data[0x46440]=1U<<26;PmDemand pm(r,c,variant!=3);Status expected=variant<2?Status::Timeout:Status::Unqualified;CHECK(pm.post(demand())==expected&&r.requests==0);CHECK(std::none_of(r.trace.events.begin(),r.trace.events.end(),[](Event e){return e.kind=='W';}));if(variant<2)CHECK(c.elapsed==10000);});
    test("pmdemand.request_timeout_and_invalid_read",[]{DemandModel r;r.stuck=true;Clock c;PmDemand pm(r,c,true);IS(pm.post(demand()),Timeout);CHECK(r.requests==1&&c.elapsed==10000);r.data[0x45234]=0;r.data[0x45230]=UINT32_MAX;PmDemandParams p{};IS(pm.read(p),NotReady);PmDemand fresh(r,c,true);IS(fresh.read(p),IO);});
    for(unsigned point=1;point<=9;++point)test("pmdemand.program_io_failure_"+std::to_string(point),[=]{DemandModel r;r.failAt=point;Clock c;PmDemand pm(r,c,true);IS(pm.post(demand()),IO);CHECK(r.operations==point);});
}
static void regressionTests(){
    for(unsigned point=5;point<=10;++point)test("regression.pmdemand_staged_retry_failure_"+std::to_string(point),[=]{
        DemandModel r;Clock c;PmDemand pm(r,c,true);r.failAt=point;
        IS(pm.post(demand()),IO);PmDemandParams readback{};unsigned beforeRead=r.operations;IS(pm.read(readback),NotReady);CHECK(r.operations==beforeRead);
        unsigned beforeRequest=r.requests;r.failAt=0;IS(pm.post(demand()),Ok);CHECK(r.requests==beforeRequest+1&&!(r.data[0x45234]&0x80000000));
        IS(pm.read(readback),Ok);CHECK(readback.qclkBandwidth==0x1234&&readback.cdclkMHz==654&&readback.ddiMHz==540);
    });
    for(unsigned point=4;point<=9;++point)test("regression.pmdemand_dbuf_retry_failure_"+std::to_string(point),[=]{
        DemandModel r;Clock c;PmDemand pm(r,c,true);r.failAt=point;
        IS(pm.programDbufs(3),IO);PmDemandParams readback{};IS(pm.read(readback),NotReady);
        unsigned beforeRequest=r.requests;r.failAt=0;IS(pm.programDbufs(3),Ok);CHECK(r.requests==beforeRequest+1&&!(r.data[0x45234]&0x80000000));IS(pm.read(readback),Ok);CHECK(readback.dbufs==3);
    });
    for(bool stuck:{false,true})test("regression.pmdemand_inflight_after_request_clear_"+std::to_string(stuck),[=]{
        DemandModel r;Clock c;PmDemand pm(r,c,true);unsigned statusReads=0;
        auto previousWrite=r.onWrite;auto previousRead=r.onRead;
        r.onWrite=[&](uint32_t address,uint32_t value){previousWrite(address,value);if(address==0x45234&&(value&0x80000000))r.data[0x46440]=1U<<26;};
        r.onRead=[&](uint32_t address,uint32_t value){uint32_t result=previousRead(address,value);if(address==0x46440&&(result&(1U<<26))&&!stuck&&++statusReads==3){r.data[address]=0;return 0U;}return result;};
        CHECK(pm.post(demand())==(stuck?Status::Timeout:Status::Ok));CHECK(!(r.data[0x45234]&0x80000000)&&r.requests==1);
        PmDemandParams readback{};CHECK(pm.read(readback)==(stuck?Status::NotReady:Status::Ok));CHECK(c.elapsed==(stuck?10010U:30U));
    });
}
struct ScanoutLease : PlaneLease {
    Status result=Status::Ok;
    Status ready(uint8_t) const override { return result; }
};
struct PlaneMemory : Memory {
    uint32_t step; Clock &clock; bool armed=false,latch=true,frames=true,unstable=false;
    uint32_t seed=7,frameReads=0;
    PlaneMemory(uint8_t pipe,Clock &c):step(uint32_t(pipe)*0x1000),clock(c) {
        // Independent literal model: 2880x1920, pitch 12288, 3000x1975 totals.
        data={{0x70180+step,0x84000000},{0x70188+step,192},{0x7018c+step,0},
            {0x70190+step,0x077f0b3f},{0x7019c+step,0x800000},{0x701a4+step,0},
            {0x701ac+step,0x800000},{0x701cc+step,0},{0x7026c+step,0},
            {0x6001c+step,0x0b3f077f},{0x70008+step,0xc0000000},
            {0x60000+step,0x0bb70b3f},{0x6000c+step,0x07b6077f}};
        onWrite=[&](uint32_t a,uint32_t) { if(a==0x7019c+step) armed=true; };
        onRead=[&](uint32_t a,uint32_t v) {
            if(a==0x70040+step) return unstable ? ++frameReads : seed+uint32_t(frames ? clock.elapsed/100 : 0);
            if(a==0x701ac+step && armed && latch && clock.elapsed>=100) return data[0x7019c+step];
            return v;
        };
    }
};
static Scanout inheritedScanout() { return {0x2000800000,23592960,12288,2880,1920,32,PixelFormat::XRGB8888}; }
// GOP plane observed on the Surface.
// ctl=0x84000008 stride=0x40 size=0x2ff03ff surf=0xfea00000, i.e. 1024x768
// XRGB8888 with a 4096-byte pitch at GGTT 0xfea00000, whose PTEs map stolen
// offset 0x800000 (the BAR2 offset). Timings are model values, not logged.
static Scanout surfaceScanout() { return {0x2000800000,3145728,4096,1024,768,32,PixelFormat::XRGB8888}; }
static void surfacePlane(std::map<uint32_t,uint32_t> &data,uint32_t step) {
    data[0x70180+step]=0x84000008;data[0x70188+step]=0x40;data[0x70190+step]=0x2ff03ff;
    data[0x7019c+step]=data[0x701ac+step]=0xfea00000;data[0x6001c+step]=0x03ff02ff;
    data[0x60000+step]=0x053f03ff;data[0x6000c+step]=0x032502ff;
}
// The GOP leaves TRANS_DDI_FUNC_CTL2_A=0x8 (CMTG
// secondary), TRANS_VRR_CTL_A=0xa4000036 (VRR TG, flip line, guardband 0x36)
// and PS_1A_CTRL=0x80000200 (pipe scaler 1 upscaling 1024x768 to the panel),
// PS_2A_CTRL=0x200, 0x41100=0, TRANS_DDI_FUNC_CTL_A=0x8a010006. The scaler
// window and the VRR vmin/vmax/flipline were not read on that boot: model values
// (full panel window, vmin = flipline = vtotal).
constexpr uint32_t surfaceDdiControl2=0x8,surfaceVrrControl=0xa4000036,surfacePipeScaler=0x80000200;
static void surfaceInheritedState(std::map<uint32_t,uint32_t> &data,uint32_t vmax=1975) {
    data[0x60404]=surfaceDdiControl2;data[0x60420]=surfaceVrrControl;
    data[0x68180]=surfacePipeScaler;data[0x68280]=0x200;data[0x41100]=0;
    data[0x68170]=0;data[0x68174]=(2880U<<16)|1920;
    data[0x60434]=1975-1;data[0x60424]=vmax-1;data[0x60438]=1975-1;
}
// The GOP plane (Lane D's log) on the native 2880x1920 transcoder timing:
// PIPESRC is the scaler input, 1024x768.
static void surfaceScaledPlane(std::map<uint32_t,uint32_t> &data) {
    data[0x70180]=0x84000008;data[0x70188]=0x40;data[0x70190]=0x2ff03ff;
    data[0x7019c]=data[0x701ac]=0xfea00000;data[0x6001c]=0x03ff02ff;
    // Model GOP watermarks for a 9-block (1024-pixel) line: two WM0 lines.
    const unsigned blocks[]={24,25,49,73,121,217},lines[]={2,3,3,3,5,9};
    for(unsigned i=0;i<6;++i)data[0x70240+i*4]=0x80000000|(lines[i]<<14)|blocks[i];
}
// The GOP's watermarks, sized for the 2880-wide
// pipe output: WM0 25 blocks/1 line, WM1-5 off (0x4019), SAGV 73 blocks/3
// lines, both transition WMs off (0x4007), 0x45004=0x8480 (IPC off). The DDB
// (0x07ff0000, 2048 blocks) stays the fixture's so the global DDB model agrees.
static void surfaceObservedWatermarks(std::map<uint32_t,uint32_t> &data) {
    data[0x70240]=0x80004019;
    for(unsigned level=1;level<6;++level)data[0x70240+4*level]=0x4019;
    data[0x70258]=0x8000c049;data[0x70268]=0x4007;data[0x7025c]=0x4007;data[0x45004]=0x8480;
}
static const PolicyCheck *findCheck(const PolicyChecks &c,const char *name,PolicyCheckKind kind,uint32_t first=~0U) {
    for(unsigned i=0;i<c.count;++i)
        if(c.entries[i].kind==kind && !std::strcmp(c.entries[i].name,name) && (first==~0U || c.entries[i].values[0]==first))
            return &c.entries[i];
    return nullptr;
}
static void ramConsoleTests() {
    const auto geometry=inheritedScanout();
    const ConsoleVideo published{0xffffff8010000000,12288,2880,1920,32,1,0,23592960,0};
    const RamConsoleMapping mapping{published.base,23592960,published.base,0,23592960,0x1234,0x1234};
    test("ram_console.logical_mapping_needs_no_contiguous_physical_extent",[=]{
        IS(matchRamConsoleVideo(published,geometry,mapping),Ok);
        auto alias=published;auto map=mapping;alias.base+=0x10000000;map.virtualBase=map.frameBuffer=alias.base;
        IS(matchRamConsoleVideo(alias,geometry,map),Ok); // same allocation, another full WC virtual alias
    });
    for(unsigned failure=0;failure<14;++failure)test("ram_console.reject_unproven_alias_"+std::to_string(failure),[=]{
        auto video=published;auto map=mapping;
        switch(failure){
        case 0:video.base=geometry.base;break;
        case 1:video.base|=1;break;
        case 2:video.offset=4096;video.length+=4096;break;
        case 3:map.backingDescriptor=0;break;
        case 4:map.backingDescriptor++;break;
        case 5:map.allocationDescriptor=0;break;
        case 6:map.frameBufferOffset=4096;break;
        case 7:map.virtualBase+=4096;break;
        case 8:map.frameBuffer+=4096;break;
        case 9:map.length-=4096;break;
        case 10:map.allocationBytes-=4096;break;
        case 11:map.length=map.allocationBytes=4096;break;
        case 12:video.base=map.virtualBase=map.frameBuffer=UINT64_MAX-4095;break;
        case 13:map.virtualBase=map.frameBuffer=0;break;
        }
        CHECK(matchRamConsoleVideo(video,geometry,map)!=Status::Ok);
    });
    test("ram_console.geometry_and_format_stay_exact",[=]{
        auto video=published;video.rowBytes=11520;IS(matchRamConsoleVideo(video,geometry,mapping),Invalid);
        video=published;video.rotation=1;IS(matchRamConsoleVideo(video,geometry,mapping),Unsupported);
        video=published;video.depth=24;IS(matchRamConsoleVideo(video,geometry,mapping),Unsupported);
    });
}
static void ramApertureTests() {
    test("ram_aperture.publish_fences_zeroed_buffer_without_copy",[]{
        alignas(4096) uint32_t destination[1024]{};
        auto &m=ApertureTest::model();m={};m.address=reinterpret_cast<uintptr_t>(destination);
        auto memory=new IOBufferMemoryDescriptor(4096);RamAperture aperture;
        Scanout geometry{0x2000800000,512,256,61,2,32,PixelFormat::XRGB8888};
        IS(aperture.publish(),NotReady);CHECK(m.published==0);
        IS(aperture.open(memory,geometry),Ok);
        IS(aperture.publish(),Ok);CHECK(m.published==1);
        for(unsigned i=0;i<1024;++i)CHECK(destination[i]==0);
        aperture.close();memory->release();CHECK(m.descriptorsFreed==1);
    });
    test("ram_aperture.exports_original_allocation_and_survives_owner_close",[]{
        auto &m=ApertureTest::model();m={};auto memory=new IOBufferMemoryDescriptor(23592960);
        RamAperture aperture;IS(aperture.open(memory,inheritedScanout()),Ok);
        CHECK(memory->references==3 && aperture.bytes()==reinterpret_cast<void *>(m.address));
        auto range=aperture.copyRange();CHECK(static_cast<IOMemoryDescriptor *>(range)==memory);
        auto userMap=range->map(kIOMapWriteCombineCache);range->release();
        auto superMap=memory->map(kIOMapWriteCombineCache);
        ConsoleVideo video{m.address,12288,2880,1920,32,1,0,23592960,0};
        IS(aperture.matchConsole(video,superMap,m.address,0),Ok);
        IS(aperture.matchConsole(video,superMap,m.address,4096),Ownership);
        m.wrongCache=true;IS(aperture.matchConsole(video,superMap,m.address,0),Ownership);m.wrongCache=false;
        IS(aperture.open(memory,inheritedScanout()),Busy);
        superMap->release();memory->release();aperture.close();
        CHECK(!aperture.copyRange() && !aperture.bytes() && !m.descriptorsFreed);
        CHECK(userMap->getMemoryDescriptor()->getLength()==23592960);
        userMap->release();CHECK(m.descriptorsFreed==1 && m.mapsFreed==3);
        aperture.close();CHECK(m.mapsFreed==3);
    });
    for(unsigned failure=0;failure<7;++failure)test("ram_aperture.reject_mapping_"+std::to_string(failure),[=]{
        auto &m=ApertureTest::model();m={};auto memory=new IOBufferMemoryDescriptor(23592960);
        switch(failure){
        case 0:m.failMap=true;break;
        case 1:m.foreignBacking=true;break;
        case 2:m.shortMap=true;break;
        case 3:m.wrongCache=true;break;
        case 4:m.address=0;break;
        case 5:m.address++;break;
        case 6:m.address=UINT64_MAX-4095;break;
        }
        RamAperture aperture;CHECK(aperture.open(memory,inheritedScanout())!=(Status::Ok));
        CHECK(!aperture.copyRange() && !aperture.bytes() && memory->references==1);
        memory->release();CHECK(m.descriptorsFreed==1 && m.mapsFreed==(failure==0?0U:1U));
    });
    test("ram_aperture.reject_nonbuffer_and_bad_extent",[]{
        auto &m=ApertureTest::model();m={};RamAperture aperture;IOMemoryDescriptor descriptor;
        IS(aperture.open(&descriptor,inheritedScanout()),Invalid);
        for(auto bytes:{4096ULL,23592961ULL}){auto memory=new IOBufferMemoryDescriptor(bytes);
            IS(aperture.open(memory,inheritedScanout()),Invalid);memory->release();}
        CHECK(m.mapsFreed==0);
    });
}
static void inheritedPlaneTests() {
    test("plane_final_retirement_is_accepted_after_a_slow_lease_check",[]{
        struct TimedLease : PlaneLease {
            Clock &clock;mutable unsigned checks=0;unsigned slowAt=0;
            explicit TimedLease(Clock &c):clock(c){}
            Status ready(uint8_t) const override {if(++checks==slowAt)clock.elapsed+=1000;return Status::Ok;}
        };
        unsigned checks=0;
        {Clock clock;PlaneMemory r(0,clock);TimedLease lease(clock);InheritedPlane plane(r,clock,lease,0);
         IS(plane.capture(inheritedScanout(),0x800000),Ok);PlaneRetirement out{};
         IS(plane.relocate(0x4000000,23592960,1000,out),Ok);checks=lease.checks;}
        Clock clock;PlaneMemory r(0,clock);TimedLease lease(clock);lease.slowAt=checks;
        InheritedPlane plane(r,clock,lease,0);IS(plane.capture(inheritedScanout(),0x800000),Ok);
        PlaneRetirement out{1,2,3,4};IS(plane.relocate(0x4000000,23592960,1000,out),Ok);
        CHECK(out.currentSurface==0x4000000 && lease.checks==checks);
    });
    test("plane_wall_deadline_includes_register_and_final_guard_cost",[]{
        for(unsigned scenario=0;scenario<3;++scenario) {
            Clock clock;PlaneMemory r(0,clock);ScanoutLease lease;InheritedPlane plane(r,clock,lease,0);
            IS(plane.capture(inheritedScanout(),0x800000),Ok);auto previous=r.onRead;
            r.onRead=[&](uint32_t address,uint32_t value) {
                auto result=previous(address,value);
                if(scenario==0)clock.elapsed+=50; // deadline expires before the first surface write
                if(scenario==1 && r.armed)clock.elapsed+=50; // write landed, retirement too late
                if(scenario==2 && r.armed)clock.elapsed=0; // backwards monotonic clock
                return result;
            };
            if(scenario==2)clock.elapsed=1000;
            PlaneRetirement out{1,2,3,4};
            CHECK(plane.relocate(0x4000000,23592960,317,out)==(scenario==2?Status::IO:Status::Timeout));
            CHECK(plane.attemptedWrite()==(scenario!=0) && out.retiredFrame==4);
            CHECK(r.trace.writes(0x7019c)==(scenario!=0?1U:0U));
        }
    });
    test("plane_stalled_clock_retains_sleep_bound",[]{
        struct StalledClock : Clock { uint64_t nowUs() override {return 0;} } clock;
        PlaneMemory r(0,clock);r.latch=false;ScanoutLease lease;InheritedPlane plane(r,clock,lease,0);
        IS(plane.capture(inheritedScanout(),0x800000),Ok);PlaneRetirement out{1,2,3,4};
        IS(plane.relocate(0x4000000,23592960,1000,out),Timeout);
        CHECK(clock.elapsed==1000 && plane.attemptedWrite() && out.retiredFrame==4);
    });
    for(uint8_t pipe:{0,1})for(bool wrap:{false,true})test("plane.relocate_"+std::to_string(pipe)+"_wrap_"+std::to_string(wrap),[=]{
        Clock c;PlaneMemory r(pipe,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,pipe);
        if(wrap)r.seed=0xfffffffe;
        IS(plane.capture(inheritedScanout(),0x800000),Ok);
        PlaneRetirement retired{};
        IS(plane.relocate(0x4000000,23592960,1000,retired),Ok);
        CHECK(c.elapsed==300 && plane.state()==RelocationState::Retired && plane.attemptedWrite());
        CHECK(retired.previousSurface==0x800000 && retired.currentSurface==0x4000000);
        CHECK(uint32_t(retired.retiredFrame-retired.observedFrame)==2);
        CHECK(r.trace.writes(0x7019c+r.step)==1);
        for(auto event:r.trace.events)if(event.kind=='W')CHECK(event.address==0x7019c+r.step);
        // Successful retirement permits a fresh, independently captured move.
        IS(plane.capture(inheritedScanout(),0x4000000),Ok);
    });
    test("plane.requires_live_latch_and_complete_frames",[]{
        for(unsigned mode=0;mode<3;++mode){
            Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
            r.latch=mode!=0;r.frames=mode!=1;r.unstable=mode==2;
            IS(plane.capture(inheritedScanout(),0x800000),Ok);PlaneRetirement out{1,2,3,4};
            IS(plane.relocate(0x4000000,23592960,317,out),Timeout);
            CHECK(c.elapsed==317 && plane.state()==RelocationState::Faulted && plane.attemptedWrite());
            CHECK(out.previousSurface==1 && out.currentSurface==2 && out.retiredFrame==4);
            auto operations=r.operations;IS(plane.capture(inheritedScanout(),0x800000),Busy);
            IS(plane.relocate(0x6000000,23592960,1000,out),NotReady);CHECK(r.operations==operations);
        }
    });
    test("plane.no_io_without_lease_or_valid_pipe",[]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;lease.result=Status::Unqualified;
        InheritedPlane plane(r,c,lease,0);IS(plane.capture(inheritedScanout(),0x800000),Unqualified);CHECK(r.operations==0);
        lease.result=Status::Ok;InheritedPlane unsupported(r,c,lease,2);
        IS(unsupported.capture(inheritedScanout(),0x800000),Unsupported);CHECK(r.operations==0);
    });
    // Bit 3 is the Surface GOP's observed, preserved PLANE_CTL bit.
    for(unsigned bit=0;bit<32;++bit)if(!(0xf4006008U&(1U<<bit)))test("plane.reject_control_bit_"+std::to_string(bit),[=]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        r.data[0x70180]|=1U<<bit;IS(plane.capture(inheritedScanout(),0x800000),Unsupported);CHECK(!plane.attemptedWrite());
    });
    test("plane.surface_fixture_preserves_control_and_writes_only_surf",[]{
        Clock c;PlaneMemory r(0,c);surfacePlane(r.data,0);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        IS(plane.capture(surfaceScanout(),0x800000),Ownership); // a BAR2 offset is not the GGTT address
        IS(plane.capture(surfaceScanout(),0xfea00000),Ok);CHECK(plane.snapshot().control==0x84000008);
        PlaneRetirement out{};IS(plane.relocate(0x1000000,3145728,1000,out),Ok);
        CHECK(out.previousSurface==0xfea00000 && out.currentSurface==0x1000000);
        CHECK(r.trace.values(0x7019c)==std::vector<uint32_t>({0x1000000}) && !r.trace.writes(0x70180));
        CHECK(r.data[0x70180]==0x84000008);
    });
    const std::pair<uint32_t,uint32_t> bad[]={{0x70180,0x04000000},{0x70188,180},{0x70188,0x10c0},
        {0x7018c,1},{0x70190,0x077f0b3e},{0x701a4,1},{0x701cc,0x20},
        {0x6001c,0x0b3f077e},{0x70008,0x80000000},{0x70008,0xc0200000},
        {0x60000,0x0b3f0b3f},{0x6000c,0x077f077f}};
    for(auto entry:bad)test("plane.reject_geometry_"+std::to_string(entry.first)+"_"+std::to_string(entry.second),[=]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        r.data[entry.first]=entry.second;IS(plane.capture(inheritedScanout(),0x800000),Unsupported);
        for(auto event:r.trace.events)CHECK(event.kind!='W');
    });
    for(unsigned point=1;point<=32;++point)test("plane.capture_read_failure_"+std::to_string(point),[=]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);r.failAt=point;
        IS(plane.capture(inheritedScanout(),0x800000),IO);CHECK(r.operations==point && !plane.attemptedWrite());
        r.failAt=0;IS(plane.capture(inheritedScanout(),0x800000),Ok);
    });
    unsigned operationCount=0;
    {Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);PlaneRetirement out;
        CHECK(plane.capture(inheritedScanout(),0x800000)==Status::Ok);
        CHECK(plane.relocate(0x4000000,23592960,1000,out)==Status::Ok);operationCount=r.operations-32;}
    for(unsigned point=1;point<=operationCount;++point)test("plane.relocation_io_failure_"+std::to_string(point),[=]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);PlaneRetirement out{1,2,3,4};
        IS(plane.capture(inheritedScanout(),0x800000),Ok);r.failAt=r.operations+point;
        IS(plane.relocate(0x4000000,23592960,1000,out),IO);
        CHECK(r.operations==r.failAt && plane.state()==RelocationState::Faulted);
        CHECK(plane.attemptedWrite()==(point>=17) && out.previousSurface==1 && out.retiredFrame==4);
    });
    test("plane.changed_snapshot_and_invalid_target_do_not_write",[]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);PlaneRetirement out;
        IS(plane.capture(inheritedScanout(),0x800000),Ok);auto reads=r.operations;
        for(auto address:{0ULL,0x4000001ULL,0xfee00000ULL,0x800000ULL,0x801000ULL,0x1e7f000ULL})
            IS(plane.relocate(address,23592960,1000,out),Invalid);
        IS(plane.relocate(0x4000000,4096,1000,out),Invalid);CHECK(r.operations==reads);
        r.data[0x70188]=191;IS(plane.relocate(0x4000000,23592960,1000,out),Ownership);
        CHECK(!plane.attemptedWrite());
    });
    test("plane.counter_reset_and_lost_lease_do_not_retire",[]{
        for(bool loseLease:{false,true}){
            Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);PlaneRetirement out{1,2,3,4};
            IS(plane.capture(inheritedScanout(),0x800000),Ok);auto read=r.onRead;
            r.onRead=[&](uint32_t a,uint32_t v){auto value=read(a,v);if(c.elapsed>=200){if(loseLease)lease.result=Status::Ownership;else if(a==0x70040)value=1;}return value;};
            IS(plane.relocate(0x4000000,23592960,1000,out),Ownership);CHECK(out.retiredFrame==4);
        }
    });
    // #44: a lease that answers Busy (busyCheck) once PLANE_SURF was written.
    struct BusyLease : PlaneLease {
        const PlaneMemory &r;const Clock &clock;const char *name="c10-dmc-busy";
        mutable unsigned left=0,afterRetirement=0;bool fromRecheck=false;
        BusyLease(const PlaneMemory &m,const Clock &c):r(m),clock(c){}
        Status ready(uint8_t) const override {
            if(!r.armed)return Status::Ok;
            // The third check at 300 us is the retirement's closing re-check.
            if(fromRecheck)return clock.elapsed>=300 && ++afterRetirement>=3?busyCheck(name):Status::Ok;
            if(!left)return Status::Ok;
            --left;return name?busyCheck(name):Status::Busy;
        }
    };
    test("plane.transient_lease_busy_after_the_write_is_polled_to_retirement",[]{
        Clock c;PlaneMemory r(0,c);BusyLease lease(r,c);lease.left=5;InheritedPlane plane(r,c,lease,0);
        IS(plane.capture(inheritedScanout(),0x800000),Ok);CHECK(!plane.busyCount() && !plane.busyName());
        PlaneRetirement out{};IS(plane.relocate(0x4000000,23592960,1000,out),Ok);
        CHECK(plane.state()==RelocationState::Retired && !plane.latchedLeaseBusy());
        CHECK(plane.busyCount()==5 && std::string(plane.busyName())=="c10-dmc-busy");
        CHECK(out.previousSurface==0x800000 && out.currentSurface==0x4000000 && uint32_t(out.retiredFrame-out.observedFrame)==2);
        CHECK(r.trace.values(0x7019c)==std::vector<uint32_t>({0x4000000}));
        // A plain retirement reports no Busy.
        Clock c2;PlaneMemory r2(0,c2);ScanoutLease ready;InheritedPlane clean(r2,c2,ready,0);
        IS(clean.capture(inheritedScanout(),0x800000),Ok);IS(clean.relocate(0x4000000,23592960,1000,out),Ok);
        CHECK(!clean.busyCount() && !clean.busyName() && !clean.latchedLeaseBusy());
    });
    test("plane.lease_busy_to_the_deadline_fails_busy_with_the_check",[]{
        for(bool named:{true,false}) {
            Clock c;PlaneMemory r(0,c);BusyLease lease(r,c);lease.left=1000000;if(!named)lease.name=nullptr;
            InheritedPlane plane(r,c,lease,0);IS(plane.capture(inheritedScanout(),0x800000),Ok);
            PlaneRetirement out{1,2,3,4};IS(plane.relocate(0x4000000,23592960,1000,out),Busy);
            CHECK(plane.state()==RelocationState::Faulted && plane.attemptedWrite() && out.retiredFrame==4);
            CHECK(c.elapsed>=1000 && c.elapsed<=1100 && plane.busyCount()>=20);
            CHECK(std::string(plane.busyName())==(named?"c10-dmc-busy":"unnamed") && !plane.latchedLeaseBusy());
            CHECK(r.trace.writes(0x7019c)==1);
        }
        // Before the write a Busy lease still refuses at once, without a write.
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        IS(plane.capture(inheritedScanout(),0x800000),Ok);lease.result=Status::Busy;PlaneRetirement out{};
        IS(plane.relocate(0x4000000,23592960,1000,out),Busy);CHECK(!plane.attemptedWrite() && !r.trace.writes(0x7019c));
    });
    test("plane.verified_latch_with_a_busy_closing_recheck_retires_flagged",[]{
        Clock c;PlaneMemory r(0,c);BusyLease lease(r,c);lease.fromRecheck=true;lease.name="cdclk-ack";
        InheritedPlane plane(r,c,lease,0);IS(plane.capture(inheritedScanout(),0x800000),Ok);
        PlaneRetirement out{};IS(plane.relocate(0x4000000,23592960,1000,out),Ok);
        CHECK(plane.state()==RelocationState::Retired && plane.latchedLeaseBusy() && c.elapsed>=1000);
        CHECK(std::string(plane.busyName())=="cdclk-ack" && plane.busyCount()>=2);
        CHECK(out.currentSurface==0x4000000 && out.observedFrame==8 && out.retiredFrame==10);
        CHECK(plane.snapshot().surface==0x4000000 && r.trace.writes(0x7019c)==1);
    });
    test("plane.revert_after_a_failed_flip_restores_and_retires_the_captured_surface",[]{
        for(bool landed:{false,true}) {
            Clock c;PlaneMemory r(0,c);if(landed)r.frames=false;else r.latch=false;
            BusyLease lease(r,c);InheritedPlane plane(r,c,lease,0);
            PlaneRetirement out{};IS(plane.revert(1000,out),NotReady);
            IS(plane.capture(inheritedScanout(),0x800000),Ok);IS(plane.revert(1000,out),NotReady);
            IS(plane.relocate(0x4000000,23592960,317,out),Timeout);
            CHECK(r.data[0x7019c]==0x4000000);
            r.frames=true;lease.left=3; // transient Busy before the revert write
            IS(plane.revert(0,out),Invalid);
            IS(plane.revert(1000,out),Ok);
            CHECK(plane.state()==RelocationState::Retired && plane.busyCount()==3);
            CHECK(out.previousSurface==0x4000000 && out.currentSurface==0x800000);
            CHECK(r.trace.values(0x7019c)==std::vector<uint32_t>({0x4000000,0x800000}));
            CHECK(r.data[0x7019c]==0x800000 && plane.snapshot().surface==0x800000);
            IS(plane.revert(1000,out),NotReady);CHECK(r.trace.writes(0x7019c)==2);
        }
    });
    test("plane.revert_refuses_a_changed_plane_a_foreign_address_or_a_lost_lease",[]{
        for(unsigned change=0;change<3;++change) {
            Clock c;PlaneMemory r(0,c);r.latch=false;ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
            IS(plane.capture(inheritedScanout(),0x800000),Ok);PlaneRetirement out{};
            IS(plane.relocate(0x4000000,23592960,317,out),Timeout);
            if(change==0)r.data[0x70188]=191;            // stride changed
            else if(change==1)r.data[0x7019c]=0x6000000; // PLANE_SURF holds neither address
            else lease.result=Status::Ownership;         // lost lease
            IS(plane.revert(1000,out),Ownership);
            CHECK(plane.state()==RelocationState::Faulted && r.trace.writes(0x7019c)==1);
        }
    });
}
struct WellMemory : Memory {
    bool landFailedWrite=false,dropRequest=false;
    WellMemory() {
        // Independent LNL literals: PG1/PG2/PGA/PGB request and fuse fields.
        data[0x45400]=0x280a;data[0x45404]=0x80001405;
        data[0x42000]=0x0e300000;data[0x45504]=0x00300c00;
    }
    Status write32(uint32_t address,uint32_t value) override {
        CHECK(address==0x45404); // no DC, BIOS, KVM, debug, IRQ or pipe write
        const bool failed=fault();
        trace.push(failed?'E':'W',address,value);
        // State bits are read-only; request writes do not manufacture an ACK.
        if(!failed || landFailedWrite)
            data[address]=(data[address]&0x55555555U)|(value&0xaaaaaaaaU);
        if(dropRequest) data[address]&=~0x280aU;
        return failed?Status::IO:Status::Ok;
    }
};
struct FullWellMemory : WellMemory {
    FullWellMemory() {
        data[0x510a0]=0x05000004;data[0x51000]=0;
        data[0x45400]=0x2a80a;data[0x45404]=0x80015405;
        data[0x42000]=0x0e3c0000;
    }
};
static void fullPowerTests() {
    test("power.four_pipe_dependency_order_and_inherited_request_subsets",[]{
        const uint32_t requestBits[]={2,8,0x800,0x2000,0x8000,0x20000};
        for(unsigned inherited=0;inherited<64;++inherited) {
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);uint32_t mask=0;
            for(unsigned i=0;i<6;++i)if(inherited&(1U<<i))mask|=requestBits[i];
            r.data[0x45404]|=mask;
            IS(power.acquire(15),Ok);IS(power.ready(),Ok);
            CHECK(power.retainedRequests()==(0x2a80aU&~mask));
            if(!inherited)CHECK(r.trace.values(0x45404)==std::vector<uint32_t>({
                0x80015407,0x8001540f,0x80015c0f,0x80017c0f,0x8001fc0f,0x8003fc0f}));
            IS(power.restore(),Ok);CHECK(r.data[0x45404]==(0x80015405U|mask));
            CHECK(r.trace.writes(0x45404)==2*(6-unsigned(__builtin_popcount(inherited))));
        }
        for(uint8_t pipes=1;pipes<16;++pipes) {
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(pipes),Ok);
            const uint32_t pipeBits[]={0x800,0x2000,0x8000,0x20000};uint32_t required=2;
            if(pipes&14)required|=8;
            for(unsigned i=0;i<4;++i)if(pipes&(1U<<i))required|=pipeBits[i];
            CHECK(power.retainedRequests()==required && power.pipes()==pipes);
            IS(power.restore(),Ok);CHECK(r.data[0x45404]==0x80015405);
        }
    });
    test("power.observe_reads_status_bits_and_never_requests",[]{
        // #36 probe level 1: the wells are held by BIOS only; observe() and
        // ready() read them, restore() withdraws nothing, no write at all.
        for(uint8_t pipes=1;pipes<16;++pipes) {
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);
            IS(power.observe(pipes),Ok);CHECK(power.observing() && power.state()==InheritedPowerState::Held);
            IS(power.ready(),Ok);CHECK(power.retainedRequests()==0 && power.pipes()==pipes);
            const auto operations=r.operations;
            IS(power.restore(),Ok);CHECK(r.operations==operations && !power.observing());
            CHECK(!r.trace.writes(0x45404) && r.data[0x45404]==0x80015405);
        }
        // A required well whose status bit is off refuses NotReady, unrequested;
        // a well that goes off later makes ready() NotReady.
        const std::pair<uint32_t,uint8_t> off[]={{1U,1},{0x400U,1},{4U,2},{0x1000U,2}};
        for(const auto &c:off) {
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);r.data[0x45404]&=~c.first;
            IS(power.observe(c.second),NotReady);CHECK(power.state()==InheritedPowerState::Empty && !r.trace.writes(0x45404));
        }
        FullWellMemory r;Clock delay;InheritedPower power(r,delay);
        IS(power.observe(1),Ok);r.data[0x45404]&=~0x400U;IS(power.ready(),NotReady);
        // No requester at all (status alone) is not adoptable.
        r.data[0x45404]|=0x400U;r.data[0x45400]&=~0x800U;IS(power.ready(),Ownership);
        IS(power.restore(),Ok);CHECK(!r.trace.writes(0x45404));
    });
    unsigned acquireOps=0,restoreOps=0;
    {FullWellMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);acquireOps=r.operations;
     IS(power.restore(),Ok);restoreOps=r.operations-acquireOps;}
    for(bool landed:{false,true})for(unsigned point=1;point<=acquireOps;++point)
        test("power.full_acquire_failure_"+std::to_string(point)+"_"+std::to_string(landed),[=]{
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);r.failAt=point;r.landFailedWrite=landed;
            IS(power.acquire(15),IO);IS(power.ready(),NotReady);r.failAt=0;
            IS(power.restore(),Ok);CHECK(r.data[0x45404]==0x80015405);
        });
    for(bool landed:{false,true})for(unsigned point=1;point<=restoreOps;++point)
        test("power.full_restore_failure_"+std::to_string(point)+"_"+std::to_string(landed),[=]{
            FullWellMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
            r.failAt=r.operations+point;r.landFailedWrite=landed;
            IS(power.restore(),IO);IS(power.ready(),NotReady);r.failAt=0;
            IS(power.restore(),Ok);CHECK(r.data[0x45404]==0x80015405);
        });
    test("power.discovery_fuses_and_power_states_without_pipe_access",[]{
        const uint32_t disabled[]={0x40000000,0x00200000,0x10000000,0x00400000};
        const uint32_t requestBits[]={0x800,0x2000,0x8000,0x20000};
        for(unsigned present=0;present<16;++present)for(unsigned powered=0;powered<16;++powered) {
            FullWellMemory r;r.data[0x45400]=0xa;r.data[0x45404]=0x80000005;
            for(unsigned i=0;i<4;++i) {
                if(!(present&(1U<<i)))r.data[0x51000]|=disabled[i];
                if(powered&(1U<<i)){r.data[0x45400]|=requestBits[i];r.data[0x45404]|=requestBits[i]>>1;}
            }
            PoweredPipes out;IS(readPoweredPipes(r,out),Ok);
            CHECK(out.present==present && out.powered==(present&powered));
            for(auto e:r.trace.events)CHECK(e.kind=='R' && e.address<0x60000);
        }
    });
    test("power.discovery_refuses_transitions_parent_loss_and_unknown_ip",[]{
        const uint32_t registers[]={0x45400,0x45404,0x45404,0x42000,0x45504,0x510a0};
        const uint32_t values[]={0x2280a,0x80011405,0x80015401,0x0e340000,1,0x07800000};
        const Status expected[]={Status::Busy,Status::Busy,Status::NotReady,Status::NotReady,Status::Unqualified,Status::Unsupported};
        for(unsigned i=0;i<6;++i) {
            FullWellMemory r;r.data[registers[i]]=values[i];PoweredPipes out{99,99};
            CHECK(readPoweredPipes(r,out)==expected[i]);CHECK(out.present==99 && out.powered==99);
        }
    });
    for(auto address:{0x510a0,0x51000,0x45504,0x45400,0x45404,0x45408,0x4540c,0x42000}) {
        test("power.discovery_inaccessible_"+std::to_string(address),[=]{
            FullWellMemory r;r.data[address]=0xffffffff;PoweredPipes out{99,99};
            IS(readPoweredPipes(r,out),IO);CHECK(out.present==99 && out.powered==99);
        });
        test("power.discovery_changed_"+std::to_string(address),[=]{
            FullWellMemory r;unsigned reads=0;r.onRead=[&](uint32_t a,uint32_t v){return a==unsigned(address)&&++reads==2?v^1:v;};
            PoweredPipes out{99,99};IS(readPoweredPipes(r,out),Busy);CHECK(out.present==99 && out.powered==99);
        });
    }
    for(unsigned point=1;point<=16;++point)test("power.discovery_io_failure_"+std::to_string(point),[=]{
        FullWellMemory r;r.failAt=point;PoweredPipes out{99,99};
        IS(readPoweredPipes(r,out),IO);CHECK(out.present==99 && out.powered==99);
    });
}
static void inheritedPowerTests() {
    test("power.wall_deadline_accepts_final_success_and_bounds_slow_failed_reads",[]{
        for(bool ready:{false,true}) {
            WellMemory r;Clock delay;InheritedPower power(r,delay);auto read=r.onRead;
            r.onRead=[&](uint32_t address,uint32_t value) {
                if(address==0x45404 && r.trace.writes(0x45404)) {
                    delay.elapsed+=1001;if(!ready)return value&~0x55555555U;
                }
                return read?read(address,value):value;
            };
            CHECK(power.acquire(1)==(ready?Status::Ok:Status::Timeout));
            CHECK(power.state()==(ready?InheritedPowerState::Held:InheritedPowerState::Faulted));
            CHECK(delay.waits.empty());
        }
    });

    test("power.lnl_dependency_order_and_reverse_restore",[]{
        for(uint8_t pipes:{1,2,3}) {
            WellMemory r;Clock c;InheritedPower power(r,c);
            IS(power.acquire(pipes),Ok);IS(power.ready(),Ok);
            CHECK(power.pipes()==pipes && power.state()==InheritedPowerState::Held);
            const auto values=r.trace.values(0x45404);
            const std::vector<uint32_t> expected=pipes==1 ? std::vector<uint32_t>{0x80001407,0x80001c07} :
                pipes==2 ? std::vector<uint32_t>{0x80001407,0x8000140f,0x8000340f} :
                std::vector<uint32_t>{0x80001407,0x8000140f,0x80001c0f,0x80003c0f};
            CHECK(values==expected);
            const auto retained=power.retainedRequests();
            CHECK(retained==(pipes==1?0x802U:pipes==2?0x200aU:0x280aU));
            IS(power.acquire(pipes),Busy);IS(power.restore(),Ok);
            CHECK(r.data[0x45404]==0x80001405 && power.retainedRequests()==0);
            auto restored=r.trace.values(0x45404);
            CHECK(restored.size()==2*expected.size());
            for(size_t i=0;i<expected.size();++i)
                CHECK(restored[expected.size()+i]==(i+1==expected.size()?0x80001405U:expected[expected.size()-i-2]));
            IS(power.restore(),Ok);IS(power.ready(),NotReady);CHECK(c.elapsed==0);
        }
    });
    for(unsigned variant=0;variant<16;++variant) test("power.preserve_inherited_requests_"+std::to_string(variant),[=]{
        WellMemory r;Clock c;InheritedPower power(r,c);
        uint32_t inherited=0;const uint32_t bits[]={2,8,0x800,0x2000};
        for(unsigned i=0;i<4;++i)if(variant&(1U<<i))inherited|=bits[i];
        r.data[0x45404]|=inherited;
        IS(power.acquire(3),Ok);CHECK(power.retainedRequests()==(0x280aU&~inherited));
        IS(power.restore(),Ok);CHECK(r.data[0x45404]==(0x80001405U|inherited));
        CHECK(r.trace.writes(0x45404)==2*unsigned(4-__builtin_popcount(variant)));
    });
    test("power.reject_invalid_and_unqualified_without_writes",[]{
        for(unsigned scenario=0;scenario<11;++scenario){
            WellMemory r;Clock c;InheritedPower power(r,c);Status expected=Status::Unqualified;
            uint8_t pipes=3;
            switch(scenario){
                case 0:pipes=0;expected=Status::Invalid;break;
                case 1:pipes=16;expected=Status::Invalid;break;
                case 2:r.data[0x45504]|=1;break;
                case 3:r.data[0x45504]|=2;break;
                case 4:r.data[0x45504]|=8;break;
                case 5:r.data[0x45504]|=1U<<29;break;
                case 6:r.data[0x45404]&=~1U;expected=Status::NotReady;break;
                case 7:r.data[0x42000]&=~(1U<<27);expected=Status::NotReady;break;
                case 8:r.data[0x42000]&=~(1U<<20);expected=Status::NotReady;break;
                case 9:r.data[0x45400]&=~8U;expected=Status::Ownership;break;
                case 10:r.data[0x45404]&=~0x400U;expected=Status::NotReady;break;
            }
            CHECK(power.acquire(pipes)==expected);CHECK(r.trace.writes(0x45404)==0);
            CHECK(power.state()==InheritedPowerState::Empty && !power.retainedRequests());
        }
    });
    unsigned acquisitionOps=0,restoreOps=0;
    {WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(3),Ok);acquisitionOps=r.operations;
     IS(power.restore(),Ok);restoreOps=r.operations-acquisitionOps;}
    for(unsigned point=1;point<=acquisitionOps;++point)for(bool landed:{false,true})
        test("power.acquire_fault_"+std::to_string(point)+(landed?"_landed":"_rejected"),[=]{
            WellMemory r;Clock c;InheritedPower power(r,c);r.failAt=point;r.landFailedWrite=landed;
            IS(power.acquire(3),IO);IS(power.ready(),NotReady);
            if(power.retainedRequests()) {
                CHECK(power.state()==InheritedPowerState::Faulted);IS(power.acquire(3),Busy);
            } else CHECK(power.state()==InheritedPowerState::Empty);
            r.failAt=0;IS(power.restore(),Ok);CHECK(r.data[0x45404]==0x80001405);
        });
    for(unsigned point=1;point<=restoreOps;++point)for(bool landed:{false,true})
        test("power.restore_fault_"+std::to_string(point)+(landed?"_landed":"_rejected"),[=]{
            WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(3),Ok);
            r.failAt=r.operations+point;r.landFailedWrite=landed;
            IS(power.restore(),IO);CHECK(power.state()==InheritedPowerState::Faulted && power.retainedRequests());
            IS(power.ready(),NotReady);IS(power.acquire(3),Busy);
            r.failAt=0;IS(power.restore(),Ok);CHECK(r.data[0x45404]==0x80001405);
        });
    test("power.removed_external_parent_prevents_any_restore",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(3),Ok);
        r.data[0x45400]&=~2U;auto writes=r.trace.writes(0x45404);
        IS(power.restore(),Busy);CHECK(power.retainedRequests()==0x280a);
        CHECK(r.trace.writes(0x45404)==writes);IS(power.ready(),NotReady);
        r.data[0x45408]|=2;IS(power.restore(),Ok); // independently retained KVM request
    });
    test("power.lost_inherited_request_cannot_be_recreated",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);r.data[0x45404]|=2;
        IS(power.acquire(3),Ok);r.data[0x45404]&=~2U;auto writes=r.trace.writes(0x45404);
        IS(power.ready(),Ownership);IS(power.restore(),Ownership);
        CHECK(r.trace.writes(0x45404)==writes && power.retainedRequests()==0x2808);
    });
    test("power.dc_transition_or_lost_fuse_invalidates_readiness",[]{
        for(bool dc:{false,true}) {
            WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(3),Ok);
            if(dc)r.data[0x45504]|=2;else r.data[0x42000]=0;
            CHECK(power.ready()==(dc?Status::Unqualified:Status::NotReady));
            CHECK(power.restore()==(dc?Status::Unqualified:Status::NotReady));
            CHECK(power.retainedRequests()==0x280a);
        }
    });
    test("power.request_timeout_is_bounded_and_retained",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);r.dropRequest=true;
        IS(power.acquire(3),Timeout);CHECK(c.elapsed==1000 && power.retainedRequests()==2);
        IS(power.ready(),NotReady);r.dropRequest=false;IS(power.restore(),Ok);
    });
    test("power.detect_concurrent_request_before_first_write",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);unsigned reads=0;
        r.onRead=[&](uint32_t a,uint32_t v){if(a==0x45404 && ++reads==2) return v|2U;return v;};
        IS(power.acquire(3),Ownership);CHECK(r.trace.writes(0x45404)==0);
    });
}
static void watermarkTests() {
    test("watermark.panel_60hz_literal_thresholds",[]{
        LunarLatencies latency{{6,8,9,18,36,72},20};LinearWatermarks plan;
        IS(computeLinearWatermarks(panelMode(),latency,256,plan),Ok);
        CHECK(plan.blocksPerLine==24 && plan.lineTimeUs==9);
        const unsigned blocks[]={24,25,49,73,121,217},lines[]={1,1,2,3,5,9},minimum[]={28,29,55,82,135,240};
        for(unsigned i=0;i<6;++i){
            CHECK(plan.levels[i].blocks==blocks[i] && plan.levels[i].lines==lines[i]);
            CHECK(plan.levels[i].minDdbBlocks==minimum[i] && plan.levels[i].enabled);
        }
        CHECK(plan.sagv.blocks==97 && plan.sagv.lines==4 && plan.sagv.minDdbBlocks==108 && plan.sagv.enabled);
        uint32_t word=0;IS(encodeLinearWatermark(plan.levels[0],word),Ok);CHECK(word==0x80004018);
        IS(encodeLinearWatermark(plan.levels[5],word),Ok);CHECK(word==0x800240d9);
    });
    test("watermark.ddb_exact_boundaries_and_sagv_refusal",[]{
        LunarLatencies latency{{6,8,9,18,36,72},20};LinearWatermarks plan;
        const unsigned minimum[]={28,29,55,82,135,240};
        for(unsigned allocation=1;allocation<=256;++allocation) {
            plan.blocksPerLine=999;
            const auto result=computeLinearWatermarks(panelMode(),latency,allocation,plan);
            if(allocation<28) {CHECK(result==Status::Unqualified && plan.blocksPerLine==999);continue;}
            CHECK(result==Status::Ok);
            for(unsigned level=0;level<6;++level) CHECK(plan.levels[level].enabled==(allocation>=minimum[level]));
            CHECK(plan.sagv.enabled==(allocation>=108));
        }
    });
    test("watermark.zero_tail_and_zero_sagv_never_enable",[]{
        LunarLatencies latency{{6,8,0,0,0,0},0};LinearWatermarks plan;
        IS(computeLinearWatermarks(panelMode(),latency,4096,plan),Ok);
        CHECK(!plan.sagv.enabled && !plan.sagv.blocks);
        for(unsigned i=2;i<6;++i) {
            CHECK(!plan.levels[i].enabled);uint32_t word=123;
            IS(encodeLinearWatermark(plan.levels[i],word),Ok);CHECK(word==0);
        }
    });
    test("watermark_invalid_inputs_do_not_replace_output",[]{
        for(unsigned scenario=0;scenario<8;++scenario) {
            LunarLatencies latency{{6,8,9,18,36,72},20};LinearWatermarks plan;plan.blocksPerLine=999;
            auto mode=panelMode();uint16_t allocation=256;
            switch(scenario) {
                case 0:allocation=0;break;case 1:allocation=4097;break;
                case 2:latency.microseconds[0]=0;break;
                case 3:latency.microseconds[2]=0;break;
                case 4:latency.microseconds[2]=7;break;
                case 5:latency.microseconds[5]=8198;break;
                case 6:latency.sagvBlockUs=8192;break;
                case 7:++mode.pixelClockHz;break;
            }
            IS(computeLinearWatermarks(mode,latency,allocation,plan),Invalid);CHECK(plan.blocksPerLine==999);
        }
    });
    test("watermark_excessive_latency_and_line_count_disable_instead_of_truncate",[]{
        LunarLatencies latency{{6,8197,8197,8197,8197,8197},8191};LinearWatermarks plan;
        IS(computeLinearWatermarks(panelMode(),latency,4096,plan),Ok);
        CHECK(plan.levels[0].enabled && !plan.sagv.enabled);
        for(unsigned i=1;i<6;++i)CHECK(!plan.levels[i].enabled);
        latency.microseconds[0]=8197;plan.blocksPerLine=999;
        IS(computeLinearWatermarks(panelMode(),latency,4096,plan),Unqualified);CHECK(plan.blocksPerLine==999);
    });
    test("watermark_encoding_rejects_reserved_or_unusable_fields",[]{
        const LinearWatermark invalid[]={{0,2,1,true},{8192,9000,1,true},{24,28,0,true},{24,24,1,true}};
        for(auto level:invalid){uint32_t word=123;IS(encodeLinearWatermark(level,word),Invalid);CHECK(word==123);}
    });
    test("latency.lnl_register_decode_monotonic_zero_tail_and_read_adjustment",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(1),Ok);
        // Reserved bits are masked; level 0 zero triggers +6us only after
        // monotonic adjustment; zero level 3 disables all subsequent levels.
        r.data[0x45780]=0xe008e000;r.data[0x45784]=0xe000e004;
        r.data[0x45788]=0xe01ee014;r.data[0x4578c]=0xffffe014;
        const auto writes=r.trace.writes(0x45404);LunarLatencies latency;
        IS(readLunarLatencies(r,power,latency),Ok);
        CHECK(latency.microseconds[0]==6 && latency.microseconds[1]==14 && latency.microseconds[2]==14);
        CHECK(!latency.microseconds[3] && !latency.microseconds[4] && !latency.microseconds[5]);
        CHECK(latency.sagvBlockUs==20 && r.trace.writes(0x45404)==writes);
        r.data[0x45780]=0x00080006;r.data[0x45784]=0x00120009;r.data[0x45788]=0x00480024;
        IS(readLunarLatencies(r,power,latency),Ok);CHECK(latency.microseconds[0]==6 && latency.microseconds[5]==72);
        r.data[0x45780]=0x1fff0000;r.data[0x45784]=r.data[0x45788]=0x1fff1fff;
        IS(readLunarLatencies(r,power,latency),Ok);CHECK(latency.microseconds[1]==8197 && latency.microseconds[5]==8197);
    });
    unsigned readOps=0;
    {WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(1),Ok);auto before=r.operations;
     LunarLatencies latency;IS(readLunarLatencies(r,power,latency),Ok);readOps=r.operations-before;}
    for(unsigned point=1;point<=readOps;++point)test("latency.read_fault_"+std::to_string(point),[=]{
        WellMemory r;Clock c;InheritedPower power(r,c);IS(power.acquire(1),Ok);
        r.failAt=r.operations+point;LunarLatencies latency{{999,999,999,999,999,999},999};
        IS(readLunarLatencies(r,power,latency),IO);CHECK(latency.microseconds[0]==999 && latency.sagvBlockUs==999);
    });
    test("latency.snapshot_change_and_missing_power_refuse_output",[]{
        WellMemory r;Clock c;InheritedPower power(r,c);LunarLatencies latency{{999,999,999,999,999,999},999};
        IS(readLunarLatencies(r,power,latency),NotReady);CHECK(r.operations==0);
        IS(power.acquire(1),Ok);unsigned reads=0;
        r.onRead=[&](uint32_t a,uint32_t v){return a==0x45784 && ++reads==2 ? v^1 : v;};
        IS(readLunarLatencies(r,power,latency),Busy);CHECK(latency.microseconds[0]==999 && latency.sagvBlockUs==999);
    });
}
struct ClockMemory : WellMemory {
    ClockMemory() {
        data[0x510a0]=0x05000004;data[0x51004]=0x40000000;
        data[0x46070]=0xc0000010;data[0x46000]=0x02000000;
        data[0x46008]=0x8f00aaaa;data[0x4438c]=0x80006000;
        for(auto a:{0x45008,0x44fe8,0x44300,0x44304}) data[a]=0xc0070000;
    }
};
static void lunarClockTests() {
    test("clock.lnl_frequency_table_and_mbus_service",[]{
        // Independent known Linux Xe2-LPD table; no production table lookup.
        const unsigned entries[][3]={
            {16,0xaaaa,153600},{16,0xad5a,172800},{16,0xb6b6,192000},
            {16,0xdbb6,211200},{16,0xeeee,230400},{16,0xf7de,249600},
            {16,0xfefe,268800},{16,0xfffe,288000},{16,0xffff,307200},
            {25,0xdbb6,330000},{25,0xeeee,360000},{25,0xf7de,390000},
            {25,0xfefe,420000},{25,0xfffe,450000},{25,0xffff,480000},
            {29,0xfefe,487200},{29,0xfffe,522000},{29,0xffff,556800},
            {34,0xfefe,571200},{34,0xfffe,612000},{34,0xffff,652800}};
        for(const auto &e:entries) for(bool joined:{false,true}) {
            ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(3),Ok);
            r.data[0x46070]=0xc0000000|e[0];r.data[0x46008]=0x8f000000|e[1];
            const unsigned ratio=(38400*e[0]+e[2]-1)/e[2];
            r.data[0x4438c]=(joined?0x80000000:0)|((ratio-1)<<13);
            for(auto a:{0x45008,0x44fe8,0x44300,0x44304})
                r.data[a]=0xc0000000|((ratio*(joined?2:1)-1)<<16);
            r.trace.events.clear();LunarClocks result;
            IS(readLunarClocks(r,power,result),Ok);
            CHECK(result.referenceKHz==38400 && result.vcoKHz==38400*e[0] && result.cdclkKHz==e[2]);
            CHECK(result.mdclkCdclkRatio==ratio && result.joinedMbus==joined && result.dbufSliceMask==15);
            CHECK(result.pllRatio==e[0] && result.cdclkDivider==2 && result.squashLength==16 && result.squashWaveform==e[1]);
            for(auto event:r.trace.events) CHECK(event.kind=='R');
        }
    });
    test("clock.reference_divider_and_short_window_decoding",[]{
        const unsigned references[]={24000,19200,38400},divisors[]={2,3,4,8};
        for(unsigned ref=0;ref<3;++ref) for(unsigned div=0;div<4;++div) {
            ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[0x51004]=ref<<29;r.data[0x46000]=0x02000000|(div<<22);
            r.data[0x46008]=0x0f000000; // disabled squash ignores zero waveform
            r.data[0x4438c]=(divisors[div]-1)<<13;
            r.data[0x45008]=0xc0000000|((divisors[div]-1)<<16);
            for(auto a:{0x44fe8,0x44300,0x44304})r.data[a]=0;
            LunarClocks result;IS(readLunarClocks(r,power,result),Ok);
            CHECK(result.referenceKHz==references[ref] && result.cdclkKHz==references[ref]*16/divisors[div]);
            CHECK(result.dbufSliceMask==1 && !result.joinedMbus);
        }
        // A four-clock window uses the HIGH four waveform bits; low bits must
        // not add pulses. Two pulses / four clocks / divider two = 153600 kHz.
        ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x46008]=0x8300afff;LunarClocks result;
        IS(readLunarClocks(r,power,result),Ok);CHECK(result.cdclkKHz==153600);
        // PLL ratio 25, divider 3, three pulses in a seven-clock window:
        // 960000*3/21 rounds up to 137143; ceil(960000/137143)=7.
        r.data[0x46070]=0xc0000019;r.data[0x46000]=0x02400000;
        r.data[0x46008]=0x8600e000;r.data[0x4438c]=0xc000;
        for(auto a:{0x45008,0x44fe8,0x44300,0x44304})r.data[a]=0xc0060000;
        IS(readLunarClocks(r,power,result),Ok);CHECK(result.cdclkKHz==137143 && result.mdclkCdclkRatio==7);
    });
    struct InvalidClock {uint32_t address,value;Status expected;};
    const InvalidClock invalid[]={
        {0x510a0,0,Status::Unsupported},{0x510a0,0x07800000,Status::Unsupported},
        {0x510a0,0x05004000,Status::Unsupported},{0x51004,0x60000000,Status::Unsupported},
        {0x46070,0x80000010,Status::NotReady},{0x46070,0x40000010,Status::NotReady},
        {0x46070,0xc0000000,Status::Unqualified},{0x46070,0xc0800010,Status::Busy},
        {0x46070,0xc0400010,Status::Busy},{0x46000,0,Status::Unsupported},
        {0x46008,0x8f000000,Status::Unqualified},{0x46008,0x83000fff,Status::Unqualified},
        {0x46008,0x8f000001,Status::Unqualified}, // ratio cannot fit either field
        {0x4438c,0x80004000,Status::Unqualified},
        {0x45008,0xc0060000,Status::Unqualified},{0x45008,0x40070000,Status::Busy},
        {0x44fe8,0x80070000,Status::Busy},{0x44300,0xc0000000,Status::Unqualified}};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)test("clock.invalid_state_"+std::to_string(i),[=]{
        ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[invalid[i].address]=invalid[i].value;LunarClocks result{1,2,3,4,5,true};
        CHECK(readLunarClocks(r,power,result)==invalid[i].expected);
        CHECK(result.referenceKHz==1 && result.vcoKHz==2 && result.cdclkKHz==3 && result.mdclkCdclkRatio==4 && result.dbufSliceMask==5 && result.joinedMbus);
        if(invalid[i].address==0x510a0)
            for(auto event:r.trace.events)CHECK(event.address!=0x46070);
    });
    const uint32_t addresses[]={0x510a0,0x51004,0x46070,0x46000,0x46008,0x4438c,0x45008,0x44fe8,0x44300,0x44304};
    for(auto address:addresses) {
        test("clock.inaccessible_register_"+std::to_string(address),[=]{
            ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;LunarClocks result{1,2,3,4,5,true};
            IS(readLunarClocks(r,power,result),IO);CHECK(result.cdclkKHz==3);
        });
        test("clock.unstable_capture_"+std::to_string(address),[=]{
            ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);unsigned reads=0;
            r.onRead=[&](uint32_t a,uint32_t v){return a==address && ++reads==2?v^1:v;};
            LunarClocks result{1,2,3,4,5,true};IS(readLunarClocks(r,power,result),Busy);CHECK(result.cdclkKHz==3);
        });
    }
    unsigned readOps=0;
    {ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);auto before=r.operations;
     LunarClocks result;IS(readLunarClocks(r,power,result),Ok);readOps=r.operations-before;}
    for(unsigned point=1;point<=readOps;++point)test("clock.read_failure_"+std::to_string(point),[=]{
        ClockMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.failAt=r.operations+point;LunarClocks result{1,2,3,4,5,true};
        IS(readLunarClocks(r,power,result),IO);CHECK(result.cdclkKHz==3);
    });
    test("clock.power_required_before_and_after_capture",[]{
        ClockMemory r;Clock delay;InheritedPower power(r,delay);LunarClocks result{1,2,3,4,5,true};
        IS(readLunarClocks(r,power,result),NotReady);CHECK(r.operations==0);
        IS(power.acquire(1),Ok);unsigned reads=0;
        r.onRead=[&](uint32_t a,uint32_t v){return a==0x45504 && ++reads==3?v|1:v;};
        IS(readLunarClocks(r,power,result),Unqualified);CHECK(result.cdclkKHz==3);
        r.onRead=nullptr;
        for(auto a:{0x45008,0x44fe8,0x44300,0x44304})r.data[a]=0;
        IS(readLunarClocks(r,power,result),NotReady);CHECK(result.cdclkKHz==3);
    });
}
struct FeatureMemory : WellMemory {
    explicit FeatureMemory(uint8_t pipe) {
        data[0x510a0]=0x05000004;
        data[0x60400+uint32_t(pipe)*0x1000]=0x8a000006; // DDI A, SST, 8 bpc, four lanes
    }
};
static void inheritedFeatureTests() {
    test("features.pipe_route_and_single_scaler_capability",[]{
        for(uint8_t pipe:{0,1}) for(uint8_t port:{0,1}) for(uint8_t lanes:{1,2,4}) for(bool single:{false,true}) {
            FeatureMemory r(pipe);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1U<<pipe),Ok);
            r.data[0x60400+uint32_t(pipe)*0x1000]=0x82000000|((port+1)<<27)|((lanes-1)<<1);
            r.data[0x41100]=single?0x04000000:0;
            const auto second=0x68280+uint32_t(pipe)*0x800;
            if(single)r.data[second]=0xffffffff; // must not probe fused-off scaler
            r.trace.events.clear();InheritedLinkRoute route{9,9};
            IS(checkInheritedFeatures(r,power,pipe,route),Ok);
            CHECK(route.port==port && route.lanes==lanes);
            for(auto event:r.trace.events) {
                CHECK(event.kind=='R');
                if(single)CHECK(event.address!=second);
                // A/B FBC is fixed to its corresponding pipe on LNL.
                CHECK(event.address!=(pipe?0x43208:0x43248));
                CHECK(event.address!=(pipe?0x70b08:0x71b08));
            }
        }
    });
    // Every disallowed feature bit is independently asserted. Addresses are
    // literal pipe A registers; the same offsets are exercised above on B.
    const uint32_t excluded[][2]={
        {0x60400,0x00008000},{0x60404,0x10},
        {0x60800,0x80000000},{0x60840,0xe0000000},
        {0x60900,0x80000000},{0x60940,0xf0000000},
        {0x600a0,0xc4000000},{0x60420,0x98000000},
        {0x43208,0x80000000},{0x78000,0xf8f00000},
        {0x78004,0xc0008000},{0x68280,0x80000000},
        {0x70b08,0x80000001},{0x70c08,0x80000001},{0x70d08,0x80000001}};
    for(const auto &entry:excluded)for(unsigned bit=0;bit<32;++bit)if(entry[1]&(1U<<bit))
        test("features.excluded_"+std::to_string(entry[0])+"_"+std::to_string(bit),[=]{
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[entry[0]]|=1U<<bit;InheritedLinkRoute route{9,9};
            CHECK(checkInheritedFeatures(r,power,0,route)==(entry[0]>=0x70b08 && entry[0]<=0x70d08?Status::Busy:Status::Unsupported));
            CHECK(route.port==9 && route.lanes==9);
        });
    test("features.unsupported_route_does_not_publish",[]{
        const uint32_t controls[]={0x0a000006,0x82000006,0x9a000006,0x8b000006,
            0x8c000006,0x8a100006,0x8a200006,0x8a000004,0x8a000008};
        for(auto word:controls) {
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[0x60400]=word;InheritedLinkRoute route{9,9};
            CHECK(checkInheritedFeatures(r,power,0,route)==(word&0x80000000?Status::Unsupported:Status::NotReady));
            CHECK(route.port==9 && route.lanes==9);
        }
    });
    test("features.capability_rejection_precedes_engine_read",[]{
        const uint32_t invalid[][2]={{0x510a0,0},{0x510a0,0x07800000},{0x510a0,0x05004000},
            {0x51000,0x40000000},{0x41100,0x10000000},{0x41100,0x20000000},
            {0x41100,0x08000000},{0x41100,0x0c000000}};
        for(const auto &entry:invalid) {
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[entry[0]]=entry[1];InheritedLinkRoute route{9,9};
            IS(checkInheritedFeatures(r,power,0,route),Unsupported);CHECK(route.port==9 && route.lanes==9);
            for(auto event:r.trace.events)CHECK(event.address<0x60000);
        }
        FeatureMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);
        r.data[0x51000]=0x00200000;InheritedLinkRoute route;
        IS(checkInheritedFeatures(r,power,1,route),Unsupported);
    });
    const uint32_t addresses[]={0x510a0,0x51000,0x41100,0x60400,0x60404,0x60800,0x60840,
        0x60900,0x60940,0x600a0,0x60420,0x43208,0x78000,0x78004,0x68180,0x68280,0x70b08,0x70c08,0x70d08};
    for(auto address:addresses) {
        test("features.inaccessible_"+std::to_string(address),[=]{
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;InheritedLinkRoute route{9,9};
            IS(checkInheritedFeatures(r,power,0,route),IO);CHECK(route.port==9 && route.lanes==9);
        });
        test("features.changed_capture_"+std::to_string(address),[=]{
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);unsigned reads=0;
            r.onRead=[&](uint32_t a,uint32_t v){return a==address && ++reads==2?v^1:v;};
            InheritedLinkRoute route{9,9};IS(checkInheritedFeatures(r,power,0,route),Busy);CHECK(route.port==9 && route.lanes==9);
        });
    }
    unsigned readOps=0;
    {FeatureMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);auto before=r.operations;
     InheritedLinkRoute route;IS(checkInheritedFeatures(r,power,1,route),Ok);readOps=r.operations-before;}
    for(unsigned point=1;point<=readOps;++point)test("features.read_failure_"+std::to_string(point),[=]{
        FeatureMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);
        r.failAt=r.operations+point;InheritedLinkRoute route{9,9};
        IS(checkInheritedFeatures(r,power,1,route),IO);CHECK(route.port==9 && route.lanes==9);
    });
    test("features.required_pipe_power_and_lost_ownership",[]{
        FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);InheritedLinkRoute route{9,9};
        IS(checkInheritedFeatures(r,power,0,route),NotReady);IS(checkInheritedFeatures(r,power,2,route),Unsupported);
        CHECK(r.operations==0);IS(power.acquire(1),Ok);auto operations=r.operations;
        IS(checkInheritedFeatures(r,power,1,route),NotReady);CHECK(r.operations==operations);
        unsigned reads=0;
        r.onRead=[&](uint32_t a,uint32_t v){return a==0x45404 && ++reads==3?v&~0x800:v;};
        IS(checkInheritedFeatures(r,power,0,route),Ownership);CHECK(route.port==9 && route.lanes==9);
    });
}
struct TimingMemory : FeatureMemory {
    explicit TimingMemory(uint8_t pipe):FeatureMemory(pipe) {
        const auto step=uint32_t(pipe)*0x1000;
        data[0x60400+step]|=0x10000; // positive H, negative V
        data[0x60000+step]=data[0x60004+step]=(2999U<<16)|2879;
        data[0x60008+step]=(2959U<<16)|2927;
        data[0x6000c+step]=(1974U<<16)|1919;
        data[0x60010+step]=(1974U<<16); // unused VBLANK_START deliberately zero
        data[0x60014+step]=(1929U<<16)|1924;
        data[0x6001c+step]=(2879U<<16)|1919;
        data[0x70008+step]=0xc0000000;data[0x60410+step]=0x20;
        data[0x6007c+step]=3;
        data[0x60030+step]=0x7e00004f;data[0x60034+step]=160;
        data[0x60040+step]=79;data[0x60044+step]=120;
    }
};
static C10ActiveClock timingClock(C10Port port=C10Port::A,uint8_t lanes=4) {
    C10ActiveClock clock;clock.port=port;clock.lanes=lanes;
    clock.pll.rateKHz=540000;clock.pll.ssc=false;clock.pll.common=0x21;clock.pll.tx=0x10;
    for(unsigned i=0;i<20;++i)clock.pll.pll[i]=i>=4&&i<=8?0:pllBytes[6][i];
    return clock;
}
static void inheritedTimingTests() {
    test("timing.active_mode_route_clock_and_lnl_context_latency",[]{
        for(uint8_t pipe:{0,1})for(uint8_t port:{0,1})for(uint8_t lanes:{1,2,4}) {
            TimingMemory r(pipe);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1U<<pipe),Ok);
            r.data[0x60400+uint32_t(pipe)*0x1000]=0x82010000|((port+1)<<27)|((lanes-1)<<1);
            // Keep synthetic transport payload within the lane capacity: the
            // one-lane case is 30 Hz, and two lanes use twice the data fraction.
            if(lanes==1)r.data[0x60044+uint32_t(pipe)*0x1000]=240;
            r.data[0x60034+uint32_t(pipe)*0x1000]=lanes==4?160:80;
            r.trace.events.clear();InheritedTiming timing;
            IS(readInheritedTiming(r,power,pipe,timingClock(C10Port(port),lanes),timing),Ok);
            const auto &m=timing.mode;
            CHECK(m.width==2880 && m.height==1920 && m.hTotal==3000 && m.vTotal==1975);
            CHECK(m.hSyncStart==2928 && m.hSyncEnd==2960 && m.vSyncStart==1925 && m.vSyncEnd==1930);
            CHECK(m.pixelClockHz==(lanes==1?177750000U:355500000U) && m.hPositive && !m.vPositive);
            CHECK(timing.setContextLatency==3 && timing.transferUnit==64);
            CHECK(timing.frameStartDelay==1);
            CHECK(timing.linkM==79 && timing.linkN==(lanes==1?240U:120U) && timing.dataM==79 && timing.dataN==(lanes==4?160U:80U));
            uint32_t refresh=0;IS(refreshMilliHz(m,refresh),Ok);CHECK(refresh==(lanes==1?30000U:60000U));
            for(auto e:r.trace.events)CHECK(e.kind=='R');
        }
    });
    test("timing.clock_rounds_up_and_unused_vblank_start_is_ignored",[]{
        TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x60040]=790001;r.data[0x60044]=1200000;
        r.data[0x60010]|=65534; // not the effective start on LNL
        InheritedTiming out;IS(readInheritedTiming(r,power,0,timingClock(),out),Ok);
        // ceil(540000 * 790001 / 1200000) = ceil(355500.45) = 355501 kHz.
        CHECK(out.mode.pixelClockHz==355501000 && out.setContextLatency==3);
        r.data[0x60030]=0x0000004f; // TU field zero means 1, not absent
        IS(readInheritedTiming(r,power,0,timingClock(),out),Ok);CHECK(out.transferUnit==1);
        for(unsigned delay=1;delay<=4;++delay) {
            r.data[0x604e0]=(delay-1)<<27;
            IS(readInheritedTiming(r,power,0,timingClock(),out),Ok);CHECK(out.frameStartDelay==delay);
        }
    });
    test("timing.clock_snapshot_provenance_and_route_agreement",[]{
        for(unsigned i=0;i<7;++i) {
            TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            auto clock=timingClock();Status expected=Status::Ownership;
            if(i==0)clock.port=C10Port::B;
            if(i==1)clock.lanes=2;
            if(i==2)++clock.pll.rateKHz;
            if(i==3)clock.pll.ssc=true;
            if(i==4){clock.lanes=3;expected=Status::Invalid;}
            if(i==5){clock.port=C10Port(2);expected=Status::Unsupported;}
            if(i==6){clock.pll.pll[8]=0x20;clock.pll.ssc=true;expected=Status::Unsupported;}
            InheritedTiming out;out.mode.width=777;
            CHECK(readInheritedTiming(r,power,0,clock,out)==expected);CHECK(out.mode.width==777);
        }
    });
    struct BadTiming {uint32_t address,value;Status expected;};
    const BadTiming invalid[]={
        {0x70008,0x80000000,Status::NotReady},{0x70008,0xc0200000,Status::Unsupported},
        {0x70008,0xc0000001,Status::Unsupported},{0x70030,0x08000000,Status::Unsupported},
        {0x70030,0x00000800,Status::Unsupported},{0x70030,0x00000020,Status::Unsupported},
        {0x60410,0,Status::Unsupported},{0x60410,0x8020,Status::Unsupported},
        {0x60410,0x22,Status::Unsupported},{0x60410,0x120,Status::Unsupported},
        {0x6007c,6,Status::Unsupported},{0x6007c,0x10003,Status::Unsupported},
        {0x6001c,0,Status::Unsupported},{0x60004,0,Status::Unsupported},
        {0x60010,0,Status::Unsupported},{0x60040,0,Status::Invalid},
        {0x60044,0,Status::Invalid},{0x60030,0x7e000000,Status::Invalid},
        {0x60034,0,Status::Invalid},{0x60034,78,Status::Invalid},
        {0x60040,1000,Status::Unsupported},
        {0x60008,(2959U<<16)|2000,Status::Invalid},
        {0x60014,(1919U<<16)|1924,Status::Invalid}};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)test("timing.invalid_"+std::to_string(i),[=]{
        TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[invalid[i].address]=invalid[i].value;InheritedTiming out;out.mode.width=777;
        CHECK(readInheritedTiming(r,power,0,timingClock(),out)==invalid[i].expected);CHECK(out.mode.width==777);
    });
    const uint32_t addresses[]={0x60000,0x60004,0x60008,0x6000c,0x60010,0x60014,
        0x6001c,0x70008,0x60400,0x70030,0x60410,0x6007c,0x60030,0x60034,0x60040,0x60044,0x604e0};
    for(auto address:addresses) {
        test("timing.inaccessible_"+std::to_string(address),[=]{
            TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;InheritedTiming out;out.mode.width=777;
            IS(readInheritedTiming(r,power,0,timingClock(),out),IO);CHECK(out.mode.width==777);
        });
        test("timing.changed_capture_"+std::to_string(address),[=]{
            TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);unsigned reads=0;
            // DDI control is also read twice by the initial feature guard.
            const unsigned changed=address==0x60400?4:2;
            r.onRead=[&](uint32_t a,uint32_t v){return a==address && ++reads==changed?v^1:v;};
            InheritedTiming out;out.mode.width=777;
            IS(readInheritedTiming(r,power,0,timingClock(),out),Busy);CHECK(out.mode.width==777);
        });
    }
    unsigned operations=0;
    {TimingMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);auto before=r.operations;
     InheritedTiming out;IS(readInheritedTiming(r,power,1,timingClock(),out),Ok);operations=r.operations-before;}
    for(unsigned point=1;point<=operations;++point)test("timing.read_failure_"+std::to_string(point),[=]{
        TimingMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);
        r.failAt=r.operations+point;InheritedTiming out;out.mode.width=777;
        IS(readInheritedTiming(r,power,1,timingClock(),out),IO);CHECK(out.mode.width==777);
    });
    test("timing.late_feature_and_power_loss_are_rejected",[]{
        for(bool powerLoss:{false,true}) {
            TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            bool timingSeen=false;
            r.onRead=[&](uint32_t a,uint32_t v){
                if(a==0x60044)timingSeen=true;
                if(timingSeen && a==(powerLoss?0x45504U:0x60800U))return v|(powerLoss?1U:0x80000000U);
                return v;
            };
            InheritedTiming out;out.mode.width=777;
            CHECK(readInheritedTiming(r,power,0,timingClock(),out)==(powerLoss?Status::Unqualified:Status::Unsupported));
            CHECK(out.mode.width==777);
        }
    });
}
static InheritedTiming prefillTiming(unsigned available=52,unsigned context=3,unsigned frameDelay=1) {
    InheritedTiming timing;timing.mode=panelMode();timing.setContextLatency=uint16_t(context);
    timing.frameStartDelay=uint8_t(frameDelay);timing.mode.vTotal=timing.mode.height+context+available;
    timing.mode.vSyncStart=timing.mode.height+context;timing.mode.vSyncEnd=timing.mode.vSyncStart+1;
    return timing;
}
static void linearPrefillTests() {
    test("prefill.literal_thresholds_and_every_vblank_boundary",[]{
        const LunarLatencies latencies{{6,8,9,18,36,72},20};
        // 1 frame-start line + 2.37 translation lines + 0.92578125 WM0
        // lines = 4.29578125 lines before per-level extra latency.
        const unsigned required[]={5,6,6,7,9,13};
        for(unsigned available=1;available<60;++available) {
            LinearPrefill out;out.availableLines=999;
            const auto status=computeLinearPrefill(prefillTiming(available),192000,latencies,256,out);
            if(available<5){CHECK(status==Status::Unqualified && out.availableLines==999);continue;}
            CHECK(status==Status::Ok && out.availableLines==available);
            for(unsigned level=0;level<6;++level) {
                CHECK(out.requiredLines[level]==required[level]);
                CHECK(out.watermarks.levels[level].enabled==(available>=required[level]));
            }
            CHECK(out.sagvRequiredLines==7 && out.watermarks.sagv.enabled==(available>=7));
        }
    });
    test("prefill_actual_clock_context_and_frame_delay_affect_budget",[]{
        const LunarLatencies latencies{{6,8,9,18,36,72},20};LinearPrefill out;
        IS(computeLinearPrefill(prefillTiming(4),480000,latencies,256,out),Ok);
        CHECK(out.requiredLines[0]==4);
        IS(computeLinearPrefill(prefillTiming(4),192000,latencies,256,out),Unqualified);
        IS(computeLinearPrefill(prefillTiming(52),177749,latencies,256,out),Unqualified);
        IS(computeLinearPrefill(prefillTiming(52),177750,latencies,256,out),Ok);
        for(unsigned delay=1;delay<=4;++delay) {
            IS(computeLinearPrefill(prefillTiming(52,3,delay),192000,latencies,256,out),Ok);
            CHECK(out.requiredLines[0]==4+delay && out.sagvRequiredLines==6+delay);
        }
        auto timing=prefillTiming(7,0);timing.mode.vSyncStart=timing.mode.height+5;
        timing.mode.vSyncEnd=timing.mode.height+6;timing.setContextLatency=2;
        IS(computeLinearPrefill(timing,192000,latencies,256,out),Ok);CHECK(out.availableLines==5);
        timing.setContextLatency=3;IS(computeLinearPrefill(timing,192000,latencies,256,out),Unqualified);
    });
    test("prefill_never_reenables_ddb_or_zero_latency_disabled_levels",[]{
        LunarLatencies latencies{{6,8,9,18,36,72},20};LinearPrefill out;LinearWatermarks original;
        IS(computeLinearWatermarks(panelMode(),latencies,64,original),Ok);
        IS(computeLinearPrefill(prefillTiming(52),192000,latencies,64,out),Ok);
        for(unsigned i=0;i<6;++i)CHECK(!out.watermarks.levels[i].enabled || original.levels[i].enabled);
        CHECK(!out.watermarks.levels[5].enabled);
        latencies={{6,8,0,0,0,0},0};
        IS(computeLinearPrefill(prefillTiming(52),192000,latencies,256,out),Ok);
        for(unsigned i=2;i<6;++i)CHECK(!out.watermarks.levels[i].enabled && !out.requiredLines[i]);
        CHECK(!out.watermarks.sagv.enabled && !out.sagvRequiredLines);
    });
    test("prefill_invalid_parameters_preserve_output",[]{
        for(unsigned i=0;i<8;++i) {
            auto timing=prefillTiming();uint32_t clock=192000;LunarLatencies latencies{{6,8,9,18,36,72},20};
            if(i==0)clock=0;if(i==1)clock=652801;
            if(i==2)timing.frameStartDelay=0;if(i==3)timing.frameStartDelay=5;
            if(i==4)timing.setContextLatency=65535;if(i==5)timing.mode.pixelClockHz++;
            if(i==6)latencies.microseconds[0]=0;if(i==7)timing.mode.width=0;
            LinearPrefill out;out.availableLines=999;
            IS(computeLinearPrefill(timing,clock,latencies,256,out),Invalid);CHECK(out.availableLines==999);
        }
    });
    test("prefill_large_requirement_is_not_truncated",[]{
        auto timing=prefillTiming();timing.mode={1,1,3,30000,1,2,2,3,150000000,true,true};
        timing.setContextLatency=0;LunarLatencies latencies{{1,8197,8197,8197,8197,8197},8191};
        LinearPrefill out;out.availableLines=999;
        IS(computeLinearPrefill(timing,652800,latencies,4096,out),Ok);
        CHECK(out.requiredLines[1]>65535 && !out.watermarks.levels[1].enabled);
        // WM0's 50 lines fit the DDB, but fixed 20us translation exceeds a
        // 99-line blank. This failure must come from prefill, not WM0 encoding.
        timing.mode.vTotal=100;out.availableLines=999;
        IS(computeLinearPrefill(timing,652800,latencies,4096,out),Unqualified);CHECK(out.availableLines==999);
    });
}
struct WatermarkMemory : FeatureMemory {
    explicit WatermarkMemory(uint8_t pipe):FeatureMemory(pipe) {
        const auto step=uint32_t(pipe)*0x1000;
        data[0x70180+step]=0x84000000;data[0x70190+step]=(1919U<<16)|2879;
        data[0x7027c+step]=0x00ff0000; // MBUS-relative [0,256)
        const unsigned blocks[]={24,25,49,73,121,217},lines[]={1,1,2,3,5,9};
        for(unsigned i=0;i<6;++i)data[0x70240+step+i*4]=0x80000000|(lines[i]<<14)|blocks[i];
        data[0x70258+step]=0x80010061; // SAGV 97 blocks, four lines
        data[0x70268+step]=0x80000026; // transition 24 + 14
        data[0x7025c+step]=0x8000006f; // SAGV transition 97 + 14
        data[0x45004]=8;
    }
    void onlyWm0(uint8_t pipe=0) {
        const auto step=uint32_t(pipe)*0x1000;
        for(unsigned i=1;i<6;++i)data[0x70240+step+i*4]=0;
        data[0x70258+step]=data[0x70268+step]=data[0x7025c+step]=0;
    }
};
static LunarClocks watermarkClocks(){return {38400,614400,192000,4,15,true};}
static LunarLatencies watermarkLatencies(){return {{6,8,9,18,36,72},20};}
static void inheritedWatermarkTests() {
    test("inherited_wm.real_field_decode_and_mbus_relative_interval",[]{
        for(uint8_t pipe:{0,1})for(unsigned start:{0U,1024U,3840U}) {
            WatermarkMemory r(pipe);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1U<<pipe),Ok);
            r.data[0x7027c+uint32_t(pipe)*0x1000]=((start+255)<<16)|start;r.trace.events.clear();
            InheritedWatermarks out;
            IS(readInheritedWatermarks(r,power,pipe,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),Ok);
            CHECK(out.ddbStart==start && out.ddbEnd==start+256 && out.enabledLevels==63);
            CHECK(out.levels[0].blocks==24 && out.levels[0].lines==1 && out.levels[0].minDdbBlocks==28);
            CHECK(out.levels[5].blocks==217 && out.levels[5].lines==9 && out.levels[5].minDdbBlocks==240);
            CHECK(out.sagvQualified && out.ipcEnabled && out.sagv.blocks==97);
            CHECK(out.transition.blocks==38 && out.transition.minDdbBlocks==39);
            CHECK(out.sagvTransition.blocks==111 && out.sagvTransition.minDdbBlocks==112);
            CHECK(out.required.availableLines==52 && out.required.requiredLines[0]==5);
            for(auto e:r.trace.events)CHECK(e.kind=='R');
        }
    });
    test("inherited_wm.disabled_levels_do_not_claim_power_policy",[]{
        WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);r.onlyWm0();
        r.data[0x45004]=0;
        for(unsigned i=1;i<6;++i)r.data[0x70240+i*4]=0x7fffffff; // inactive stale fields
        InheritedWatermarks out;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),Ok);
        CHECK(out.enabledLevels==1 && !out.sagvQualified && !out.sagv.enabled && !out.ipcEnabled);
        for(unsigned i=1;i<6;++i)CHECK(!out.levels[i].enabled);
    });
    test("inherited_wm.actual_wm0_prefill_can_exceed_computed_minimum",[]{
        WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);r.onlyWm0();
        r.data[0x7027c]=0x03ff0000;r.data[0x70240]=0x800501e1; // 20 lines, 481 blocks
        InheritedWatermarks out;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),Ok);
        CHECK(out.required.requiredLines[0]==22 && out.required.watermarks.levels[0].lines==1);
        out.ddbEnd=777;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(8),watermarkClocks(),watermarkLatencies(),out),Unqualified);
        CHECK(out.ddbEnd==777);
    });
    struct BadWatermark {uint32_t address,value;Status expected;};
    const BadWatermark invalid[]={
        {0x70180,0x84000200,Status::Unsupported},{0x70180,0x04000000,Status::Unsupported},
        {0x70280,0x80000000,Status::Unsupported},{0x70380,0x80000000,Status::Unsupported},
        {0x70480,0x80000000,Status::Unsupported},{0x70580,0x80000000,Status::Unsupported},
        {0x70080,0x27,Status::Unsupported},{0x7018c,1,Status::Unsupported},
        {0x701a4,1,Status::Unsupported},{0x70190,0,Status::Ownership},
        {0x7027c,0,Status::NotReady},{0x7027c,0x00ff0100,Status::Unqualified},
        {0x7027c,0x10ff0000,Status::Unsupported},{0x7027c,0x00ff1000,Status::Unsupported},
        {0x70240,0,Status::NotReady},{0x70240,0x80004017,Status::Unqualified},
        {0x70240,0x80000018,Status::Unqualified},{0x70240,0x80400018,Status::Unsupported},
        {0x70240,0xc0004018,Status::Unsupported},{0x70240,0xa0004018,Status::Unsupported},
        {0x70240,0x800040f0,Status::Unqualified}, // actual DDB safety margin exceeds 256
        {0x70244,0,Status::Unqualified},{0x70248,0x80004031,Status::Unqualified},
        {0x70250,0x80014048,Status::Unqualified},{0x70254,0x800240d8,Status::Unqualified},
        {0x70258,0x80010060,Status::Unqualified},{0x70258,0,Status::Unqualified},
        {0x70268,0x80000025,Status::Unqualified},{0x70268,0x80004026,Status::Unqualified},
        {0x7025c,0x8000006e,Status::Unqualified},{0x45004,0,Status::Unqualified}};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)test("inherited_wm.invalid_"+std::to_string(i),[=]{
        WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[invalid[i].address]=invalid[i].value;InheritedWatermarks out;out.ddbEnd=777;
        CHECK(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),watermarkLatencies(),out)==invalid[i].expected);
        CHECK(out.ddbEnd==777);
    });
    test("inherited_wm_enabled_level_must_fit_prefill_and_latency",[]{
        WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        InheritedWatermarks out;out.ddbEnd=777;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(12),watermarkClocks(),watermarkLatencies(),out),Unqualified);
        CHECK(out.ddbEnd==777);r.data[0x70254]=0;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(12),watermarkClocks(),watermarkLatencies(),out),Ok);
        CHECK(out.enabledLevels==31);
        auto latency=watermarkLatencies();latency.sagvBlockUs=0;out.ddbEnd=777;
        IS(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),latency,out),Unqualified);CHECK(out.ddbEnd==777);
    });
    const uint32_t addresses[]={0x70180,0x70280,0x70380,0x70480,0x70580,0x70080,0x70190,0x7018c,
        0x701a4,0x7027c,0x70240,0x70244,0x70248,0x7024c,0x70250,0x70254,0x70258,0x70268,0x7025c,0x45004};
    for(auto address:addresses) {
        test("inherited_wm.inaccessible_"+std::to_string(address),[=]{
            WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;InheritedWatermarks out;out.ddbEnd=777;
            IS(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),IO);CHECK(out.ddbEnd==777);
        });
        test("inherited_wm.changed_capture_"+std::to_string(address),[=]{
            WatermarkMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);unsigned reads=0;
            r.onRead=[&](uint32_t a,uint32_t v){return a==address && ++reads==2?v^1:v;};
            InheritedWatermarks out;out.ddbEnd=777;
            IS(readInheritedWatermarks(r,power,0,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),Busy);CHECK(out.ddbEnd==777);
        });
    }
    unsigned operations=0;
    {WatermarkMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);auto before=r.operations;
     InheritedWatermarks out;IS(readInheritedWatermarks(r,power,1,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),Ok);operations=r.operations-before;}
    for(unsigned point=1;point<=operations;++point)test("inherited_wm.read_failure_"+std::to_string(point),[=]{
        WatermarkMemory r(1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(2),Ok);
        r.failAt=r.operations+point;InheritedWatermarks out;out.ddbEnd=777;
        IS(readInheritedWatermarks(r,power,1,prefillTiming(),watermarkClocks(),watermarkLatencies(),out),IO);CHECK(out.ddbEnd==777);
    });
    test("latency.inaccessible_registers_do_not_become_latency_data",[]{
        for(auto address:{0x45780,0x45784,0x45788,0x4578c}) {
            WellMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;LunarLatencies out{{7,7,7,7,7,7},7};
            IS(readLunarLatencies(r,power,out),IO);CHECK(out.microseconds[0]==7 && out.sagvBlockUs==7);
        }
    });
}
struct QueueMemory : FullWellMemory {
    unsigned remaining=0;bool stuck=false,landQueueFailure=false,resumeBusy=true;
    uint32_t queueBase;
    explicit QueueMemory(unsigned pipe=0):queueBase(0x5f000+pipe*0x400) {
        data[0x45250]=0x1111;data[queueBase+0x78]=0xa0000100;
        data[queueBase+0x98]=0x80000003;
        onRead=[this](uint32_t address,uint32_t value) {
            if(address==queueBase+0x98 && (data[queueBase+0x78]&1) && !stuck && remaining)
                if(!--remaining){data[address]=value&~0x80000000U;return data[address];}
            return value;
        };
    }
    Status write32(uint32_t address,uint32_t value) override {
        if(address==0x45404) return FullWellMemory::write32(address,value);
        CHECK(address==queueBase+0x78); // no queue reset, pointer or event writes
        const bool failed=fault();trace.push(failed?'E':'W',address,value);
        if(!failed || landQueueFailure) {
            data[address]=value;
            if(value&1) remaining=3;
            else if(resumeBusy) data[queueBase+0x98]=0x80000003;
        }
        return failed?Status::IO:Status::Ok;
    }
};
static void flipQueueTests() {
    test("flipq.wall_deadline_accepts_final_success_and_bounds_slow_failed_reads",[]{
        for(bool ready:{false,true}) {
            QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            auto read=r.onRead;
            r.onRead=[&](uint32_t address,uint32_t value) {
                if(address==r.queueBase+0x98 && (r.data[r.queueBase+0x78]&1)) {
                    delay.elapsed+=1001;return ready?uint32_t(0):0x80000000U;
                }
                return read(address,value);
            };
            FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});
            CHECK(pause.acquire()==(ready?Status::Ok:Status::Timeout));
            CHECK(pause.state()==(ready?FlipQueuePauseState::Held:FlipQueuePauseState::Faulted));
            CHECK(delay.waits.empty());
        }
    });

    for(unsigned pipe=0;pipe<4;++pipe)test("flipq.pause_restore_pipe_"+std::to_string(pipe),[=]{
        QueueMemory r(pipe);Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(uint8_t(1U<<pipe)),Ok);
        r.trace.events.clear();FlipQueuePause pause(r,delay,core,power,uint8_t(pipe),{true,540000,20});
        IS(pause.acquire(),Ok);CHECK(pause.state()==FlipQueuePauseState::Held && pause.timeoutUs()==1000);
        CHECK(delay.elapsed==20 && r.data[r.queueBase+0x78]==0xa0000101);
        IS(pause.ready(),Ok);IS(pause.acquire(),Busy);CHECK(!pause.restoreAttempted());
        IS(pause.restore(),Ok);CHECK(pause.state()==FlipQueuePauseState::Empty && r.data[r.queueBase+0x78]==0xa0000100);
        CHECK(r.data[r.queueBase+0x98]==0x80000003); // resumed work may execute immediately
        CHECK(r.trace.values(r.queueBase+0x78)==std::vector<uint32_t>({0xa0000101,0xa0000100}));
        IS(pause.ready(),NotReady);IS(pause.restore(),Ok);
        // A fresh acquire retains the same protocol after a complete restore.
        IS(pause.acquire(),Ok);IS(pause.restore(),Ok);
    });
    test("flipq.preserve_inherited_preempt_without_writes",[]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[r.queueBase+0x78]|=1;r.data[r.queueBase+0x98]=3;r.trace.events.clear();
        FlipQueuePause pause(r,delay,core,power,0,{true,652800,65535});IS(pause.acquire(),Ok);
        CHECK(pause.timeoutUs()==66000);IS(pause.restore(),Ok);
        CHECK(r.data[r.queueBase+0x78]==0xa0000101 && r.trace.writes(r.queueBase+0x78)==0);
    });
    test("flipq.timeout_retains_preempt_until_busy_clears",[]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);r.stuck=true;
        FlipQueuePause pause(r,delay,core,power,0,{true,540000,1620});
        IS(pause.acquire(),Timeout);CHECK(delay.elapsed==2000 && pause.state()==FlipQueuePauseState::Faulted);
        IS(pause.ready(),NotReady);IS(pause.restore(),Busy);CHECK(r.data[r.queueBase+0x78]&1);
        r.stuck=false;IS(pause.restore(),Busy);IS(pause.restore(),Busy);IS(pause.restore(),Ok);
    });
    test("flipq.lost_preempt_is_not_a_successful_restore",[]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});IS(pause.acquire(),Ok);
        r.data[r.queueBase+0x78]&=~1U;IS(pause.ready(),Ownership);
        IS(pause.restore(),Ownership);IS(pause.restore(),Ownership);CHECK(!pause.restoreAttempted());
        r.data[r.queueBase+0x78]|=1;IS(pause.restore(),Ok);
    });
    test("flipq.competing_control_and_dmc_changes_are_not_overwritten",[]{
        for(unsigned variant=0;variant<3;++variant) {
            QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});IS(pause.acquire(),Ok);
            if(variant==0)r.data[r.queueBase+0x78]^=0x20000000;
            if(variant==1)r.data[0x45250]^=1;
            if(variant==2)core.status=Status::Ownership;
            const auto writes=r.trace.writes(r.queueBase+0x78);
            IS(pause.ready(),Ownership);IS(pause.restore(),Ownership);
            CHECK(r.trace.writes(r.queueBase+0x78)==writes);
        }
    });
    test("flipq.disabled_dmc_requires_idle_before_any_write",[]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x45250]&=~1U;FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});
        IS(pause.acquire(),NotReady);CHECK(pause.state()==FlipQueuePauseState::Empty && !r.trace.writes(r.queueBase+0x78));
        r.data[r.queueBase+0x98]=0;IS(pause.acquire(),Ok);IS(pause.restore(),Ok);
    });
    test("flipq.disabled_dmc_needs_no_firmware_assumption_or_commands",[]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x45250]&=~1U;r.data[r.queueBase+0x98]=3;r.trace.events.clear();
        FlipQueuePause pause(r,delay,core,power,0,{});IS(pause.acquire(),Ok);
        CHECK(pause.timeoutUs()==0 && delay.elapsed==0);IS(pause.ready(),Ok);
        r.data[0x45250]|=1;IS(pause.ready(),Ownership);IS(pause.restore(),Ownership);
        r.data[0x45250]&=~1U;IS(pause.restore(),Ok);
        CHECK(!r.trace.writes(r.queueBase+0x78) && r.data[r.queueBase+0x78]==0xa0000100);
    });
    for(unsigned variant=0;variant<8;++variant)test("flipq.invalid_prerequisite_"+std::to_string(variant),[=]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        FlipQueueProfile profile{true,540000,20};uint8_t pipe=0;Status expected=Status::Unqualified;
        switch(variant) {
            case 0:profile.firmwareQualified=false;break;
            case 1:profile.cdclkKHz=0;break;
            case 2:profile.cdclkKHz=652801;break;
            case 3:pipe=4;expected=Status::Unsupported;break;
            case 4:pipe=1;expected=Status::NotReady;break;
            case 5:r.data[0x510a0]=0x07800000;expected=Status::Unsupported;break;
            case 6:r.data[0x51000]=1U<<30;expected=Status::Unsupported;break;
            case 7:core.status=Status::Ownership;expected=Status::Ownership;break;
        }
        r.trace.events.clear();FlipQueuePause pause(r,delay,core,power,pipe,profile);
        CHECK(pause.acquire()==expected);CHECK(pause.state()==FlipQueuePauseState::Empty);
        CHECK(std::none_of(r.trace.events.begin(),r.trace.events.end(),[](Event e){return e.address>=0x5f000 && e.address<0x60000;}));
    });
    for(auto address:{0x510a0U,0x51000U,0x45250U,0x5f078U,0x5f098U})test("flipq.inaccessible_"+std::to_string(address),[=]{
        QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[address]=0xffffffff;FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});
        IS(pause.acquire(),IO);CHECK(!r.trace.writes(r.queueBase+0x78));
    });
    unsigned acquireOps=0,restoreOps=0;
    {QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
     FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});auto before=r.operations;
     IS(pause.acquire(),Ok);acquireOps=r.operations-before;before=r.operations;
     IS(pause.restore(),Ok);restoreOps=r.operations-before;}
    for(bool landed:{false,true})for(unsigned point=1;point<=acquireOps;++point)
        test("flipq.acquire_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.failAt=r.operations+point;r.landQueueFailure=landed;
            FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});IS(pause.acquire(),IO);
            IS(pause.ready(),NotReady);r.failAt=0;
            Status status=Status::Busy;for(unsigned i=0;i<4 && status==Status::Busy;++i)status=pause.restore();
            CHECK(status==Status::Ok && pause.state()==FlipQueuePauseState::Empty && r.data[r.queueBase+0x78]==0xa0000100);
        });
    for(bool landed:{false,true})for(unsigned point=1;point<=restoreOps;++point)
        test("flipq.restore_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            QueueMemory r;Clock delay;CoreLease core;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            FlipQueuePause pause(r,delay,core,power,0,{true,540000,20});IS(pause.acquire(),Ok);
            r.failAt=r.operations+point;r.landQueueFailure=landed;IS(pause.restore(),IO);
            CHECK(pause.state()==FlipQueuePauseState::Faulted);IS(pause.ready(),NotReady);r.failAt=0;
            IS(pause.restore(),Ok);CHECK(r.data[r.queueBase+0x78]==0xa0000100);
        });
}
struct BandwidthMemory : WellMemory {
    explicit BandwidthMemory(unsigned channels=8,unsigned count=3) {
        data[0x510a0]=0x05000004;data[0x45700]=(count<<8)|(channels<<4)|2;
        for(unsigned i=0;i<count;++i) {
            // 800/1600/3200 MHz, tRP=tRCD=20, tRDPRE=10, tRAS=40.
            data[0x45710+8*i]=0x14140000|(48U<<(i%3));data[0x45714+8*i]=0x280a;
        }
    }
};
static void lunarBandwidthTests() {
    test("bandwidth.literal_lpddr_channels_and_qgv_capacities",[]{
        const unsigned channelCounts[]={1,2,4,8};
        const unsigned expected[][3]={{1393,2787,3840},{2700,5400,7680},
                                      {5084,10169,15360},{10169,20338,30720}};
        for(unsigned row=0;row<4;++row) {
            BandwidthMemory r(channelCounts[row]);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.trace.events.clear();LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);
            CHECK(info.channels==channelCounts[row] && info.count==3);
            for(unsigned i=0;i<3;++i) {
                const auto &p=info.points[i];CHECK(p.dclkMHz==(800U<<i));
                CHECK(p.availableMBps==expected[row][i] && p.peakMBps==channelCounts[row]*2*(800U<<i));
                CHECK(p.trp==20 && p.trcd==20 && p.trdpre==10 && p.tras==40);
            }
            CHECK(std::none_of(r.trace.events.begin(),r.trace.events.end(),[](Event e){return e.kind=='W';}));
        }
    });
    test("bandwidth.qgv_count_bounds_and_no_unused_table_reads",[]{
        for(unsigned count=1;count<=8;++count) {
            BandwidthMemory r(8,count);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.trace.events.clear();LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);CHECK(info.count==count);
            for(const auto &e:r.trace.events) if(e.address>=0x45710 && e.address<0x45780)
                CHECK(e.address<0x45710+8*count);
        }
    });
    test("bandwidth.rounded_dclk_nine_bit_tras_and_soc_cap",[]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x45710]=0x14140031;r.data[0x45714]=0x1000a;r.data[0x45720]=0x14140180;
        LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);
        CHECK(info.points[0].dclkMHz==817 && info.points[0].tras==256);
        CHECK(info.points[2].dclkMHz==6400 && info.points[2].availableMBps==38000);
    });
    test("bandwidth_linear_demand_vtd_and_sagv_policy",[]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);
        const uint32_t clocks[]={288000,0,0,0};LinearBandwidthDemand demand{};
        IS(qualifyLinearRamBandwidth(info,1,clocks,false,true,demand),Ok);
        CHECK(demand.requiredMBps==1152 && demand.point==0 && demand.availableMBps==10169 &&
              demand.pmDemandBandwidth==128 && demand.sagvAllowed);
        IS(qualifyLinearRamBandwidth(info,1,clocks,true,true,demand),Ok);
        CHECK(demand.requiredMBps==1210);
        IS(qualifyLinearRamBandwidth(info,1,clocks,true,false,demand),Ok);
        CHECK(demand.pmDemandBandwidth==65535 && !demand.sagvAllowed &&
              demand.point==2 && demand.availableMBps==30720);
        // Derived fields are recomputed; forged capacity cannot authorize a mode.
        for(auto &p:info.points){p.availableMBps=0xffffffff;p.peakMBps=0xffffffff;}
        const uint32_t excessive[]={2000000,2000000,2000000,2000000};
        demand.requiredMBps=99;IS(qualifyLinearRamBandwidth(info,15,excessive,false,false,demand),Unqualified);
        CHECK(demand.requiredMBps==99);
    });
    test("bandwidth_selection_thresholds_all_pipe_masks",[]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);
        for(unsigned mask=1;mask<16;++mask)for(bool vtd:{false,true}) {
            uint32_t clocks[4]{};unsigned n=0;
            for(unsigned p=0;p<4;++p)if(mask&(1U<<p)){clocks[p]=1000000;++n;}
            LinearBandwidthDemand demand{};IS(qualifyLinearRamBandwidth(info,uint8_t(mask),clocks,vtd,true,demand),Ok);
            const unsigned expected=n*(vtd?4200:4000);
            CHECK(demand.requiredMBps==expected && demand.point==(expected<=10169?0:1));
        }
        // Two planes split an exact rate at the lowest point's capacity.
        for(unsigned rate:{10168000U,10169000U,10169004U}) {
            uint32_t clocks[]={rate/8,rate/4-rate/8,0,0};LinearBandwidthDemand demand{};
            IS(qualifyLinearRamBandwidth(info,3,clocks,false,true,demand),Ok);
            CHECK(demand.point==(rate<=10169000?0:1));
        }
        // Equal capacities retain the first point, as in the reference search.
        info.points[1]=info.points[0];const uint32_t low[]={1,0,0,0};LinearBandwidthDemand demand{};
        IS(qualifyLinearRamBandwidth(info,1,low,true,true,demand),Ok);CHECK(demand.point==0 && demand.requiredMBps==1);
    });
    test("bandwidth_sagv_disable_negotiates_actual_pmdemand_request",[]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);
        const uint32_t clocks[]={288000,0,0,0};LinearBandwidthDemand bandwidth{};
        IS(qualifyLinearRamBandwidth(info,1,clocks,true,false,bandwidth),Ok);
        DemandModel pmRegisters;PmDemand pm(pmRegisters,delay,true);
        pmRegisters.data[0x45230]=0x1234d9bc;pmRegisters.data[0x45234]=0x28ea1ced;
        PmDemandParams inherited{};IS(pm.read(inherited),Ok);auto requested=inherited;
        requested.qclkBandwidth=bandwidth.pmDemandBandwidth;requested.qclkIndex=0;
        IS(pm.pre(inherited,requested,true),Ok);
        CHECK(pmRegisters.data[0x45230]==0xffffd9bc && pmRegisters.data[0x45234]==0x28ea1ced);
        CHECK(pmRegisters.requests==1);
        // The inherited QCLK index is retained by pre; post lets firmware choose.
        IS(pm.post(requested),Ok);CHECK(pmRegisters.data[0x45230]==0xffffd0bc && pmRegisters.requests==2);
        PmDemandParams observed{};IS(pm.read(observed),Ok);
        CHECK(observed.qclkBandwidth==65535 && observed.pipes==inherited.pipes &&
              observed.dbufs==inherited.dbufs && observed.phys==inherited.phys &&
              observed.plls==inherited.plls && observed.cdclkMHz==inherited.cdclkMHz &&
              observed.ddiMHz==inherited.ddiMHz && observed.scalers==inherited.scalers);
    });
    test("bandwidth_input_rejection_preserves_output",[]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);LinearBandwidthDemand demand{};
        demand.requiredMBps=99;uint32_t clocks[]={288000,0,0,0};
        IS(qualifyLinearRamBandwidth(info,0,clocks,true,true,demand),Invalid);
        IS(qualifyLinearRamBandwidth(info,16,clocks,true,true,demand),Invalid);
        IS(qualifyLinearRamBandwidth(info,1,nullptr,true,true,demand),Invalid);
        IS(qualifyLinearRamBandwidth(info,3,clocks,true,true,demand),Unqualified);
        clocks[1]=1;IS(qualifyLinearRamBandwidth(info,1,clocks,true,true,demand),Invalid);
        clocks[1]=0;clocks[0]=2000001;IS(qualifyLinearRamBandwidth(info,1,clocks,true,true,demand),Unqualified);
        clocks[0]=288000;info.count=9;IS(qualifyLinearRamBandwidth(info,1,clocks,true,true,demand),Unsupported);
        CHECK(demand.requiredMBps==99);
    });
    for(unsigned variant=0;variant<18;++variant) test("bandwidth.invalid_register_"+std::to_string(variant),[=]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        Status expected=Status::Unsupported;
        switch(variant) {
            case 0:r.data[0x510a0]=0x07800000;break;
            case 1:r.data[0x45700]=0x380;break; // DDR4 not qualified on LNL
            case 2:r.data[0x45700]=0x302;break; // no channels
            case 3:r.data[0x45700]=0x332;break; // non-power-of-two channels
            case 4:r.data[0x45700]=0x3f2;break; // Xe3p saturated encoding
            case 5:r.data[0x45700]=0x082;break;
            case 6:r.data[0x45700]=0x982;break;
            case 7:r.data[0x45700]=0x1382;break; // Xe3p ECC
            case 8:r.data[0x45714]|=0x20000;break;
            case 9:r.data[0x45710]&=0xffff0000;expected=Status::Unqualified;break;
            case 10:r.data[0x45710]&=0xff00ffff;expected=Status::Unqualified;break;
            case 11:r.data[0x45710]&=0x00ffffff;expected=Status::Unqualified;break;
            case 12:r.data[0x45714]&=0xffffff00;expected=Status::Unqualified;break;
            case 13:r.data[0x45714]&=255;expected=Status::Unqualified;break;
            case 14:r.data[0x45710]|=65535;expected=Status::Unqualified;break;
            case 15:r.data[0x45504]|=1;expected=Status::Unqualified;break;
            case 16:r.data[0x45404]&=~0x800U;expected=Status::Ownership;break;
            case 17:IS(power.restore(),Ok);expected=Status::NotReady;break;
        }
        LunarMemoryInfo info{};info.count=99;CHECK(readLunarMemoryInfo(r,power,info)==expected);CHECK(info.count==99);
    });
    const uint32_t fields[]={0x510a0,0x45700,0x45710,0x45714,0x45718,0x4571c,0x45720,0x45724};
    for(auto address:fields) {
        test("bandwidth.inaccessible_"+std::to_string(address),[=]{
            BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            r.data[address]=0xffffffff;LunarMemoryInfo info{};info.count=99;
            IS(readLunarMemoryInfo(r,power,info),IO);CHECK(info.count==99);
        });
        test("bandwidth.changing_"+std::to_string(address),[=]{
            BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);unsigned reads=0;
            r.onRead=[&](uint32_t a,uint32_t value){return a==address && ++reads==2?value^(address==0x45700?0x100:1):value;};
            LunarMemoryInfo info{};info.count=99;IS(readLunarMemoryInfo(r,power,info),Busy);CHECK(info.count==99);
        });
    }
    unsigned operations=0;
    {BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);auto before=r.operations;
     LunarMemoryInfo info{};IS(readLunarMemoryInfo(r,power,info),Ok);operations=r.operations-before;}
    for(unsigned point=1;point<=operations;++point)test("bandwidth.read_failure_"+std::to_string(point),[=]{
        BandwidthMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.trace.events.clear();r.failAt=r.operations+point;LunarMemoryInfo info{};info.count=99;
        IS(readLunarMemoryInfo(r,power,info),IO);CHECK(info.count==99);
        CHECK(std::none_of(r.trace.events.begin(),r.trace.events.end(),[](Event e){return e.kind=='W';}));
    });
}
struct GlobalMemory : FullWellMemory {
    GlobalMemory(uint8_t powered=15,uint8_t active=15,bool joined=false) {
        data[0x45400]=0xa;data[0x45404]=0x80000005;
        const uint32_t requests[]={0x800,0x2000,0x8000,0x20000};
        for(unsigned pipe=0;pipe<4;++pipe) {
            if(powered&(1U<<pipe)){data[0x45400]|=requests[pipe];data[0x45404]|=requests[pipe]>>1;}
            const unsigned step=pipe*0x1000;
            data[0x70008+step]=active&(1U<<pipe)?0xc0000000:0;
            if(active&(1U<<pipe)) {
                data[0x70180+step]=0x84000000;
                const unsigned start=pipe>=2?256:0;
                data[0x7027c+step]=((start+255)<<16)|start;
            }
        }
        data[0x4438c]=joined?0xc0000000|(active==2?0x04000000:0):0x1c000000;
        for(auto address:{0x45008,0x44fe8,0x44300,0x44304})data[address]=0xc0000000;
    }
};
static void globalDdbTests() {
    test("ddb.nonjoined_all_pipe_combinations_and_physical_bus_offsets",[]{
        for(uint8_t active=1;active<16;++active)for(uint8_t powered:{active,uint8_t(15)}) {
            GlobalMemory r(powered,active);Clock delay;InheritedPower power(r,delay);IS(power.acquire(powered),Ok);
            r.trace.events.clear();GlobalDdb out;IS(readGlobalDdb(r,power,out),Ok);
            CHECK(out.activePipes==active && out.presentPipes==15 && out.poweredPipes==powered && !out.joined);
            const unsigned expected[]={0,2048,2304,256};
            for(unsigned pipe=0;pipe<4;++pipe) {
                const auto &range=out.allocations[pipe][0];
                if(active&(1U<<pipe))CHECK(range.physicalStart==expected[pipe] && range.physicalEnd==expected[pipe]+256 && range.enabled);
                else CHECK(!range.physicalEnd);
            }
            for(auto e:r.trace.events) {
                CHECK(e.kind=='R');
                if(e.address>=0x70000 && e.address<0x74000)CHECK(powered&(1U<<((e.address-0x70000)/0x1000)));
            }
        }
    });
    test("ddb.joined_routes_full_extent_and_slice_coverage",[]{
        for(uint8_t pipe:{0,1})for(bool automatic:{false,true}) {
            GlobalMemory r(15,1U<<pipe,true);Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
            if(automatic)r.data[0x4438c]|=0x1c000000;
            r.data[0x7027c+uint32_t(pipe)*0x1000]=0x0fff0000;
            GlobalDdb out;IS(readGlobalDdb(r,power,out),Ok);
            CHECK(out.joined && out.usedSlices==15 && out.poweredSlices==15);
            CHECK(out.allocations[pipe][0].physicalStart==0 && out.allocations[pipe][0].physicalEnd==4096);
        }
    });
    test("ddb.inactive_and_fused_pipes_never_become_live_allocations",[]{
        GlobalMemory r(1,1);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        for(unsigned pipe=1;pipe<4;++pipe)r.data[0x70008+pipe*0x1000]=0xffffffff;
        GlobalDdb out;IS(readGlobalDdb(r,power,out),Ok);CHECK(out.activePipes==1);
        GlobalMemory all;Clock secondDelay;InheritedPower secondPower(all,secondDelay);
        all.data[0x51000]=0x10000000;all.data[0x72008]=0xffffffff;
        IS(secondPower.acquire(11),Ok);IS(readGlobalDdb(all,secondPower,out),Ok);
        CHECK(out.presentPipes==11 && out.poweredPipes==11 && out.activePipes==11);
        for(auto e:all.trace.events)CHECK(e.address<0x72000 || e.address>=0x73000);
        GlobalMemory inactive(15,1);Clock thirdDelay;InheritedPower thirdPower(inactive,thirdDelay);
        inactive.data[0x7327c]=0x00ff0000;inactive.data[0x73180]=0x84000000;
        IS(thirdPower.acquire(15),Ok);IS(readGlobalDdb(inactive,thirdPower,out),Ok);
        CHECK(!out.allocations[3][0].physicalEnd); // disabled pipe's stale plane
    });
    test("ddb.unowned_powered_pipe_and_new_powerup_are_not_probed",[]{
        GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);r.trace.events.clear();
        GlobalDdb out;out.activePipes=99;
        IS(readGlobalDdb(r,power,out),Ownership);CHECK(out.activePipes==99);
        for(auto e:r.trace.events)CHECK(e.address<0x70000);
        GlobalMemory later(1,1);Clock secondDelay;InheritedPower secondPower(later,secondDelay);IS(secondPower.acquire(1),Ok);
        later.onRead=[&](uint32_t a,uint32_t v){if(a==0x70008){later.data[0x45400]|=0x2000;later.data[0x45404]|=0x1000;}return v;};
        IS(readGlobalDdb(later,secondPower,out),Ownership);CHECK(out.activePipes==99);
        for(auto e:later.trace.events)CHECK(e.address<0x71000 || e.address>=0x72000);
    });
    struct BadDdb {uint32_t address,value;Status expected;};
    const BadDdb invalid[]={
        {0x7327c,0x01fe00ff,Status::Ownership}, // D overlaps A by one block
        {0x7227c,0x01fe00ff,Status::Ownership}, // C overlaps B
        {0x7037c,0x00ff0000,Status::Ownership}, // dormant/linked plane reservation
        {0x7017c,0x00ff0000,Status::Ownership}, // disabled cursor reservation
        {0x70080,0x27,Status::Unqualified},{0x7027c,0,Status::Unqualified},
        {0x7027c,0x00ff0100,Status::Unqualified},{0x7027c,0x08000000,Status::Unqualified},
        {0x7027c,0x10ff0000,Status::Unsupported},{0x7027c,0x00ff1000,Status::Unsupported},
        {0x4438c,0x40000000,Status::Unsupported},{0x4438c,0xc0000000,Status::Unsupported},
        {0x45008,0,Status::NotReady},{0x44300,0,Status::NotReady},
        {0x44fe8,0x40000000,Status::Busy},{0x44304,0x80000000,Status::Busy},
        {0x70008,0x80000000,Status::Busy},{0x73008,0x40000000,Status::Busy}};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)test("ddb.invalid_"+std::to_string(i),[=]{
        GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
        r.data[invalid[i].address]=invalid[i].value;GlobalDdb out;out.activePipes=99;
        CHECK(readGlobalDdb(r,power,out)==invalid[i].expected);CHECK(out.activePipes==99);
    });
    test("ddb.joined_selection_and_cross_slice_boundary",[]{
        GlobalMemory r(15,1,true);Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
        r.data[0x4438c]=0xc4000000;GlobalDdb out;out.activePipes=99;
        IS(readGlobalDdb(r,power,out),Ownership);CHECK(out.activePipes==99);
        r.data[0x4438c]=0xc0000000;r.data[0x7027c]=0x05ff0200;r.data[0x44fe8]=0;
        IS(readGlobalDdb(r,power,out),NotReady);CHECK(out.activePipes==99);
        r.data[0x44fe8]=0xc0000000;IS(readGlobalDdb(r,power,out),Ok);CHECK(out.usedSlices==3);
        r.data[0x70008]=0;IS(readGlobalDdb(r,power,out),NotReady);
    });
    std::vector<uint32_t> addresses={0x4438c,0x45008,0x44fe8,0x44300,0x44304};
    for(unsigned pipe=0;pipe<4;++pipe)for(unsigned base:{0x70008,0x70180,0x70280,0x70380,0x70480,0x70580,0x70080,
        0x7027c,0x7037c,0x7047c,0x7057c,0x7067c,0x7017c})addresses.push_back(base+pipe*0x1000);
    for(auto address:addresses) {
        test("ddb.inaccessible_"+std::to_string(address),[=]{
            GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
            r.data[address]=0xffffffff;GlobalDdb out;out.activePipes=99;
            IS(readGlobalDdb(r,power,out),IO);CHECK(out.activePipes==99);
        });
        test("ddb.changed_capture_"+std::to_string(address),[=]{
            GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);unsigned reads=0;
            r.onRead=[&](uint32_t a,uint32_t v){return a==address && ++reads==2?v^1:v;};
            GlobalDdb out;out.activePipes=99;IS(readGlobalDdb(r,power,out),Busy);CHECK(out.activePipes==99);
        });
    }
    unsigned operations=0;
    {GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);auto before=r.operations;
     GlobalDdb out;IS(readGlobalDdb(r,power,out),Ok);operations=r.operations-before;}
    for(unsigned point=1;point<=operations;++point)test("ddb.read_failure_"+std::to_string(point),[=]{
        GlobalMemory r;Clock delay;InheritedPower power(r,delay);IS(power.acquire(15),Ok);
        r.failAt=r.operations+point;GlobalDdb out;out.activePipes=99;
        IS(readGlobalDdb(r,power,out),IO);CHECK(out.activePipes==99);
    });
}
struct HandoffFixture {
    alignas(4096) uint32_t sourcePixels[1024]{},ramPixels[1024]{},consolePixels[1024]{};
    Scanout geometry{0x2000800000,512,256,61,2,32,PixelFormat::XRGB8888};
    IOBufferMemoryDescriptor *firmware=nullptr;
    IOMemoryMap *source=nullptr;
    BigSurfGpu::Controller controller;
    RamHandoff handoff{controller};
    Clock clock;PlaneMemory registers{0,clock};ScanoutLease lease;
    InheritedPlane plane{registers,clock,lease,0};
    HandoffFixture() {
        auto &m=ApertureTest::model();m={};
        for(unsigned i=0;i<1024;++i)sourcePixels[i]=0x12340000+i;
        m.address=reinterpret_cast<uintptr_t>(sourcePixels);m.physical=geometry.base;
        firmware=new IOBufferMemoryDescriptor(4096);source=firmware->map(kIOMapAnywhere);
        m.address=reinterpret_cast<uintptr_t>(ramPixels);m.physical=0;
        registers.data[0x70188]=4;registers.data[0x70190]=0x0001003c;
        registers.data[0x6001c]=0x003c0001;registers.data[0x60000]=0x004f003c;registers.data[0x6000c]=0x00030001;
    }
    ~HandoffFixture() { source->release();firmware->release(); }
    Status prepare() { return handoff.prepare(geometry,0x800000,source); }
    Status commit(PlaneRetirement &out) {
        controller.inFramebufferGate=true;auto result=handoff.commit(plane,1000,out);
        controller.inFramebufferGate=false;return result;
    }
    Status returnToFirmware(PlaneRetirement &out) {
        controller.inFramebufferGate=true;auto result=handoff.returnToInherited(plane,1000,out);
        controller.inFramebufferGate=false;return result;
    }
    ConsoleVideo video(uint64_t address) { return {address,256,61,2,32,1,0,512,0}; }
    Status detached() {
        const auto address=source->getVirtualAddress();
        return handoff.observeInheritedConsole(video(address),source,address,0);
    }
};
static void handoffTests() {
    test("handoff_commit_reads_nothing_from_the_inherited_source_map",[]{
        // #36 K4: the source map's bytes are inaccessible (PROT_NONE). Any read
        // of the old BAR2 image during prepare/commit/return faults the test.
        HandoffFixture f;
        void *guard=mmap(nullptr,4096,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0);
        CHECK(guard!=MAP_FAILED);
        auto &m=ApertureTest::model();
        m.address=reinterpret_cast<uintptr_t>(guard);m.physical=f.geometry.base;
        auto firmware=new IOBufferMemoryDescriptor(4096);auto source=firmware->map(kIOMapAnywhere);
        m.address=reinterpret_cast<uintptr_t>(f.ramPixels);m.physical=0;
        for(auto &pixel:f.ramPixels)pixel=0;
        PlaneRetirement out{};
        IS(f.handoff.prepare(f.geometry,0x800000,source),Ok);
        f.controller.inFramebufferGate=true;IS(f.handoff.commit(f.plane,1000,out),Ok);
        f.controller.inFramebufferGate=false;
        CHECK(f.handoff.state()==RamHandoffState::Active && m.published==1);
        for(auto pixel:f.ramPixels)CHECK(pixel==0);
        f.controller.inFramebufferGate=true;IS(f.handoff.returnToInherited(f.plane,1000,out),Ok);
        f.controller.inFramebufferGate=false;
        const auto address=source->getVirtualAddress();
        IS(f.handoff.observeInheritedConsole(f.video(address),source,address,0),Ok);
        IS(f.handoff.close(),Ok);
        source->release();firmware->release();CHECK(munmap(guard,4096)==0);
    });
    test("handoff_complete_transfer_publication_return_and_cleanup",[]{
        HandoffFixture f;PlaneRetirement out;IS(f.prepare(),Ok);
        CHECK(f.controller.users==1 && !f.handoff.copyRange());
        CHECK(f.controller.calls==std::vector<BigSurfGpu::Controller::Op>({BigSurfGpu::Controller::Op::Allocate,BigSurfGpu::Controller::Op::Acquire,BigSurfGpu::Controller::Op::Verify}));
        IS(f.commit(out),Ok);CHECK(f.handoff.state()==RamHandoffState::Active && f.handoff.hardwareMayUseRam());
        CHECK(out.previousSurface==0x800000 && out.currentSurface==0x4000000);
        // #36: nothing is copied from the inherited (BAR2) image.
        for(unsigned i=0;i<1024;++i) CHECK(f.ramPixels[i]==0);
        CHECK(ApertureTest::model().published==1 && f.controller.calls.size()==3);
        auto range=f.handoff.copyRange();CHECK(range && f.handoff.consoleMayUseRam());
        ApertureTest::model().address=reinterpret_cast<uintptr_t>(f.consolePixels);
        auto superMap=range->map(kIOMapWriteCombineCache);range->release();
        auto v=f.video(superMap->getVirtualAddress());
        IS(f.handoff.observeRamConsole(v,superMap,v.base,0),Ok);CHECK(superMap->references==2);
        IS(f.handoff.observeRamConsole(v,superMap,v.base,0),Ok);CHECK(superMap->references==2);
        // IOFramebuffer can release its own reference without unmapping the
        // raw console VA: the handoff retains the actual published map.
        superMap->release();IS(f.handoff.close(),Busy);CHECK(f.controller.calls.size()==3);
        IS(f.returnToFirmware(out),Ok);CHECK(!f.handoff.hardwareMayUseRam() && f.handoff.consoleMayUseRam());
        CHECK(out.previousSurface==0x4000000 && out.currentSurface==0x800000);
        CHECK(!f.handoff.copyRange());IS(f.handoff.close(),Busy);CHECK(f.controller.calls.size()==3);
        IS(f.detached(),Ok);IS(f.handoff.close(),Ok);
        CHECK(f.handoff.state()==RamHandoffState::Empty && !f.controller.memory && !f.controller.users);
        CHECK(f.controller.calls[3]==BigSurfGpu::Controller::Op::Retire && f.controller.calls[4]==BigSurfGpu::Controller::Op::Free);
        IS(f.handoff.close(),Ok);CHECK(f.controller.calls.size()==5 && f.source->references==1);
    });
    test("handoff_return_without_export_needs_no_console_detach",[]{
        HandoffFixture f;PlaneRetirement out;IS(f.prepare(),Ok);IS(f.commit(out),Ok);
        IS(f.returnToFirmware(out),Ok);IS(f.handoff.close(),Ok);CHECK(!f.controller.users);
    });
    test("handoff_uncommitted_buffer_can_be_discarded_and_prepared_again",[]{
        HandoffFixture f;IS(f.prepare(),Ok);const auto first=f.handoff.handle();
        IS(f.prepare(),Busy);IS(f.handoff.close(),Ok);IS(f.prepare(),Ok);
        CHECK(f.handoff.handle().id>first.id);IS(f.handoff.close(),Ok);
    });
    for(unsigned point=1;point<=3;++point)for(bool retained:{false,true})
        test("handoff_prepare_memory_failure_"+std::to_string(point)+(retained?"_handle":"_empty"),[=]{
            HandoffFixture f;f.controller.failAt=point;f.controller.failedAllocateHasHandle=retained;
            IS(f.prepare(),IO);CHECK(f.handoff.state()==RamHandoffState::Faulted && !f.handoff.copyRange());
            CHECK(!f.handoff.hardwareMayUseRam() && !f.handoff.consoleMayUseRam());
            CHECK(f.handoff.memoryResult()==BigSurfGpu::Result::Io);
            f.controller.failAt=0;IS(f.handoff.close(),Ok);CHECK(!f.controller.memory && !f.controller.users);
        });
    for(unsigned which=0;which<2;++which)test("handoff_cleanup_failure_is_retryable_"+std::to_string(which),[=]{
        HandoffFixture f;IS(f.prepare(),Ok);f.controller.failAt=f.controller.calls.size()+which+1;
        IS(f.handoff.close(),IO);CHECK(f.handoff.handle().id && f.controller.memory);
        CHECK(f.controller.users==(which==0?1U:0U));
        f.controller.failAt=0;IS(f.handoff.close(),Ok);CHECK(!f.controller.memory);
        const auto retires=std::count(f.controller.calls.begin(),f.controller.calls.end(),BigSurfGpu::Controller::Op::Retire);
        CHECK(retires==(which==0?2:1)); // never consume a usage lease twice
    });
    test("handoff_mapping_failure_retains_gpu_use_until_explicit_close",[]{
        HandoffFixture f;ApertureTest::model().failMap=true;IS(f.prepare(),IO);
        CHECK(f.controller.users==1 && f.controller.memory && f.handoff.state()==RamHandoffState::Faulted);
        ApertureTest::model().failMap=false;IS(f.handoff.close(),Ok);
    });
    test("handoff_rejects_bad_gpu_view_and_overlapping_allocations",[]{
        for(unsigned variant=0;variant<5;++variant){
            HandoffFixture f;
            if(variant==0)f.controller.address=0x800000;
            if(variant==1)++f.controller.address;
            if(variant==2)f.controller.address=0xfee00000;
            if(variant==3)f.controller.wrongBytes=true;
            if(variant==4)f.controller.wrongDescriptorSize=true;
            IS(f.prepare(),Ownership);CHECK(f.controller.users==1);IS(f.handoff.close(),Ok);
        }
    });
    test("handoff_rejects_wrong_inherited_map_before_allocation",[]{
        HandoffFixture f;auto geometry=f.geometry;geometry.base+=4096;
        IS(f.handoff.prepare(geometry,0x800000,f.source),Ownership);
        IS(f.handoff.prepare(f.geometry,0x800001,f.source),Ownership);
        geometry=f.geometry;geometry.length=4096;
        IS(f.handoff.prepare(geometry,0x800000,f.source),Invalid);
        IS(f.handoff.prepare(f.geometry,0x800000,nullptr),Invalid);CHECK(f.controller.calls.empty());
        CHECK(f.handoff.state()==RamHandoffState::Empty && f.source->references==1);
    });
    test("handoff_prearm_plane_failure_can_close_without_retirement",[]{
        HandoffFixture f;IS(f.prepare(),Ok);f.lease.result=Status::Unqualified;PlaneRetirement out{1,2,3,4};
        IS(f.commit(out),Unqualified);CHECK(!f.handoff.hardwareMayUseRam() && out.retiredFrame==4);
        CHECK(!ApertureTest::model().published);IS(f.handoff.close(),Ok);
    });
    test("handoff_refuses_invalid_timeout_without_consuming_preparation",[]{
        HandoffFixture f;IS(f.prepare(),Ok);PlaneRetirement out;
        IS(f.handoff.commit(f.plane,0,out),Invalid);IS(f.handoff.commit(f.plane,maxRetirementUs+1,out),Invalid);
        CHECK(f.handoff.state()==RamHandoffState::Prepared && !ApertureTest::model().published);
        IS(f.commit(out),Ok);IS(f.handoff.returnToInherited(f.plane,0,out),Invalid);
        CHECK(f.handoff.state()==RamHandoffState::Active);IS(f.returnToFirmware(out),Ok);IS(f.handoff.close(),Ok);
    });
    test("handoff_foreign_or_historical_console_does_not_detach",[]{
        HandoffFixture f;PlaneRetirement out;IS(f.prepare(),Ok);IS(f.commit(out),Ok);
        auto range=f.handoff.copyRange();auto ramMap=range->map(kIOMapWriteCombineCache);range->release();
        auto v=f.video(ramMap->getVirtualAddress());
        IS(f.handoff.observeRamConsole(v,ramMap,v.base,4096),Ownership);
        IS(f.handoff.observeRamConsole(f.video(f.geometry.base),f.source,f.source->getVirtualAddress(),0),Ownership);
        IS(f.handoff.observeRamConsole(v,ramMap,v.base,0),Ok);IS(f.returnToFirmware(out),Ok);
        IS(f.handoff.observeInheritedConsole(v,ramMap,v.base,0),Ownership);
        IS(f.handoff.observeInheritedConsole(f.video(f.geometry.base),f.source,f.source->getVirtualAddress(),0),Ownership);
        IS(f.handoff.observeInheritedConsole(f.video(f.source->getVirtualAddress()),f.source,f.source->getVirtualAddress(),4096),Ownership);
        IS(f.handoff.close(),Busy);ramMap->release();IS(f.detached(),Ok);IS(f.handoff.close(),Ok);
    });
    test("handoff_prepublication_pins_preserve_previous_console_and_bound_growth",[]{
        HandoffFixture f;PlaneRetirement out;IS(f.prepare(),Ok);IS(f.commit(out),Ok);
        auto range=f.handoff.copyRange();IOMemoryMap *maps[9]{};
        const auto freed=ApertureTest::model().mapsFreed;
        for(unsigned i=0;i<9;++i) {
            ApertureTest::model().address=0xffffff8200000000ULL+uint64_t(i)*0x10000;
            maps[i]=range->map(kIOMapWriteCombineCache);
            const auto address=maps[i]->getVirtualAddress();
            CHECK(f.handoff.prepareConsoleMapping(maps[i],address,0)==(i<8?Status::Ok:Status::Busy));
            CHECK(maps[i]->references==(i<8?2U:1U));
            if(i<8) {
                IS(f.handoff.prepareConsoleMapping(maps[i],address,0),Ok);
                CHECK(maps[i]->references==2); // same-map calls do not consume pin slots
                maps[i]->release();CHECK(maps[i]->references==1);
                CHECK(ApertureTest::model().mapsFreed==freed);
            }
        }
        range->release();maps[8]->release();
        CHECK(ApertureTest::model().mapsFreed==freed+1);
        // A later candidate does not revoke the address that PE may still use.
        const auto oldAddress=maps[0]->getVirtualAddress();
        IS(f.handoff.observeRamConsole(f.video(oldAddress),maps[0],oldAddress,0),Ok);
        CHECK(ApertureTest::model().mapsFreed==freed+1);
        IS(f.returnToFirmware(out),Ok);
        IS(f.handoff.prepareConsoleMapping(maps[0],oldAddress,0),Ownership);
        IS(f.handoff.prepareConsoleMapping(f.source,f.source->getVirtualAddress(),0),Ok);
        CHECK(f.handoff.consoleMayUseRam());IS(f.handoff.close(),Busy);
        // Only an actual inherited PE snapshot clears the old map pins.
        IS(f.detached(),Ok);CHECK(ApertureTest::model().mapsFreed==freed+9);
        IS(f.handoff.close(),Ok);
    });
    // These two cases intentionally quarantine their allocations/maps until
    // process exit, matching production's reboot-only recovery after ambiguity.
    // Do not add a test-only force-free path to the production state machine.
    test("handoff_ambiguous_surface_write_quarantines_every_resource",[]{
        HandoffFixture f;PlaneRetirement out{1,2,3,4};IS(f.prepare(),Ok);
        f.registers.failAt=49; // 32 capture reads + 16 pre-arm reads + SURF write
        IS(f.commit(out),IO);CHECK(f.handoff.hardwareMayUseRam() && f.handoff.state()==RamHandoffState::Faulted);
        CHECK(out.retiredFrame==4 && f.controller.users==1 && f.source->references==2);
        IS(f.handoff.close(),Busy);CHECK(f.controller.calls.size()==3 && !f.handoff.copyRange());
        IS(f.handoff.returnToInherited(f.plane,1000,out),NotReady);
    });
    test("handoff_failed_return_cannot_release_active_ram",[]{
        HandoffFixture f;PlaneRetirement out;IS(f.prepare(),Ok);IS(f.commit(out),Ok);
        auto range=f.handoff.copyRange();auto map=range->map(kIOMapWriteCombineCache);range->release();
        IS(f.handoff.prepareConsoleMapping(map,map->getVirtualAddress(),0),Ok);
        f.lease.result=Status::Ownership;IS(f.returnToFirmware(out),Ownership);
        CHECK(f.handoff.hardwareMayUseRam() && f.controller.users==1);
        IS(f.handoff.prepareConsoleMapping(map,map->getVirtualAddress(),0),NotReady);
        IS(f.handoff.pinConsoleMapping(map,map->getVirtualAddress(),0),Ok); // stop retains on fault
        map->release();CHECK(map->references==1);
        IS(f.handoff.close(),Busy);CHECK(f.controller.calls.size()==3);
    });
}
struct RawDisplayPort : BigSurfGpu::RegisterIo {
    unsigned reads=0,writes=0;uint64_t elapsed=0;
    BigSurfGpu::Result readResult=BigSurfGpu::Result::Ok,writeResult=BigSurfGpu::Result::Ok;
    uint32_t nextValue=0,writeAddress=0,writeValue=0;
    BigSurfGpu::Result read32(uint32_t,uint32_t &out) override {++reads;out=nextValue;return readResult;}
    BigSurfGpu::Result write32(uint32_t address,uint32_t value) override {
        ++writes;writeAddress=address;writeValue=value;return writeResult;
    }
    BigSurfGpu::Result read64(uint32_t,uint64_t &) override {CHECK(false);return BigSurfGpu::Result::Invalid;}
    BigSurfGpu::Result write64(uint32_t,uint64_t) override {CHECK(false);return BigSurfGpu::Result::Invalid;}
    uint64_t nowUs() override {return elapsed;}
    void delayUs(unsigned us) override {elapsed+=us;}
};
struct CoreRegisterPort : BigSurfGpu::RegisterIo {
    Memory &memory;Clock &clock;
    CoreRegisterPort(Memory &m,Clock &c):memory(m),clock(c) {}
    BigSurfGpu::Result read32(uint32_t address,uint32_t &out) override {
        return memory.read32(address,out)==Status::Ok?BigSurfGpu::Result::Ok:BigSurfGpu::Result::Io;
    }
    BigSurfGpu::Result write32(uint32_t address,uint32_t value) override {
        return memory.write32(address,value)==Status::Ok?BigSurfGpu::Result::Ok:BigSurfGpu::Result::Io;
    }
    BigSurfGpu::Result read64(uint32_t,uint64_t &) override {CHECK(false);return BigSurfGpu::Result::Invalid;}
    BigSurfGpu::Result write64(uint32_t,uint64_t) override {CHECK(false);return BigSurfGpu::Result::Invalid;}
    uint64_t nowUs() override {return clock.elapsed;}
    void delayUs(unsigned us) override {clock.sleepUs(us);}
};
struct CoreFixture {
    FullWellMemory registers;Clock clock;BigSurfGpu::Controller controller;
    CoreRegisterPort port{registers,clock};DisplayCoreOwner owner{controller};
    CoreFixture(){controller.displayPort=&port;}
};
struct InheritedC10Memory : NativeModel {
    uint32_t failWrite=0;unsigned failures=0;bool landFailure=false;
    InheritedC10Memory(unsigned port=0,uint8_t pipe=0):NativeModel(port) {
        FullWellMemory power;data.insert(power.data.begin(),power.data.end());
        data[0x51004]=0x40000000; // actual 38.4-MHz reference
        data[0x60400+uint32_t(pipe)*0x1000]=0x82000006|((port+1)<<27);
        activeClockFixture(*this,6,false,4,false);
    }
    Status write32(uint32_t address,uint32_t value) override {
        if(address==0x45404) {
            if(fault())return Status::IO;
            trace.push('W',address,value);
            data[address]=(data[address]&0x55555555U)|(value&0xaaaaaaaaU);
            return Status::Ok;
        }
        if(address==failWrite && failures) {
            --failures;
            if(landFailure)IS(NativeModel::write32(address,value),Ok);
            else trace.push('E',address,value);
            return Status::IO;
        }
        return NativeModel::write32(address,value);
    }
};
struct InheritedC10Fixture {
    InheritedC10Memory registers;Clock clock;BigSurfGpu::Controller controller;
    CoreRegisterPort port{registers,clock};DisplayCoreOwner core{controller};
    InheritedC10Owner owner;
    InheritedC10Fixture(unsigned p=0,uint8_t pipe=0)
        :registers(p,pipe),owner(core,pipe,profile(p)) {controller.displayPort=&port;}
};
struct ResourceMemory : InheritedC10Memory {
    NativeModel portB{1};
    explicit ResourceMemory(uint8_t active=1):InheritedC10Memory() {
        activeClockFixture(portB,6,false,4,false);
        for(unsigned pipe=0;pipe<2;++pipe) {
            const auto step=pipe*0x1000;
            data[0x60400+step]=0;
            if(!(active&(1U<<pipe)))continue;
            TimingMemory timing{uint8_t(pipe)};WatermarkMemory wm{uint8_t(pipe)};
            for(auto entry:timing.data)if(entry.first>=0x60000)data[entry.first]=entry.second;
            for(auto entry:wm.data)if(entry.first>=0x60000 || entry.first==0x45004)data[entry.first]=entry.second;
            data[0x60400+step]=0x82010006|((pipe+1)<<27);
        }
        data[0x51004]=0x40000000;data[0x46070]=0xc0000010;
        data[0x46000]=0x02000000;data[0x46008]=0x8f00ffff;data[0x4438c]=0x2000;
        for(auto address:{0x45008,0x44fe8,0x44300,0x44304})data[address]=0xc0010000;
        data[0x45780]=0x00080006;data[0x45784]=0x00120009;
        data[0x45788]=0x00480024;data[0x4578c]=20;
        BandwidthMemory memory;
        for(auto entry:memory.data)if(entry.first>=0x45700 && entry.first<0x45780)data[entry.first]=entry.second;
    }
    static bool secondPort(uint32_t address) {
        return (address>=0x16fc00 && address<0x16fd00) || (address>=0x64100 && address<0x64200);
    }
    Status read32(uint32_t address,uint32_t &out) override {
        if(!secondPort(address))return InheritedC10Memory::read32(address,out);
        if(fault()){trace.push('E',address,0);return Status::IO;}
        auto status=portB.read32(address,out);trace.push(status==Status::Ok?'R':'E',address,out);return status;
    }
    Status write32(uint32_t address,uint32_t value) override {
        if(!secondPort(address))return InheritedC10Memory::write32(address,value);
        if(fault()){trace.push('E',address,value);return Status::IO;}
        auto status=portB.write32(address,value);trace.push(status==Status::Ok?'W':'E',address,value);return status;
    }
};
struct ResourceFixture {
    ResourceMemory registers;Clock delay;BigSurfGpu::Controller controller;
    CoreRegisterPort port{registers,delay};DisplayCoreOwner core{controller};
    InheritedC10Owner a{core,0,profile(0)},b{core,1,profile(1)};
    InheritedC10Owner *links[2]{&a,&b};uint8_t active;
    explicit ResourceFixture(uint8_t mask=1):registers(mask),active(mask){controller.displayPort=&port;}
    void open() {IS(core.open(),Ok);if(active&1)IS(a.open(),Ok);if(active&2)IS(b.open(),Ok);}
    void close() {IS(b.close(),Ok);IS(a.close(),Ok);IS(core.close(),Ok);}
};
struct PolicyMemory : ResourceMemory {
    unsigned requests=0,remaining=0,policyOperations=0,failPolicyAt=0;
    bool stuck=false,landPolicyFailure=false;
    uint8_t selectedIndex=6;
    std::vector<std::pair<uint32_t,uint32_t>> requestedWords;
    explicit PolicyMemory(uint8_t active=1,bool sagv=false):ResourceMemory(active) {
        data[0x45230]=0x0080a9fa;data[0x45234]=0x28ca1cfb;
        if(!sagv)for(unsigned pipe=0;pipe<2;++pipe) {
            data[0x70258+pipe*0x1000]=0;data[0x7025c+pipe*0x1000]=0;
        }
        auto wireRead=onRead;
        onRead=[this,wireRead](uint32_t address,uint32_t value) {
            if(address==0x45234 && (value&0x80000000U) && !stuck && remaining && !--remaining) {
                data[0x45230]=(data[0x45230]&~0xf00U)|(uint32_t(selectedIndex)<<8);
                return data[address]=value&~0x80000000U;
            }
            return wireRead(address,value);
        };
    }
    static bool policyRegister(uint32_t address){return address==0x45230 || address==0x45234 || address==0x46440;}
    Status read32(uint32_t address,uint32_t &out) override {
        if(policyRegister(address) && ++policyOperations==failPolicyAt) {
            trace.push('E',address,0);return Status::IO;
        }
        return ResourceMemory::read32(address,out);
    }
    Status write32(uint32_t address,uint32_t value) override {
        if(!policyRegister(address))return ResourceMemory::write32(address,value);
        const bool failed=++policyOperations==failPolicyAt;
        if(failed && !landPolicyFailure){trace.push('E',address,value);return Status::IO;}
        auto status=ResourceMemory::write32(address,value);
        if(status==Status::Ok && address==0x45234 && (value&0x80000000U)) {
            ++requests;remaining=2;requestedWords.push_back({data[0x45230],value&~0x80000000U});
        }
        return failed?Status::IO:status;
    }
};
struct PolicyFixture {
    PolicyMemory registers;Clock delay;BigSurfGpu::Controller controller;
    CoreRegisterPort port{registers,delay};DisplayCoreOwner core{controller};
    InheritedPolicy policy{core,profile(0),profile(1),true};
    explicit PolicyFixture(uint8_t active=1,bool sagv=false):registers(active,sagv){controller.displayPort=&port;}
};
struct ScanoutFixture : PolicyFixture {
    uint8_t pipe;uint32_t seed=7,frameReads=0;
    uint64_t latchAt=0;bool frames=true,latch=true,unstable=false;
    InheritedScanout lease;
    InheritedPlane plane;
    explicit ScanoutFixture(uint8_t selected=0):PolicyFixture(uint8_t(1U<<selected)),pipe(selected),
        lease(core,policy,selected),plane(core.registers(),core.delay(),lease,selected) {
        const auto step=uint32_t(pipe)*0x1000;
        registers.data[0x70188+step]=192;registers.data[0x7019c+step]=0x800000;
        registers.data[0x701ac+step]=0x800000;
        auto previousRead=registers.onRead;
        registers.onRead=[this,previousRead,step](uint32_t address,uint32_t value) {
            if(address==0x70040+step)return unstable?++frameReads:seed+uint32_t(frames?delay.elapsed/100:0);
            if(address==0x701ac+step && latch && delay.elapsed>=latchAt)
                return registers.data[address]=registers.data[0x7019c+step];
            return previousRead(address,value);
        };
        auto previousWrite=registers.onWrite;
        registers.onWrite=[this,previousWrite,step](uint32_t address,uint32_t value) {
            previousWrite(address,value);
            if(address==0x7019c+step)latchAt=delay.elapsed+100;
        };
    }
    void openPolicy() {IS(core.open(),Ok);IS(policy.open(),Ok);}
    void finish() {IS(lease.close(1000),Ok);IS(policy.close(),Ok);IS(core.close(),Ok);}
};
struct InitialRamFixture : ScanoutFixture {
    const Scanout geometry{0x2000800000,512,256,61,2,32,PixelFormat::XRGB8888};
    alignas(4096) uint32_t sourcePixels[1024]{},ramPixels[1024]{},consolePixels[1024]{};
    IOBufferMemoryDescriptor *firmware=nullptr;IOMemoryMap *source=nullptr;
    RamHandoff handoff{controller};InitialRamScanout *session=nullptr;
    explicit InitialRamFixture(uint8_t selected=0):ScanoutFixture(selected) {
        const auto step=uint32_t(pipe)*0x1000;auto &r=registers;
        r.data[0x70188+step]=4;r.data[0x70190+step]=0x0001003c;r.data[0x6001c+step]=0x003c0001;
        r.data[0x60000+step]=r.data[0x60004+step]=0x004f003c;r.data[0x60008+step]=0x0043003f;
        r.data[0x6000c+step]=0x00090001;r.data[0x60010+step]=0x00090000;r.data[0x60014+step]=0x00050004;
        r.data[0x6007c+step]=1;r.data[0x60030+step]=0x7e000001;r.data[0x60034+step]=90;
        r.data[0x60040+step]=2;r.data[0x60044+step]=135;
        for(unsigned level=1;level<6;++level)r.data[0x70240+step+4*level]=0;
        auto &m=ApertureTest::model();m={};m.address=reinterpret_cast<uintptr_t>(sourcePixels);m.physical=geometry.base;
        for(unsigned i=0;i<128;++i)sourcePixels[i]=0x13570000+i;
        firmware=new IOBufferMemoryDescriptor(4096);source=firmware->map(kIOMapAnywhere);
        m.address=reinterpret_cast<uintptr_t>(ramPixels);m.physical=0;
        IS(core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(core,geometry,found),Ok);
        CHECK(found.surface==0x800000);
        session=new InitialRamScanout(core,handoff,found,geometry,found.surface);
    }
    ~InitialRamFixture() {
        // Faulted hardware models intentionally keep their backing/leases, just
        // like production. Never turn a test destructor into cleanup evidence.
        delete session;source->release();firmware->release();
    }
    Status activate(PlaneRetirement &retired) {
        controller.inFramebufferGate=true;
        auto status=session->activate(1000,retired);controller.inFramebufferGate=false;return status;
    }
    Status closeDisplay() {
        controller.inFramebufferGate=true;
        auto status=session->closeDisplay(1000);controller.inFramebufferGate=false;return status;
    }
    void closeUnused() {IS(closeDisplay(),Ok);IS(handoff.close(),Ok);IS(core.close(),Ok);}
};
// #36 probe level 1: the C10 message-bus registers of either port (command,
// W1C response, and the bus timer set to Linux's 0xa000) are the only display
// writes allowed (protocol, no state change).
static bool probeProtocolWrite(uint32_t address) {
    for(auto port:{C10Port::A,C10Port::B}) {
        C10Registers map{};if(c10RegisterMap(port,map)!=Status::Ok)return false;
        for(unsigned lane=0;lane<2;++lane)if(address==map.message[lane] || address==map.response[lane] || address==map.timer[lane])return true;
    }
    return false;
}
static void initialRamTests() {
    test("initial_ram_preparation_is_separate_from_publish_and_one_shot_activation",[]{
        for(uint8_t pipe:{0,1}) {
            InitialRamFixture f(pipe);PlaneRetirement out{1,2,3,4};
            IS(f.session->activate(1000,out),NotReady);CHECK(out.retiredFrame==4);
            IS(f.session->prepare(f.source),Ok);CHECK(!ApertureTest::model().published && !f.registers.requests);
            IS(f.session->prepare(f.source),Busy);IS(f.session->activate(0,out),Invalid);
            CHECK(!f.registers.trace.writes(0x7019c+pipe*0x1000) && !f.handoff.copyRange());
            IS(f.activate(out),Ok);CHECK(f.session->state()==InitialRamState::Active && f.session->pipe()==pipe);
            // Flip-only: PMDemand is inherited; nothing is posted (flipPolicyTable).
            CHECK(ApertureTest::model().published==1 && !f.registers.requests);
            for(unsigned i=0;i<1024;++i)CHECK(f.ramPixels[i]==0); // no copy out of BAR2
            CHECK(out.previousSurface==0x800000 && out.currentSurface==0x4000000);
            IS(f.session->ready(),Ok);IS(f.activate(out),NotReady);
            CHECK(f.registers.trace.writes(0x7019c+pipe*0x1000)==1);
            const auto operations=f.registers.operations;
            IS(f.closeDisplay(),Busy);IS(f.handoff.close(),Busy);IS(f.core.close(),Busy);
            CHECK(f.registers.operations==operations && f.controller.users==1);
            auto range=f.handoff.copyRange();CHECK(range);
            ApertureTest::model().address=reinterpret_cast<uintptr_t>(f.consolePixels);
            auto map=range->map(kIOMapWriteCombineCache);range->release();
            IS(f.handoff.prepareConsoleMapping(map,map->getVirtualAddress(),0),Ok);map->release();CHECK(map->references==1);
            f.controller.inFramebufferGate=true;
            IS(f.session->returnToInherited(1000,out),Ok);CHECK(f.session->state()==InitialRamState::Returned);
            IS(f.session->ready(),NotReady);IS(f.session->closeDisplay(1000),Ok);
            f.controller.inFramebufferGate=false;
            CHECK(!f.registers.requests && !f.registers.trace.writes(0x45230) && !f.registers.trace.writes(0x45234));
            CHECK(!f.core.retainedUses());IS(f.handoff.close(),Busy);
            ConsoleVideo old{f.source->getVirtualAddress(),256,61,2,32,1,0,512,0};
            IS(f.handoff.observeInheritedConsole(old,f.source,old.base,0),Ok);
            IS(f.handoff.close(),Ok);IS(f.core.close(),Ok);
            CHECK(!f.controller.users && !f.controller.memory && !f.controller.displayGeneration);
        }
    });
    test("initial_ram_underrun_evidence_is_read_only_around_the_switch",[]{
        // GEN8_DE_PIPE_{ISR,IMR,IIR}(pipe) bit 31: before the switch and after
        // retirement, never written (IIR stays latched for Linux semantics).
        enum Case {None,Live,Latched,Before};
        for(uint8_t pipe:{0,1})for(Case c:{None,Live,Latched,Before}) {
            InitialRamFixture f(pipe);const uint32_t step=uint32_t(pipe)*0x10;
            f.registers.data[0x44404+step]=0x7fffffff;
            if(c==Before)f.registers.data[0x44408+step]=0x80000000;
            auto previousWrite=f.registers.onWrite;
            f.registers.onWrite=[&f,previousWrite,c,step,pipe](uint32_t address,uint32_t value) {
                previousWrite(address,value);
                if(address!=0x7019c+uint32_t(pipe)*0x1000)return;
                if(c==Live)f.registers.data[0x44400+step]=0x80000000;
                if(c==Latched)f.registers.data[0x44408+step]=0x80000001;
            };
            IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};IS(f.activate(out),Ok);
            const auto &u=f.session->underrun();
            CHECK(u.flags==(c==None?0U:c==Live?1U:c==Latched?2U:4U) && !u.masked());
            CHECK(u.before[1]==0x7fffffff && u.after[2]==(c==Latched?0x80000001U:c==Before?0x80000000U:0U));
            for(uint32_t offset:{0x44400U,0x44404U,0x44408U})
                CHECK(f.registers.trace.reads(offset+step)==2 && !f.registers.trace.writes(offset+step));
        }
        // A masked underrun bit is reported; the flags still come from the samples.
        InitialRamFixture f;f.registers.data[0x44404]=0xffffffff;
        IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};IS(f.activate(out),Ok);
        CHECK(f.session->underrun().masked() && f.session->underrun().flags==0);
    });
    test("initial_ram_underrun_failed_before_read_is_unread_not_newly_latched",[]{
        // agy R-1: an IIR bit seen only after a failed before-read is not
        // attributable to the switch; the flags say unread, never newlyLatched.
        InitialRamFixture f;bool armed=true;
        auto previous=f.registers.onRead;
        f.registers.onRead=[&f,&armed,previous](uint32_t address,uint32_t value) {
            if(previous)value=previous(address,value);
            if(address==0x44400 && armed) {armed=false;f.registers.failAt=f.registers.operations+1;}
            return value;
        };
        auto previousWrite=f.registers.onWrite;
        f.registers.onWrite=[&f,previousWrite](uint32_t address,uint32_t value) {
            previousWrite(address,value);
            if(address==0x7019c)f.registers.data[0x44408]=0x80000000;
        };
        IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};IS(f.activate(out),Ok);
        CHECK(f.session->underrun().flags==UnderrunEvidence::unread);
    });
    test("display_probe_matches_and_previews_without_plane_or_pmdemand_writes",[]{
        // #36 K5: plane match plus the policy's "would request", then a full
        // release. Never PLANE_SURF and never PMDemand; the request equals what
        // InheritedPolicy::open would post.
        for(uint8_t pipe:{0,1})for(bool vtd:{false,true}) {
            InitialRamFixture f(pipe);f.closeUnused();
            const auto step=uint32_t(pipe)*0x1000;
            f.registers.trace.events.clear();
            DisplayProbeFindings found{};
            IS(runDisplayProbe(f.core,f.geometry,vtd,found),Ok);
            CHECK(found.power==Status::Ok && found.plane==Status::Ok && found.policy==Status::Ok && !found.retained);
            // No power-well request: the only writes are C10 message-bus commands.
            CHECK(!f.registers.trace.writes(0x45404));
                        for(const auto &e:f.registers.trace.events)if(e.kind=='W')CHECK(probeProtocolWrite(e.address));
            CHECK(found.probe.pipe==pipe && found.probe.surface==0x800000);
            for(uint32_t address:{0x45230U,0x45234U,0x7019cU+step,0x70180U+step})
                CHECK(!f.registers.trace.writes(address));
            CHECK(!f.core.retainedUses() && !f.controller.displayGeneration && !f.registers.requests);
            InheritedPolicy policy(f.core,found.probe.profiles[0],found.probe.profiles[1],vtd);
            IS(f.core.open(),Ok);IS(policy.open(),Ok);
            const auto &posted=policy.requested();
            CHECK(posted.qclkBandwidth==found.wouldRequest.qclkBandwidth && posted.pipes==found.wouldRequest.pipes &&
                  posted.dbufs==found.wouldRequest.dbufs && posted.cdclkMHz==found.wouldRequest.cdclkMHz &&
                  posted.ddiMHz==found.wouldRequest.ddiMHz && posted.voltageIndex==found.wouldRequest.voltageIndex &&
                  posted.phys==found.wouldRequest.phys && posted.plls==found.wouldRequest.plls);
            CHECK(policy.inherited().pipes==found.inherited.pipes && f.registers.requests==1);
            IS(policy.close(),Ok);IS(f.core.close(),Ok);
        }
        // A required well that is off refuses before any plane read, unrequested.
        {
            InitialRamFixture f;f.closeUnused();f.registers.trace.events.clear();
            f.registers.data[0x45404]&=~1U;DisplayProbeFindings found{};
            IS(runDisplayProbe(f.core,f.geometry,false,found),NotReady);
            CHECK(found.power==Status::NotReady && found.plane==Status::NotReady && !found.retained);
            for(const auto &e:f.registers.trace.events)CHECK(e.kind!='W');
            CHECK(f.core.state()==DisplayCoreOwnerState::Empty || f.core.close()==Status::Ok);
        }
        // A plane mismatch is reported and everything is released.
        InitialRamFixture f;f.closeUnused();
        f.registers.data[0x70188]=8;DisplayProbeFindings found{};
        CHECK(runDisplayProbe(f.core,f.geometry,false,found)!=Status::Ok);
        CHECK(found.plane!=Status::Ok && found.policy==Status::NotReady && !found.retained);
        CHECK(!f.core.retainedUses() && !f.controller.displayGeneration && !f.registers.trace.writes(0x45230));
    });
    test("initial_ram_unused_and_partial_preparation_cleanup",[]{
        for(unsigned fault=0;fault<5;++fault) {
            InitialRamFixture f;f.controller.failAt=fault;
            if(fault==4)ApertureTest::model().failMap=true;
            auto status=f.session->prepare(f.source);
            CHECK(status==(fault?Status::IO:Status::Ok));
            CHECK(!f.registers.requests && !ApertureTest::model().published);
            f.controller.failAt=0;ApertureTest::model().failMap=false;f.closeUnused();
            IS(f.session->closeDisplay(1000),Ok);IS(f.session->prepare(f.source),Busy);
            CHECK(!f.controller.memory && !f.controller.users);
        }
    });
    test("initial_ram_policy_or_initial_frame_failure_never_publishes_or_switches",[]{
        for(bool frameFailure:{false,true}) {
            InitialRamFixture f;IS(f.session->prepare(f.source),Ok);
            if(frameFailure)f.frames=false;else f.registers.data[0x45250]=1;
            PlaneRetirement out{1,2,3,4};CHECK(f.activate(out)==(frameFailure?Status::Timeout:Status::Unqualified));
            CHECK(out.retiredFrame==4 && !ApertureTest::model().published && !f.handoff.hardwareMayUseRam());
            CHECK(!f.registers.trace.writes(0x7019c));IS(f.activate(out),NotReady);f.closeUnused();
        }
    });
    test("initial_ram_flip_posts_no_pmdemand_and_holds_the_inherited_request",[]{
        // #36 flip-only: a Punit that would never acknowledge does not matter,
        // because no request is posted; the inherited request is verified.
        InitialRamFixture f;IS(f.session->prepare(f.source),Ok);f.registers.stuck=true;
        PlaneRetirement out{};IS(f.activate(out),Ok);
        CHECK(!f.registers.requests && !f.registers.trace.writes(0x45230) && !f.registers.trace.writes(0x45234));
        IS(f.session->ready(),Ok);
        // The firmware's request changing under the held policy is lost ownership.
        f.registers.data[0x45230]^=0x10000;CHECK(f.session->ready()!=Status::Ok);
    });
    test("initial_ram_failed_surface_write_and_latch_keep_all_lifetimes",[]{
        for(unsigned failure=0;failure<3;++failure) {
            InitialRamFixture f;IS(f.session->prepare(f.source),Ok);
            if(failure<2) {f.registers.failWrite=0x7019c;f.registers.failures=1;f.registers.landFailure=failure==1;}
            else f.latch=false;
            PlaneRetirement out{1,2,3,4};CHECK(f.activate(out)==(failure<2?Status::IO:Status::Timeout));
            CHECK(f.session->state()==InitialRamState::Faulted && f.handoff.hardwareMayUseRam());
            CHECK(out.retiredFrame==4 && f.controller.users==1 && f.source->references==2);
            const auto operations=f.registers.operations;
            IS(f.closeDisplay(),Busy);IS(f.handoff.close(),Busy);IS(f.core.close(),Busy);
            IS(f.activate(out),NotReady);IS(f.session->returnToInherited(1000,out),NotReady);
            CHECK(f.registers.operations==operations && f.core.retainedUses()==2 && !f.handoff.copyRange());
        }
    });
    // #44: the real readiness chain with the pipe's DMC register busy
    // (dmc+0x98 bit 31, InheritedC10Owner prerequisites) for `reads` reads
    // once PLANE_SURF was written.
    struct DmcBusy {
        bool written=false;unsigned reads=0,seen=0;
        void attach(InitialRamFixture &f) {
            auto write=f.registers.onWrite;
            f.registers.onWrite=[this,write](uint32_t a,uint32_t v){if(write)write(a,v);if(a==0x7019c)written=true;};
            auto read=f.registers.onRead;
            f.registers.onRead=[this,read](uint32_t a,uint32_t v){
                if(read)v=read(a,v);
                if(a==0x5f098 && written && seen<reads){++seen;v|=0x80000000U;}
                return v;
            };
        }
    };
    test("initial_ram_transient_busy_after_the_flip_activates_and_names_the_check",[]{
        InitialRamFixture f;IS(f.session->prepare(f.source),Ok);DmcBusy busy;busy.reads=4;busy.attach(f);
        PlaneRetirement out{};IS(f.activate(out),Ok);
        CHECK(f.session->state()==InitialRamState::Active && f.session->flipBusyCount()==4 && busy.seen==4);
        CHECK(std::string(f.session->flipBusyCheck())=="c10-dmc-busy" && !f.session->flipLatchedLeaseBusy());
        CHECK(out.currentSurface==0x4000000 && f.registers.trace.writes(0x7019c)==1);
        IS(f.session->ready(),Ok);
    });
    test("initial_ram_busy_to_the_deadline_fails_busy_then_reverts",[]{
        InitialRamFixture f;IS(f.session->prepare(f.source),Ok);DmcBusy busy;busy.reads=1000000;busy.attach(f);
        PlaneRetirement out{1,2,3,4};IS(f.activate(out),Busy);
        CHECK(f.session->state()==InitialRamState::Faulted && f.handoff.hardwareMayUseRam() && out.retiredFrame==4);
        CHECK(std::string(f.session->flipBusyCheck())=="c10-dmc-busy" && f.session->flipBusyCount()>=2);
        IS(f.session->returnToInherited(1000,out),NotReady);IS(f.closeDisplay(),Busy);
        // Still busy: the revert never writes and everything stays retained.
        f.controller.inFramebufferGate=true;
        IS(f.session->revertFlip(1000,out),Busy);
        CHECK(f.registers.trace.writes(0x7019c)==1 && f.handoff.hardwareMayUseRam());
        busy.reads=busy.seen; // firmware settles
        IS(f.session->revertFlip(1000,out),Ok);f.controller.inFramebufferGate=false;
        CHECK(f.session->state()==InitialRamState::Returned && !f.handoff.hardwareMayUseRam());
        CHECK(f.registers.trace.values(0x7019c)==std::vector<uint32_t>({0x4000000,0x800000}));
        CHECK(out.previousSurface==0x4000000 && out.currentSurface==0x800000);
        IS(f.session->revertFlip(1000,out),NotReady);
        IS(f.closeDisplay(),Ok);IS(f.handoff.close(),Ok);IS(f.core.close(),Ok);
        CHECK(!f.controller.users && !f.controller.memory && !f.registers.requests);
    });
    test("initial_ram_failed_flip_reverts_and_non_busy_lease_loss_retains",[]{
        for(unsigned failure=0;failure<3;++failure) {
            InitialRamFixture f;IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};
            bool written=false;auto write=f.registers.onWrite;
            f.registers.onWrite=[&f,&written,write,failure](uint32_t a,uint32_t v){if(write)write(a,v);
                if(a==0x7019c && !written){written=true;if(failure==1)f.registers.data[0x45250]=1;}};
            if(failure!=1)f.latch=false; // 0, 2: Timeout without a latch
            CHECK(f.activate(out)==(failure==1?Status::Unqualified:Status::Timeout));
            if(failure==2)f.registers.data[0x70188]^=1; // the plane changed after the failure
            f.controller.inFramebufferGate=true;
            const auto reverted=f.session->revertFlip(1000,out);f.controller.inFramebufferGate=false;
            if(failure==0) {
                IS(reverted,Ok);CHECK(f.registers.trace.values(0x7019c)==std::vector<uint32_t>({0x4000000,0x800000}));
                IS(f.closeDisplay(),Ok);IS(f.handoff.close(),Ok);IS(f.core.close(),Ok);
                CHECK(!f.controller.users && !f.controller.memory);
            } else {
                // Lost lease (policy faulted) or a changed plane: no write, all kept.
                CHECK(reverted!=Status::Ok && (failure!=1 || reverted==Status::NotReady));
                CHECK(f.registers.trace.writes(0x7019c)==1 && f.handoff.hardwareMayUseRam());
                IS(f.closeDisplay(),Busy);IS(f.handoff.close(),Busy);
            }
        }
    });
    test("initial_ram_failed_guarded_return_keeps_active_backing",[]{
        InitialRamFixture f;IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};IS(f.activate(out),Ok);
        f.latch=false;f.controller.inFramebufferGate=true;
        IS(f.session->returnToInherited(1000,out),Timeout);f.controller.inFramebufferGate=false;
        CHECK(f.session->state()==InitialRamState::Faulted && f.handoff.hardwareMayUseRam());
        IS(f.closeDisplay(),Busy);IS(f.handoff.close(),Busy);IS(f.core.close(),Busy);
        CHECK(f.controller.users==1 && f.core.retainedUses()==2);
    });
}
static void inheritedProbeTests() {
    test("probe_discovers_pipe_port_reversal_and_preserves_inherited_ssc",[]{
        for(uint8_t pipe:{0,1})for(unsigned port:{0U,1U})
        for(bool reversed:{false,true})for(bool ssc:{false,true}) {
            ScanoutFixture f(pipe);const auto step=uint32_t(pipe)*0x1000;
            auto &wire=port?f.registers.portB:static_cast<NativeModel &>(f.registers);
            activeClockFixture(wire,6,ssc,4,reversed);
            f.registers.data[0x60400+step]=(f.registers.data[0x60400+step]&~0x78000000U)|((port+1)<<27);
            IS(f.core.open(),Ok);f.registers.trace.events.clear();InheritedProbe found{};
            IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ok);
            CHECK(found.pipe==pipe && found.activePipes==(1U<<pipe));
            const auto &profile=found.profiles[pipe];
            CHECK(profile.qualified && profile.port==C10Port(port) && profile.laneReversal==reversed &&
                  profile.referenceClockKHz==38400 && !found.profiles[1-pipe].qualified);
            for(auto event:f.registers.trace.events)CHECK(event.kind=='R');
            CHECK(!f.core.retainedUses());
            InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false);
            IS(policy.open(),Ok);CHECK(policy.resources().links[pipe].pll.ssc==ssc);
            InheritedScanout owner(f.core,policy,found.pipe);
            IS(owner.open(inheritedScanout(),0x800000,1000),Ok);IS(owner.ready(pipe),Ok);
            IS(owner.close(1000),Ok);IS(policy.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("probe_matches_exactly_one_of_two_active_surfaces",[]{
        // The GGTT address now comes from PLANE_SURF, so only the GOP geometry
        // discriminates: two planes of that geometry are ambiguous ownership.
        PolicyFixture f(3);
        for(unsigned pipe=0;pipe<2;++pipe) {
            const auto step=pipe*0x1000;f.registers.data[0x70188+step]=pipe?192:180;
            f.registers.data[0x7019c+step]=f.registers.data[0x701ac+step]=pipe?0x800000:0x4000000;
        }
        IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ok);
        CHECK(found.pipe==1 && found.surface==0x800000 && found.activePipes==3 &&
              found.profiles[0].qualified && found.profiles[1].qualified);
        f.registers.data[0x70188]=192;found.pipe=77;
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ownership);CHECK(found.pipe==77);
        f.registers.data[0x70188]=180;f.registers.data[0x60400]=f.registers.data[0x61400];
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ownership);CHECK(found.pipe==77);
        IS(f.core.close(),Ok);
    });
    test("probe_surface_fixture_takes_ggtt_address_from_plane_surf",[]{
        ScanoutFixture f;surfacePlane(f.registers.data,0);
        IS(f.core.open(),Ok);f.registers.trace.events.clear();InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        CHECK(found.pipe==0 && found.surface==0xfea00000 && found.activePipes==1);
        for(auto event:f.registers.trace.events)CHECK(event.kind=='R');
        found={};found.pipe=77;
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ownership);CHECK(found.pipe==77 && !found.surface);
        IS(f.core.close(),Ok);
    });
    test("probe_pending_live_latch_is_not_a_retirement_claim",[]{
        ScanoutFixture f;f.latch=false;f.registers.data[0x701ac]=0x4000000;
        IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false);IS(policy.open(),Ok);
        InheritedScanout owner(f.core,policy,found.pipe);
        IS(owner.open(inheritedScanout(),0x800000,317),Timeout);CHECK(!f.registers.trace.writes(0x7019c));
        IS(owner.close(0),Ok);IS(policy.close(),Ok);IS(f.core.close(),Ok);
    });
    test("probe_no_owner_wrong_gop_or_reference_preserves_output",[]{
        ScanoutFixture f;InheritedProbe found{};found.pipe=77;
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),NotReady);CHECK(found.pipe==77);
        IS(f.core.open(),Ok);f.registers.trace.events.clear();
        // PLANE_SURF itself must be a page-aligned GGTT address whose span
        // fits below the GuC-reserved top: unaligned, WOPCM and top values.
        for(uint32_t address:{0x800001U,0U,0x7ff000U,0xfed00000U,0xfffff000U}) {
            const auto saved=f.registers.data[0x7019c];f.registers.data[0x7019c]=address;
            IS(probeInheritedScanout(f.core,inheritedScanout(),found),Ownership);CHECK(found.pipe==77);
            f.registers.data[0x7019c]=saved;
        }
        f.registers.data[0x51004]=0;
        CHECK(probeInheritedScanout(f.core,inheritedScanout(),found)!=Status::Ok);CHECK(found.pipe==77);
        for(auto event:f.registers.trace.events)CHECK(event.kind=='R');
        IS(f.core.close(),Ok);
    });
    test("probe_read_failure_and_mid_capture_configuration_change_are_atomic",[]{
        for(uint32_t address:{0x51004U,0x60400U,0x16fa00U,0x16fa60U,0x70188U,0x7019cU}) {
            ScanoutFixture f;IS(f.core.open(),Ok);auto previous=f.registers.onRead;
            f.registers.onRead=[&](uint32_t reg,uint32_t value) {
                return reg==address?0xffffffffU:previous(reg,value);
            };
            InheritedProbe found{};found.pipe=77;
            IS(probeInheritedScanout(f.core,inheritedScanout(),found),IO);CHECK(found.pipe==77);
            f.registers.onRead=previous;IS(f.core.close(),Ok);
        }
        ScanoutFixture f;IS(f.core.open(),Ok);auto previous=f.registers.onRead;unsigned surfaces=0;
        f.registers.onRead=[&](uint32_t reg,uint32_t value) {
            if(reg==0x7019c && ++surfaces==1)f.registers.data[0x7026c]^=1;
            // Change after first snapshot has read this word, on its vtotal read.
            if(reg==0x6000c && surfaces==1)f.registers.data[0x7026c]^=1;
            return previous(reg,value);
        };
        InheritedProbe found{};found.pipe=77;
        IS(probeInheritedScanout(f.core,inheritedScanout(),found),Busy);CHECK(found.pipe==77);
        IS(f.core.close(),Ok);
    });
    test("c10_owner_reference_change_revokes_message_writes",[]{
        InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
        f.registers.data[0x51004]=0;f.registers.trace.events.clear();C10ActiveClock out{};out.pll.rateKHz=99;
        IS(f.owner.readClock(out),Ownership);CHECK(out.pll.rateKHz==99);
        IS(f.owner.recover(),Ownership);IS(f.owner.close(),Ownership);
        for(auto event:f.registers.trace.events)CHECK(event.kind=='R');
        CHECK(f.core.retainedUses()==1);IS(f.core.close(),Busy);
        f.registers.data[0x51004]=0x40000000;IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
}
static void inheritedScanoutTests() {
    test("scanout_exclusive_pipe_reservations_reject_foreign_stale_and_generic_uses",[]{
        PolicyFixture f(3);IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
        InheritedPolicyUse a{},b{},generic{},duplicate{};
        IS(f.policy.retainPlaneUse(0,a),Ok);IS(f.policy.retainPlaneUse(1,b),Ok);
        IS(f.policy.retainUse(generic),Ok);IS(f.policy.retainPlaneUse(0,duplicate),Busy);
        IS(f.policy.retainPlaneUse(2,duplicate),Unsupported);
        IS(f.policy.planeReady(f.core,0,a),Ok);IS(f.policy.planeReady(f.core,0,b),Ownership);
        IS(f.policy.planeReady(f.core,0,generic),Ownership);
        IS(f.policy.planeReady(f.core,0,{a.id,a.generation+1}),Invalid);
        IS(f.policy.releaseUse(a),Ok);IS(f.policy.retainPlaneUse(0,duplicate),Ok);
        IS(f.policy.planeReady(f.core,0,a),Ownership);
        IS(f.policy.releaseUse(duplicate),Ok);IS(f.policy.releaseUse(b),Ok);IS(f.policy.releaseUse(generic),Ok);
        IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        ScanoutFixture owned;owned.openPolicy();IS(owned.lease.open(inheritedScanout(),0x800000,1000),Ok);
        InheritedScanout contender(owned.core,owned.policy,0);
        IS(contender.open(inheritedScanout(),0x800000,1000),Busy);CHECK(contender.state()==InheritedScanoutState::Empty);
        owned.finish();
    });
    test("scanout.concrete_lease_waits_frames_holds_policy_and_returns",[]{
        for(uint8_t pipe:{0,1})for(bool wrap:{false,true}) {
            ScanoutFixture f(pipe);f.openPolicy();if(wrap)f.seed=0xfffffffe;
            const auto before=f.delay.elapsed;f.registers.trace.events.clear();
            IS(f.lease.open(inheritedScanout(),0x800000,1000),Ok);
            CHECK(f.delay.elapsed>=before+190 && f.lease.state()==InheritedScanoutState::Held);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            IS(f.lease.ready(pipe),Ok);IS(f.lease.ready(uint8_t(1-pipe)),Ownership);
            CHECK(f.policy.retainedUses()==1);IS(f.policy.close(),Busy);IS(f.core.close(),Busy);
            IS(f.plane.capture(inheritedScanout(),0x800000),Ok);PlaneRetirement retired{};
            IS(f.plane.relocate(0x4000000,23592960,1000,retired),Ok);
            CHECK(retired.previousSurface==0x800000 && retired.currentSurface==0x4000000);
            IS(f.lease.close(1000),Busy);CHECK(f.lease.state()==InheritedScanoutState::Held);
            IS(f.lease.ready(pipe),Ok);IS(f.policy.close(),Busy);
            IS(f.plane.capture(inheritedScanout(),0x4000000),Ok);
            IS(f.plane.relocate(0x800000,23592960,1000,retired),Ok);
            f.finish();CHECK(!f.policy.retainedUses() && f.registers.requests==2);
        }
    });
    test("scanout.inherited_pending_latch_must_complete_before_adoption",[]{
        ScanoutFixture f;f.openPolicy();f.registers.data[0x701ac]=0x4000000;
        f.latchAt=f.delay.elapsed+100;const auto before=f.delay.elapsed;
        IS(f.lease.open(inheritedScanout(),0x800000,1000),Ok);
        CHECK(f.delay.elapsed>=before+290 && f.lease.inherited().live==0x800000);
        CHECK(!f.registers.trace.writes(0x7019c));f.finish();
    });
    test("scanout.pending_or_nonadvancing_frames_never_publish_lease",[]{
        for(unsigned failure=0;failure<3;++failure) {
            ScanoutFixture f;f.openPolicy();
            if(failure==0){f.latch=false;f.registers.data[0x701ac]=0x4000000;}
            if(failure==1)f.frames=false;
            if(failure==2)f.unstable=true;
            const auto start=f.delay.elapsed;IS(f.lease.open(inheritedScanout(),0x800000,317),Timeout);
            CHECK(f.delay.elapsed==start+317 && f.lease.state()==InheritedScanoutState::Faulted);
            IS(f.lease.ready(0),NotReady);IS(f.policy.close(),Busy);CHECK(f.policy.retainedUses()==1);
            IS(f.lease.close(0),Ok);CHECK(!f.policy.retainedUses());IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("scanout.failed_close_keeps_lease_for_guarded_return_or_retry",[]{
        ScanoutFixture f;f.openPolicy();IS(f.lease.open(inheritedScanout(),0x800000,1000),Ok);
        f.frames=false;IS(f.lease.close(317),Timeout);CHECK(f.lease.state()==InheritedScanoutState::Held);
        IS(f.lease.ready(0),Ok);IS(f.policy.close(),Busy);
        f.frames=true;f.finish();
    });
    test("scanout_argument_owner_and_geometry_checks",[]{
        ScanoutFixture f,foreign;f.openPolicy();foreign.openPolicy();
        InheritedScanout wrong(foreign.core,f.policy,0),inactive(f.core,f.policy,1),unsupported(f.core,f.policy,2);
        IS(wrong.open(inheritedScanout(),0x800000,1000),Ownership);
        IS(inactive.open(inheritedScanout(),0x800000,1000),NotReady);
        IS(unsupported.open(inheritedScanout(),0x800000,1000),Unsupported);
        IS(f.lease.open(inheritedScanout(),0x800001,1000),Ownership);
        IS(f.lease.open(inheritedScanout(),0x800000,0),Invalid);
        IS(f.lease.open(inheritedScanout(),0x800000,maxRetirementUs+1),Invalid);CHECK(!f.policy.retainedUses());
        f.registers.data[0x70188]=191;IS(f.lease.open(inheritedScanout(),0x800000,1000),Unsupported);
        CHECK(f.policy.retainedUses()==1);IS(f.lease.close(0),Ok);
        IS(f.policy.close(),Ok);IS(f.core.close(),Ok);IS(foreign.policy.close(),Ok);IS(foreign.core.close(),Ok);
    });
    test("scanout_detects_configuration_change_and_counter_reset",[]{
        for(bool reset:{false,true}) {
            ScanoutFixture f;f.openPolicy();const auto start=f.delay.elapsed;auto previous=f.registers.onRead;
            f.registers.onRead=[&](uint32_t address,uint32_t value) {
                auto result=previous(address,value);
                if(f.delay.elapsed>=start+100) {
                    if(reset && address==0x70040)return 1U;
                    if(!reset && address==0x701cc)return 1U;
                }
                return result;
            };
            IS(f.lease.open(inheritedScanout(),0x800000,1000),Ownership);
            IS(f.lease.close(0),Ok);IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("scanout_live_address_cannot_regress_after_first_observation",[]{
        ScanoutFixture f;f.openPolicy();const auto start=f.delay.elapsed;auto previous=f.registers.onRead;
        f.registers.onRead=[&](uint32_t address,uint32_t value) {
            auto result=previous(address,value);
            return address==0x701ac && f.delay.elapsed>=start+100?0x4000000U:result;
        };
        IS(f.lease.open(inheritedScanout(),0x800000,1000),Ownership);
        IS(f.lease.close(0),Ok);IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
    });
    test("scanout_immutable_configuration_guard_and_inaccessible_snapshot",[]{
        for(uint32_t address:{0x70188U,0x701ccU,0x7026cU}) {
            ScanoutFixture f;f.openPolicy();IS(f.lease.open(inheritedScanout(),0x800000,1000),Ok);
            auto original=f.registers.data[address];f.registers.data[address]^=1;
            IS(f.lease.ready(0),Ownership);CHECK(f.policy.retainedUses()==1);
            f.registers.data[address]=0xffffffff;IS(f.lease.ready(0),IO);
            f.registers.data[address]=original;f.finish();
        }
    });
    test("scanout_monotonic_deadline_includes_policy_and_mmio_cost",[]{
        for(bool backwards:{false,true}) {
            ScanoutFixture f;f.openPolicy();f.delay.elapsed=10000;auto previous=f.registers.onRead;bool charged=false;
            f.registers.onRead=[&](uint32_t address,uint32_t value) {
                auto result=previous(address,value);
                if(!charged && address==0x70188){charged=true;f.delay.elapsed=backwards?0:20000;}
                return result;
            };
            CHECK(f.lease.open(inheritedScanout(),0x800000,1000)==(backwards?Status::IO:Status::Timeout));
            CHECK(charged && f.lease.state()==InheritedScanoutState::Faulted && !f.registers.trace.writes(0x7019c));
            IS(f.lease.close(0),Ok);IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("scanout_real_resource_lease_drives_ram_publish_console_and_return",[]{
        ScanoutFixture f;
        const Scanout geometry{0x2000800000,512,256,61,2,32,PixelFormat::XRGB8888};
        auto &r=f.registers;
        r.data[0x70188]=4;r.data[0x70190]=0x0001003c;r.data[0x6001c]=0x003c0001;
        r.data[0x60000]=r.data[0x60004]=0x004f003c;r.data[0x60008]=0x0043003f;
        r.data[0x6000c]=0x00090001;r.data[0x60010]=0x00090000;r.data[0x60014]=0x00050004;
        r.data[0x6007c]=1;r.data[0x60030]=0x7e000001;r.data[0x60034]=90;
        r.data[0x60040]=2;r.data[0x60044]=135;
        for(unsigned level=1;level<6;++level)r.data[0x70240+4*level]=0;
        alignas(4096) uint32_t sourcePixels[1024]{},ramPixels[1024]{},consolePixels[1024]{};
        for(unsigned i=0;i<128;++i)sourcePixels[i]=0x12340000+i;
        auto &m=ApertureTest::model();m={};m.address=reinterpret_cast<uintptr_t>(sourcePixels);m.physical=geometry.base;
        auto firmware=new IOBufferMemoryDescriptor(4096);auto source=firmware->map(kIOMapAnywhere);
        m.address=reinterpret_cast<uintptr_t>(ramPixels);m.physical=0;
        RamHandoff handoff(f.controller);IS(handoff.prepare(geometry,0x800000,source),Ok);
        f.openPolicy();f.controller.inFramebufferGate=true;
        IS(f.lease.open(geometry,0x800000,1000),Ok);PlaneRetirement retired{};
        IS(handoff.commit(f.plane,1000,retired),Ok);
        for(unsigned i=0;i<1024;++i)CHECK(ramPixels[i]==0); // #36: no copy out of BAR2
        auto range=handoff.copyRange();CHECK(range);m.address=reinterpret_cast<uintptr_t>(consolePixels);
        auto map=range->map(kIOMapWriteCombineCache);range->release();
        ConsoleVideo ram{map->getVirtualAddress(),256,61,2,32,1,0,512,0};
        IS(handoff.observeRamConsole(ram,map,ram.base,0),Ok);map->release();
        IS(f.lease.close(1000),Busy);IS(f.policy.close(),Busy);
        IS(handoff.returnToInherited(f.plane,1000,retired),Ok);
        IS(f.lease.close(1000),Ok);IS(f.policy.close(),Ok);
        ConsoleVideo old{source->getVirtualAddress(),256,61,2,32,1,0,512,0};
        IS(handoff.observeInheritedConsole(old,source,old.base,0),Ok);
        f.controller.inFramebufferGate=false;
        IS(handoff.close(),Ok);IS(f.core.close(),Ok);
        CHECK(!f.controller.memory && !f.controller.users && !f.controller.displayGeneration);
        CHECK(f.controller.calls.size()==5 && r.requests==2);
        source->release();firmware->release();
    });
}
static void inheritedPolicyTests() {
    test("policy.concrete_fresh_ack_preserves_counts_and_restores_before_release",[]{
        for(uint8_t active:{1,2,3}) {
            PolicyFixture f(active);IS(f.policy.ready(),NotReady);IS(f.policy.close(),Ok);
            IS(f.core.open(),Ok);IS(f.policy.open(),Ok);CHECK(f.policy.state()==InheritedPolicyState::Held);
            CHECK(f.registers.requests==1 && f.registers.requestedWords[0].first==0xffffa0fa);
            CHECK(f.registers.requestedWords[0].second==0x28ca1cfb && f.registers.data[0x45230]==0xffffa6fa);
            CHECK(f.policy.inherited().qclkIndex==9 && f.policy.requested().qclkIndex==0);
            CHECK(f.policy.requested().cdclkMHz==652 && f.policy.requested().voltageIndex==2 &&
                  f.policy.requested().pipes==3 && f.policy.requested().phys==2 && f.policy.requested().plls==3);
            const auto messages=f.registers.messages.size()+f.registers.portB.messages.size();
            IS(f.policy.ready(),Ok);CHECK(f.core.retainedUses()==(active==3?3U:2U));
            InheritedPolicyUse use{};IS(f.policy.retainUse(use),Ok);const auto ops=f.registers.operations;
            IS(f.policy.close(),Busy);IS(f.core.close(),Busy);CHECK(f.registers.operations==ops && !f.policy.restoring());
            IS(f.policy.releaseUse({use.id,use.generation+1}),Invalid);IS(f.policy.releaseUse(use),Ok);
            IS(f.policy.releaseUse(use),Invalid);IS(f.policy.close(),Ok);
            CHECK(f.registers.requests==2 && f.registers.requestedWords[1].first==0x0080a0fa);
            CHECK(f.registers.data[0x45230]==0x0080a6fa && f.registers.data[0x45234]==0x28ca1cfb);
            CHECK(!f.core.retainedUses() && f.policy.state()==InheritedPolicyState::Empty);
            CHECK(f.registers.messages.size()+f.registers.portB.messages.size()==messages);
            IS(f.core.close(),Ok);
        }
    });
    test("policy.exclusive_core_reservation_capacity_and_generation",[]{
        PolicyFixture f;IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
        InheritedPolicy other(f.core,profile(0),profile(1),true);IS(other.open(),Busy);
        DisplayCoreUse rejected{};IS(f.core.retainPolicy(rejected),Busy);CHECK(!rejected.id);
        InheritedPolicyUse uses[8]{},extra{};
        for(auto &use:uses)IS(f.policy.retainUse(use),Ok);
        IS(f.policy.retainUse(extra),Busy);IS(f.policy.retainUse(uses[0]),Busy);
        CHECK(f.policy.retainedUses()==8);IS(f.policy.releaseUse(uses[4]),Ok);IS(f.policy.retainUse(extra),Ok);
        IS(f.policy.releaseUse(uses[4]),Invalid);
        for(unsigned i=0;i<8;++i)if(i!=4)IS(f.policy.releaseUse(uses[i]),Ok);
        IS(f.policy.releaseUse(extra),Ok);IS(f.policy.close(),Ok);IS(f.policy.open(),Ok);
        InheritedPolicyUse next{};IS(f.policy.retainUse(next),Ok);CHECK(next.generation!=extra.generation);
        IS(f.policy.releaseUse({next.id,extra.generation}),Invalid);IS(f.policy.releaseUse(next),Ok);
        IS(f.policy.close(),Ok);IS(other.open(),Ok);IS(other.close(),Ok);IS(f.core.close(),Ok);
    });
    test("policy.equal_inherited_request_still_obtains_fresh_ack",[]{
        PolicyFixture f(1,true);f.registers.data[0x45230]&=~0xf00U;f.registers.selectedIndex=0;
        IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
        CHECK(f.registers.requests==1 && !f.registers.trace.writes(0x45230));
        CHECK(f.policy.requested().qclkBandwidth==128 && f.policy.resources().required.bandwidth.sagvAllowed);
        IS(f.policy.close(),Ok);CHECK(f.registers.requests==2);IS(f.core.close(),Ok);
    });
    test("policy.timeout_retry_retains_original_and_all_leases",[]{
        PolicyFixture f(3);IS(f.core.open(),Ok);f.registers.stuck=true;
        IS(f.policy.open(),Timeout);CHECK(f.policy.state()==InheritedPolicyState::Faulted && f.registers.requests==1);
        CHECK(f.core.retainedUses()==3 && f.policy.inherited().qclkBandwidth==128);
        InheritedPolicyUse denied{};IS(f.policy.retainUse(denied),NotReady);IS(f.core.close(),Busy);
        f.registers.stuck=false;IS(f.policy.negotiate(),Ok);CHECK(f.registers.requests==2);
        IS(f.policy.ready(),Ok);IS(f.policy.close(),Ok);CHECK(f.registers.requests==3);IS(f.core.close(),Ok);
    });
    test("policy.restore_timeout_blocks_reentry_and_retries_saved_request",[]{
        PolicyFixture f;IS(f.core.open(),Ok);IS(f.policy.open(),Ok);f.registers.stuck=true;
        IS(f.policy.close(),Timeout);CHECK(f.policy.restoring() && f.core.retainedUses()==2);
        IS(f.policy.negotiate(),Busy);IS(f.policy.open(),Busy);IS(f.policy.ready(),NotReady);
        f.registers.stuck=false;IS(f.policy.close(),Ok);CHECK(f.registers.requests==3);
        CHECK((f.registers.data[0x45230]>>16)==128);IS(f.core.close(),Ok);
    });
    test("policy.partially_released_ports_do_not_repeat_restored_request",[]{
        PolicyFixture f(3);IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
        auto original=f.registers.onRead;bool failed=false;
        f.registers.onRead=[&](uint32_t address,uint32_t value) {
            if(!failed && f.registers.requests==2 && f.core.retainedUses()==2 && address==0x16fa00) {
                failed=true;return 0xffffffffU;
            }
            return original(address,value);
        };
        IS(f.policy.close(),IO);CHECK(failed && f.core.retainedUses()==2 && f.registers.requests==2);
        IS(f.policy.negotiate(),Busy);IS(f.policy.close(),Ok);
        CHECK(!f.core.retainedUses() && f.registers.requests==2);IS(f.core.close(),Ok);
    });
    test("policy.failed_prepare_and_c10_recovery_never_write_pmdemand",[]{
        for(bool wireFailure:{false,true}) {
            PolicyFixture f;IS(f.core.open(),Ok);
            if(wireFailure)f.registers.noReset=true;else f.registers.data[0x8f034]=0x80000000;
            CHECK(f.policy.open()==(wireFailure?Status::Timeout:Status::Unqualified));
            CHECK(!f.registers.requests && f.policy.state()==InheritedPolicyState::Faulted);
            IS(f.policy.negotiate(),NotReady);
            if(wireFailure){IS(f.policy.close(),Busy);f.registers.noReset=false;IS(f.policy.recoverMessages(),Ok);}
            IS(f.policy.close(),Ok);CHECK(!f.registers.requests && !f.core.retainedUses());IS(f.core.close(),Ok);
        }
    });
    test("policy.lost_resource_or_request_keeps_consumers_until_recovered",[]{
        for(uint32_t address:{0x7027cU,0x70240U,0x60040U,0x45230U}) {
            PolicyFixture f;IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
            InheritedPolicyUse use{};IS(f.policy.retainUse(use),Ok);const auto original=f.registers.data[address];
            if(address==0x7027c)f.registers.data[address]=0x01000000;
            else if(address==0x70240)f.registers.data[address]=0x80004019;
            else if(address==0x60040)f.registers.data[address]=78;
            else f.registers.data[address]^=0x10000;
            const auto requests=f.registers.requests;f.registers.trace.events.clear();
            CHECK(f.policy.ready()!=Status::Ok);CHECK(f.policy.state()==InheritedPolicyState::Faulted);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            IS(f.policy.close(),Busy);CHECK(f.policy.retainedUses()==1 && f.registers.requests==requests);
            f.registers.data[address]=original;IS(f.policy.negotiate(),Ok);IS(f.policy.ready(),Ok);
            IS(f.policy.releaseUse(use),Ok);IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("policy.no_more_writes_after_ownership_loss_mid_request",[]{
        PolicyFixture f;IS(f.core.open(),Ok);auto previous=f.registers.onWrite;bool revoked=false;
        unsigned laterWrites=0;
        f.registers.onWrite=[&](uint32_t address,uint32_t value) {
            if(revoked)++laterWrites;
            previous(address,value);
            if(address==0x45230 && !revoked){revoked=true;f.registers.data[0x8f034]=0x80000000;}
        };
        // The PMDemand request completes as one hardware handshake; every
        // later operation's entry check refuses with no writes.
        IS(f.policy.open(),Ok);CHECK(revoked && f.registers.requests==1);laterWrites=0;
        IS(f.policy.ready(),Unqualified);
        CHECK(f.core.retainedUses()==2);IS(f.policy.negotiate(),Unqualified);CHECK(!laterWrites);
        f.registers.onWrite=previous;f.registers.data[0x8f034]=0;
        IS(f.policy.negotiate(),Ok);IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
    });
    unsigned openOperations=0,closeOperations=0;
    {PolicyFixture f;IS(f.core.open(),Ok);IS(f.policy.open(),Ok);openOperations=f.registers.policyOperations;
     IS(f.policy.close(),Ok);closeOperations=f.registers.policyOperations-openOperations;IS(f.core.close(),Ok);}
    for(bool landed:{false,true})for(unsigned point=1;point<=openOperations;++point)
        test("policy.open_register_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            PolicyFixture f;IS(f.core.open(),Ok);f.registers.failPolicyAt=point;f.registers.landPolicyFailure=landed;
            IS(f.policy.open(),IO);CHECK(f.policy.state()==InheritedPolicyState::Faulted && f.core.retainedUses()==2);
            IS(f.core.close(),Busy);f.registers.failPolicyAt=0;
            if(point<=4)IS(f.policy.negotiate(),NotReady);
            else {IS(f.policy.negotiate(),Ok);CHECK(f.policy.inherited().qclkBandwidth==128);}
            IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        });
    for(bool landed:{false,true})for(unsigned point=1;point<=closeOperations;++point)
        test("policy.close_register_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            PolicyFixture f;IS(f.core.open(),Ok);IS(f.policy.open(),Ok);
            f.registers.failPolicyAt=f.registers.policyOperations+point;f.registers.landPolicyFailure=landed;
            IS(f.policy.close(),IO);CHECK(f.policy.state()==InheritedPolicyState::Faulted && f.core.retainedUses()==2);
            IS(f.policy.negotiate(),Busy);f.registers.failPolicyAt=0;IS(f.policy.close(),Ok);IS(f.core.close(),Ok);
        });
}
static void inheritedResourceTests() {
    test("resources.concrete_all_active_pipe_capture_and_minimum_request",[]{
        for(uint8_t active:{1,2,3})for(bool vtd:{false,true})for(bool sagv:{false,true}) {
            ResourceFixture f(active);
            if(!sagv)for(unsigned pipe=0;pipe<2;++pipe) {
                f.registers.data[0x70258+pipe*0x1000]=0;f.registers.data[0x7025c+pipe*0x1000]=0;
            }
            f.open();f.registers.trace.events.clear();InheritedResources out{};
            IS(captureInheritedResources(f.core,f.links,vtd,out),Ok);
            unsigned count=active==3?2:1;
            CHECK(out.ddb.activePipes==active && out.clocks.cdclkKHz==307200);
            CHECK(out.required.minimumCdclkKHz==177750);
            const auto &p=out.required.minimum;
            CHECK(p.voltageIndex==0 && p.qclkIndex==0 && p.pipes==count && p.dbufs==3);
            CHECK(p.phys==count && p.plls==count+1 && p.cdclkMHz==308 && p.ddiMHz==540 && p.scalers==7);
            CHECK(p.qclkBandwidth==(sagv?128U:65535U) && out.required.bandwidth.sagvAllowed==sagv);
            CHECK(out.required.bandwidth.requiredMBps==(vtd?(count==1?1494U:2987U):count*1422));
            CHECK(f.core.retainedUses()==count);IS(f.core.close(),Busy);
            // Only C10 readout traffic; no PMDemand, clock, DDB, WM or surface writes.
            for(auto e:f.registers.trace.events)if(e.kind=='W') {
                uint32_t offset=e.address>=0x16fc00?e.address-0x16fc00:e.address-0x16fa00;
                CHECK(offset==0x40 || offset==0x44 || offset==0x48 || offset==0x4c || offset==0x58 || offset==0x5c);
            }
            f.close();
        }
    });
    test("resources.require_matching_retained_core_pipe_owners",[]{
        ResourceFixture f(3),other;f.open();other.open();InheritedResources out{};out.required.minimumCdclkKHz=99;
        IS(captureInheritedResources(f.core,nullptr,false,out),Invalid);
        InheritedC10Owner *bad[2]{&f.a,nullptr};IS(captureInheritedResources(f.core,bad,false,out),NotReady);
        bad[1]=&f.a;IS(captureInheritedResources(f.core,bad,false,out),Ownership);
        bad[0]=&other.a;bad[1]=&f.b;IS(captureInheritedResources(f.core,bad,false,out),Ownership);
        IS(f.b.close(),Ok);IS(captureInheritedResources(f.core,f.links,false,out),NotReady);
        CHECK(out.required.minimumCdclkKHz==99);f.close();other.close();
    });
    test("resources.global_snapshots_must_not_change_during_link_readout",[]{
        const std::pair<uint32_t,uint32_t> mutations[]={
            {0x7027c,0x01000000},{0x46008,0x8f00fffe},{0x4578c,21},
            {0x45714,0x290a},{0x45700,0x282},{0x4438c,0x1c002000}};
        for(auto mutation:mutations) {
            ResourceFixture f;f.open();auto previous=f.registers.onWrite;bool changed=false;
            f.registers.onWrite=[&](uint32_t address,uint32_t value) {
                previous(address,value);
                if(!changed && address==0x16fa40 && (value&0x80000000)) {
                    changed=true;f.registers.data[mutation.first]=mutation.second;
                    if(mutation.first==0x46008) {
                        // A different internally valid clock, not an invalid ratio.
                        f.registers.data[0x4438c]=0x4000;
                        for(auto a:{0x45008,0x44fe8,0x44300,0x44304})f.registers.data[a]=0xc0020000;
                    }
                }
            };
            InheritedResources out{};out.required.minimumCdclkKHz=99;
            IS(captureInheritedResources(f.core,f.links,false,out),Busy);
            CHECK(changed && out.required.minimumCdclkKHz==99 && f.core.retainedUses()==1);f.close();
        }
    });
    test("resources_reject_unsupported_active_pipe_before_message_writes",[]{
        ResourceFixture f;f.registers.data[0x72008]=0xc0000000;
        f.registers.data[0x72180]=0x84000000;f.registers.data[0x7227c]=0x00ff0000;
        f.open();f.registers.trace.events.clear();InheritedResources out{};
        IS(captureInheritedResources(f.core,f.links,false,out),Unsupported);
        for(auto e:f.registers.trace.events)CHECK(e.kind=='R');f.close();
    });
    test("resources.table_voltage_and_exact_squash_shape",[]{
        ResourceFixture f;f.open();InheritedResources observed{};
        IS(captureInheritedResources(f.core,f.links,false,observed),Ok);
        const unsigned entries[][4]={
            {16,0xaaaa,153600,0},{16,0xad5a,172800,0},{16,0xb6b6,192000,0},
            {16,0xdbb6,211200,0},{16,0xeeee,230400,0},{16,0xf7de,249600,0},
            {16,0xfefe,268800,0},{16,0xfffe,288000,0},{16,0xffff,307200,0},
            {25,0xdbb6,330000,1},{25,0xeeee,360000,1},{25,0xf7de,390000,1},
            {25,0xfefe,420000,1},{25,0xfffe,450000,1},{25,0xffff,480000,1},
            {29,0xfefe,487200,2},{29,0xfffe,522000,2},{29,0xffff,556800,2},
            {34,0xfefe,571200,3},{34,0xfffe,612000,3},{34,0xffff,652800,3}};
        for(auto &entry:entries) {
            auto copy=observed;auto &c=copy.clocks;
            c.pllRatio=uint8_t(entry[0]);c.vcoKHz=entry[0]*38400;c.cdclkKHz=entry[2];
            c.mdclkCdclkRatio=uint8_t((c.vcoKHz+c.cdclkKHz-1)/c.cdclkKHz);
            c.squashLength=16;c.squashWaveform=uint16_t(entry[1]);
            LunarRamDemand out{};out.minimumCdclkKHz=99;
            CHECK(qualifyLunarRamResources(copy,false,out)==(entry[2]<177750?Status::Unqualified:Status::Ok));
            if(entry[2]>=177750)CHECK(out.minimum.voltageIndex==entry[3] && out.minimum.cdclkMHz==(entry[2]+999)/1000);
            else CHECK(out.minimumCdclkKHz==99);
            if(entry[1]==0xffff) {c.squashLength=0;c.squashWaveform=0;IS(qualifyLunarRamResources(copy,false,out),Ok);}
        }
        for(unsigned invalid=0;invalid<6;++invalid) {
            auto copy=observed;auto &c=copy.clocks;
            if(invalid==0)c.referenceKHz=19200;
            if(invalid==1)c.cdclkDivider=4;
            if(invalid==2)c.vcoKHz+=38400;
            if(invalid==3)c.squashLength=8;
            if(invalid==4){c.cdclkKHz=288000;c.squashWaveform=0x7fff;} // same population, different gaps
            if(invalid==5)c.cdclkKHz=320000;
            LunarRamDemand out{};out.minimumCdclkKHz=99;IS(qualifyLunarRamResources(copy,false,out),Unqualified);
            CHECK(out.minimumCdclkKHz==99);
        }
        f.close();
    });
    test("resources_cross_component_inconsistency_and_transport_capacity",[]{
        ResourceFixture f(3);f.open();InheritedResources observed{};
        IS(captureInheritedResources(f.core,f.links,false,observed),Ok);
        for(unsigned invalid=0;invalid<13;++invalid) {
            auto copy=observed;Status expected=Status::Ownership;
            if(invalid==0)copy.ddb.poweredSlices=3;
            if(invalid==1)copy.ddb.poweredPipes=1;
            if(invalid==2)copy.ddb.allocations[0][0].relativeEnd++;
            if(invalid==3)copy.ddb.allocations[0][0].physicalEnd++;
            if(invalid==4){copy.ddb.allocations[0][1].enabled=true;expected=Status::Unsupported;}
            if(invalid==5)copy.links[1].port=C10Port::A;
            if(invalid==6)copy.links[0].pll.rateKHz++;
            if(invalid==7){copy.links[0].lanes=1;expected=Status::Unqualified;}
            if(invalid==8){copy.watermarks[0].enabledLevels=0;expected=Status::NotReady;}
            if(invalid==9){copy.timings[0].mode.pixelClockHz++;expected=Status::Invalid;}
            if(invalid==10){copy.ddb.joined=copy.clocks.joinedMbus=true;expected=Status::Unsupported;}
            if(invalid==11){copy.ddb.activePipes=4;expected=Status::Unsupported;}
            if(invalid==12){copy.memory.count=0;expected=Status::Unsupported;}
            LunarRamDemand out{};out.minimumCdclkKHz=99;CHECK(qualifyLunarRamResources(copy,false,out)==expected);
            CHECK(out.minimumCdclkKHz==99);
        }
        f.close();
    });
    test("resources_inaccessible_global_and_local_registers_keep_output_and_leases",[]{
        for(uint32_t address:{0x45700U,0x45710U,0x45780U,0x46070U,0x4438cU,0x70190U,0x70240U}) {
            ResourceFixture f;f.open();auto original=f.registers.data[address];
            f.registers.data[address]=0xffffffff;InheritedResources out{};out.required.minimumCdclkKHz=99;
            IS(captureInheritedResources(f.core,f.links,false,out),IO);
            CHECK(out.required.minimumCdclkKHz==99 && f.core.retainedUses()==1);IS(f.core.close(),Busy);
            f.registers.data[address]=original;f.close();
        }
    });
}
#include "BudgetTests.hpp"
static void inheritedC10OwnerTests() {
    test("c10_owner_no_cleanup_or_retry_write_after_mid_message_ownership_loss",[]{
        for(bool powerLost:{false,true})for(bool missingResponse:{false,true}) {
            InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
            f.registers.noResponse=missingResponse;
            const auto originalPower=f.registers.data[0x45404];auto wireWrite=f.registers.onWrite;
            bool lost=false;unsigned writesAfterLoss=0;
            f.registers.onWrite=[&](uint32_t address,uint32_t value) {
                if(lost)++writesAfterLoss;
                wireWrite(address,value);
                if(!lost && address==0x16fa40 && (value&0x80000000)) {
                    lost=true;
                    if(powerLost)f.registers.data[0x45404]&=~0x800U;
                    else f.registers.data[0x8f034]=0x80000000;
                }
            };
            // The readout transaction runs to its own end (a timeout, or the
            // exit check); nothing is published, and the next operations refuse
            // at entry with no writes while the port stays pinned.
            C10ActiveClock out{};out.pll.rateKHz=123;
            CHECK(f.owner.readClock(out)==(missingResponse?Status::Timeout:powerLost?Status::Ownership:Status::Unqualified));
            CHECK(lost && out.pll.rateKHz==123);writesAfterLoss=0;
            CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);
            CHECK(f.owner.close()!=Status::Ok);CHECK(f.owner.recover()!=Status::Ok);
            CHECK(!writesAfterLoss);IS(f.core.close(),Busy);
            f.registers.onWrite=wireWrite;f.registers.data[0x45404]=originalPower;
            f.registers.data[0x8f034]=0;f.registers.noResponse=false;
            IS(f.owner.recover(),Ok);IS(f.owner.readClock(out),Ok);IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner.clock_and_timing_are_captured_under_one_owner",[]{
        for(unsigned port=0;port<2;++port)for(uint8_t pipe=0;pipe<2;++pipe)
        for(bool reversed:{false,true})for(unsigned lanes:{1U,2U,4U}) {
            InheritedC10Fixture f(port,pipe);TimingMemory timing(pipe);
            f.registers.data.insert(timing.data.begin(),timing.data.end());
            f.registers.data[0x60400+uint32_t(pipe)*0x1000]=0x82010000|((port+1)<<27)|((lanes-1)<<1);
            activeClockFixture(f.registers,6,false,lanes,reversed);
            IS(f.core.open(),Ok);InheritedC10Owner owner(f.core,pipe,profile(port,reversed));IS(owner.open(),Ok);
            C10ActiveClock clock{};InheritedTiming captured{};IS(owner.readLink(clock,captured),Ok);
            CHECK(clock.port==C10Port(port) && clock.lanes==lanes && clock.laneReversal==reversed);
            CHECK(captured.mode.width==2880 && captured.mode.height==1920 && captured.mode.pixelClockHz==355500000);
            CHECK(captured.mode.hPositive && !captured.mode.vPositive && captured.setContextLatency==3);
            CHECK(f.core.retainedUses()==1);IS(owner.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner.failed_link_capture_keeps_both_outputs_and_resources",[]{
        for(unsigned failure=0;failure<4;++failure) {
            InheritedC10Fixture f;TimingMemory timing(0);f.registers.data.insert(timing.data.begin(),timing.data.end());
            IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
            auto wireRead=f.registers.onRead;bool changed=false;
            f.registers.onRead=[&](uint32_t address,uint32_t value) {
                if(address==0x60000 && !changed) {
                    changed=true;
                    if(failure==0)f.registers.data[0x60040]=0; // invalid transport ratio
                    if(failure==1)f.registers.phy[{0,0xc02}]-=2; // different, internally stable PLL
                    if(failure==2)f.registers.data[0x8f034]=0x80000000; // lost firmware exclusion
                    if(failure==3)f.registers.failAt=f.registers.operations+1;
                }
                return wireRead(address,value);
            };
            C10ActiveClock clock{};clock.pll.rateKHz=123;InheritedTiming captured{};captured.mode.width=77;
            const auto result=f.owner.readLink(clock,captured);
            CHECK(result==(failure==0?Status::Invalid:failure==1?Status::Ownership:failure==2?Status::Unqualified:Status::IO));
            CHECK(clock.pll.rateKHz==123 && captured.mode.width==77 && changed);
            CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);IS(f.core.close(),Busy);
            f.registers.data[0x8f034]=0;f.registers.failAt=0;
            // Timing/PLL contents were observed, never programmed by this owner.
            IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner.core_port_exclusivity_tokens",[]{
        CoreFixture f;IS(f.owner.open(),Ok);DisplayCoreUse a{},b{},generic{},duplicate{};
        IS(f.owner.retainUse(generic),Ok);IS(f.owner.retainPort(C10Port::A,a),Ok);
        IS(f.owner.retainPort(C10Port::B,b),Ok);IS(f.owner.retainPort(C10Port::A,duplicate),Busy);
        IS(f.owner.retainPort(C10Port(2),duplicate),Invalid);CHECK(!duplicate.id);
        IS(f.owner.portReady(C10Port::A,a),Ok);IS(f.owner.portReady(C10Port::B,a),Ownership);
        IS(f.owner.portReady(C10Port::A,generic),Ownership);IS(f.owner.portReady(C10Port::A,{}),Invalid);
        IS(f.owner.portReady(C10Port::A,{a.id,a.generation+1}),Invalid);IS(f.owner.close(),Busy);
        IS(f.owner.releaseUse(a),Ok);IS(f.owner.retainPort(C10Port::A,duplicate),Ok);
        IS(f.owner.portReady(C10Port::A,a),Ownership);IS(f.owner.releaseUse(a),Invalid);
        IS(f.owner.releaseUse(duplicate),Ok);IS(f.owner.releaseUse(b),Ok);IS(f.owner.releaseUse(generic),Ok);
        IS(f.owner.close(),Ok);
    });
    test("c10_owner.real_core_clock_and_retirement",[]{
        for(unsigned port=0;port<2;++port)for(uint8_t pipe=0;pipe<2;++pipe) {
            InheritedC10Fixture f(port,pipe);IS(f.owner.open(),NotReady);IS(f.owner.close(),Ok);
            IS(f.core.open(),Ok);f.registers.trace.events.clear();IS(f.owner.open(),Ok);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            CHECK(f.core.retainedUses()==1);IS(f.owner.open(),Busy);IS(f.core.close(),Busy);
            IS(f.owner.c10MessageReady(port?C10Port::A:C10Port::B),Ownership);
            InheritedC10Owner contender(f.core,pipe,profile(port));IS(contender.open(),Busy);
            C10ActiveClock out{};IS(f.owner.readClock(out),Ok);
            CHECK(out.port==(port?C10Port::B:C10Port::A) && out.pll.rateKHz==540000 && out.lanes==4 && !out.pll.ssc);
            CHECK(f.registers.data[f.registers.base+0x58]==0x4000a000);
            CHECK(f.registers.data[f.registers.base+0x5c]==0x2000a000);
            CHECK(f.registers.value(0,0xc70)==6); // access bit deliberately retained, as Linux does
            for(auto m:f.registers.messages)if(m.command!=3)CHECK(m.address==0xc70 && m.value==6);
            f.registers.trace.events.clear();IS(f.owner.close(),Ok);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            CHECK(!f.core.retainedUses());IS(f.owner.c10MessageReady(profile(port).port),NotReady);
            IS(contender.open(),Ok);IS(contender.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner_never_reads_unpowered_pipes",[]{
        InheritedC10Fixture f;f.registers.data[0x45400]=0x80a;f.registers.data[0x45404]=0x80000405;
        IS(f.core.open(),Ok);CHECK(f.core.pipes()==1);
        for(unsigned pipe=1;pipe<4;++pipe) {
            f.registers.data[0x5f034+pipe*0x400]=0xffffffff;
            f.registers.data[0x60400+pipe*0x1000]=0xffffffff;
            f.registers.data[0x70b08+pipe*0x1000]=0xffffffff;
        }
        IS(f.owner.open(),Ok);C10ActiveClock out{};IS(f.owner.readClock(out),Ok);
        IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
    std::vector<std::pair<uint32_t,uint32_t>> rejected;
    for(unsigned handler=0;handler<8;++handler) {
        rejected.push_back({0x8f034+handler*4,0x80000000});
        // Even a neutralized event with sticky ENABLE is outside this owner.
        rejected.push_back({0x8f034+handler*4,0x80030000});
        for(unsigned pipe=0;pipe<4;++pipe)rejected.push_back({0x5f034+pipe*0x400+handler*4,0x80000000});
    }
    for(unsigned pipe=0;pipe<4;++pipe) {
        rejected.push_back({0x45250,1U<<(pipe*4)});
        rejected.push_back({0x5f098+pipe*0x400,0x80000000});
        for(unsigned engine=0;engine<3;++engine)for(uint32_t bit:{1U,0x80000000U})
            rejected.push_back({0x70b08+pipe*0x1000+engine*0x100,bit});
        if(pipe)rejected.push_back({0x60400+pipe*0x1000,0x8a000006});
    }
    rejected.push_back({0x60800,0x80000000});rejected.push_back({0x60840,0x20000000});
    rejected.push_back({0x60900,0x80000000});rejected.push_back({0x60940,0x10000000});
    rejected.push_back({0x60400,0x92000006}); // route moved to B
    rejected.push_back({0x60400,0x8a000002}); // lane count disagrees with DDI
    for(auto entry:rejected)test("c10_owner_guard_"+std::to_string(entry.first)+"_"+std::to_string(entry.second),[=]{
        InheritedC10Fixture f;IS(f.core.open(),Ok);const auto original=f.registers.data[entry.first];
        f.registers.data[entry.first]=entry.second;f.registers.trace.events.clear();
        CHECK(f.owner.open()!=Status::Ok);CHECK(f.owner.state()==InheritedC10State::Empty && !f.core.retainedUses());
        for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
        f.registers.data[entry.first]=original;IS(f.owner.open(),Ok);
        f.registers.data[entry.first]=entry.second;f.registers.trace.events.clear();
        C10ActiveClock out{};out.pll.rateKHz=123;CHECK(f.owner.readClock(out)!=Status::Ok);CHECK(out.pll.rateKHz==123);
        CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);
        CHECK(f.owner.close()!=Status::Ok);CHECK(f.owner.recover()!=Status::Ok);IS(f.core.close(),Busy);
        for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
        f.registers.data[entry.first]=original;IS(f.owner.recover(),Ok);IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
    test("c10_owner_preexisting_messages_are_not_reset_or_adopted",[]{
        for(uint32_t offset:{0x40U,0x44U,0x48U,0x4cU})for(uint32_t bit:{0x80000000U,0x8000U}) {
            InheritedC10Fixture f;IS(f.core.open(),Ok);f.registers.data[f.registers.base+offset]=bit;
            f.registers.trace.events.clear();IS(f.owner.open(),Busy);CHECK(!f.core.retainedUses());
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            CHECK(f.registers.data[f.registers.base+offset]==bit);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner_unretired_wire_blocks_close_and_recovery_is_explicit",[]{
        for(uint32_t offset:{0x40U,0x44U,0x48U,0x4cU})for(uint32_t bit:{0x80000000U,0x8000U}) {
            InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
            f.registers.data[f.registers.base+offset]=bit;f.registers.trace.events.clear();
            IS(f.owner.close(),Busy);IS(f.core.close(),Busy);CHECK(f.core.retainedUses()==1);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            IS(f.owner.c10MessageReady(C10Port::A),NotReady);IS(f.owner.recover(),Ok);
            CHECK(f.registers.resets==2);IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    test("c10_owner_failed_reset_retains_port_and_core_until_retry",[]{
        InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
        f.registers.noReset=true;C10ActiveClock out{};out.pll.rateKHz=123;
        IS(f.owner.readClock(out),Timeout);CHECK(out.pll.rateKHz==123);
        CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);
        IS(f.owner.close(),Busy);IS(f.owner.recover(),Timeout);IS(f.core.close(),Busy);
        f.registers.noReset=false;IS(f.owner.recover(),Ok);IS(f.owner.readClock(out),Ok);
        IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
    for(uint32_t offset:{0x58U,0x5cU,0x40U,0x44U,0x48U,0x4cU})for(bool landed:{false,true})
        test("c10_owner_message_write_failure_"+std::to_string(offset)+"_"+std::to_string(landed),[=]{
            InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);
            f.registers.failWrite=f.registers.base+offset;f.registers.failures=100;f.registers.landFailure=landed;
            C10ActiveClock out{};out.pll.rateKHz=123;IS(f.owner.readClock(out),IO);CHECK(out.pll.rateKHz==123);
            CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);IS(f.core.close(),Busy);
            f.registers.failures=0;IS(f.owner.recover(),Ok);IS(f.owner.readClock(out),Ok);
            IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
        });
    test("c10_owner_lost_port_state_and_power_prevent_recovery_writes",[]{
        for(uint32_t address:{0x16fa00U,0x16fa04U,0x16fa60U,0x64000U,0x45404U}) {
            InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);auto original=f.registers.data[address];
            f.registers.data[address]^=address==0x45404?0x800:0x100;f.registers.trace.events.clear();
            CHECK(f.owner.recover()!=Status::Ok);CHECK(f.owner.close()!=Status::Ok);IS(f.core.close(),Busy);
            for(auto e:f.registers.trace.events)CHECK(e.kind=='R');
            f.registers.data[address]=original;IS(f.owner.recover(),Ok);IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
        }
    });
    unsigned openOps=0,closeOps=0;
    {InheritedC10Fixture f;IS(f.core.open(),Ok);auto start=f.registers.operations;
     IS(f.owner.open(),Ok);openOps=f.registers.operations-start;start=f.registers.operations;
     IS(f.owner.close(),Ok);closeOps=f.registers.operations-start;IS(f.core.close(),Ok);}
    for(unsigned point=1;point<=openOps;++point)test("c10_owner_open_read_failure_"+std::to_string(point),[=]{
        InheritedC10Fixture f;IS(f.core.open(),Ok);f.registers.trace.events.clear();
        f.registers.failAt=f.registers.operations+point;IS(f.owner.open(),IO);
        CHECK(f.owner.state()==InheritedC10State::Empty && !f.core.retainedUses());
        for(auto e:f.registers.trace.events)CHECK(e.kind!='W');
        f.registers.failAt=0;IS(f.owner.open(),Ok);IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
    for(unsigned point=1;point<=closeOps;++point)test("c10_owner_close_read_failure_"+std::to_string(point),[=]{
        InheritedC10Fixture f;IS(f.core.open(),Ok);IS(f.owner.open(),Ok);f.registers.trace.events.clear();
        f.registers.failAt=f.registers.operations+point;IS(f.owner.close(),IO);
        CHECK(f.owner.state()==InheritedC10State::Faulted && f.core.retainedUses()==1);IS(f.core.close(),Busy);
        for(auto e:f.registers.trace.events)CHECK(e.kind!='W');
        f.registers.failAt=0;IS(f.owner.close(),Ok);IS(f.core.close(),Ok);
    });
}
static void coreOwnerTests() {
    test("core_owner.real_transport_power_and_use_lifetime",[]{
        CoreFixture f;IS(f.owner.displayReady(),NotReady);IS(f.owner.close(),Ok);
        IS(f.owner.open(),Ok);CHECK(f.owner.state()==DisplayCoreOwnerState::Held && f.owner.pipes()==15);
        CHECK(f.owner.power().state()==InheritedPowerState::Held && f.registers.data[0x45404]==0x8003fc0f);
        IS(f.owner.displayReady(),Ok);IS(f.owner.open(),Busy);
        DisplayCoreUse use{};f.controller.inFramebufferGate=true;IS(f.owner.retainUse(use),Ok);
        const auto operations=f.registers.operations;
        IS(f.owner.close(),Busy);CHECK(f.registers.operations==operations && !f.controller.displayCloses);
        CHECK(f.owner.state()==DisplayCoreOwnerState::Held && f.owner.retainedUses()==1);
        IS(f.owner.releaseUse({use.id,use.generation+1}),Invalid);IS(f.owner.releaseUse({}),Invalid);
        IS(f.owner.releaseUse(use),Ok);IS(f.owner.releaseUse(use),Invalid);
        f.controller.inFramebufferGate=false;IS(f.owner.close(),Ok);
        CHECK(f.owner.state()==DisplayCoreOwnerState::Empty && !f.owner.pipes() && !f.controller.displayGeneration);
        CHECK(f.registers.data[0x45404]==0x80015405 && f.controller.displayCloses==1);
        IS(f.owner.open(),Ok);DisplayCoreUse next{};IS(f.owner.retainUse(next),Ok);
        CHECK(next.generation!=use.generation);IS(f.owner.releaseUse({next.id,use.generation}),Invalid);
        CHECK(f.owner.retainedUses()==1);IS(f.owner.releaseUse(next),Ok);IS(f.owner.close(),Ok);
    });
    test("core_owner_use_capacity_duplicate_and_slot_reuse",[]{
        CoreFixture f;IS(f.owner.open(),Ok);DisplayCoreUse uses[16]{};
        for(auto &use:uses)IS(f.owner.retainUse(use),Ok);
        DisplayCoreUse extra{};IS(f.owner.retainUse(extra),Busy);CHECK(!extra.id && !extra.generation);
        IS(f.owner.retainUse(uses[0]),Busy);CHECK(f.owner.retainedUses()==16);
        IS(f.owner.releaseUse(uses[7]),Ok);IS(f.owner.retainUse(extra),Ok);CHECK(extra.id!=uses[7].id);
        IS(f.owner.releaseUse(uses[7]),Invalid);IS(f.owner.close(),Busy);
        for(unsigned i=0;i<16;++i)if(i!=7)IS(f.owner.releaseUse(uses[i]),Ok);
        IS(f.owner.releaseUse(extra),Ok);IS(f.owner.close(),Ok);
    });
    test("core_owner_discovery_change_before_and_after_adoption",[]{
        for(bool during:{false,true}) {
            CoreFixture f;f.registers.data[0x45400]=0x80a;f.registers.data[0x45404]=0x80000405;
            bool changed=false;
            if(during)f.registers.onRead=[&](uint32_t address,uint32_t value){
                if(address==0x45404 && (value&0x800) && !changed) {
                    changed=true;f.registers.data[0x45400]|=0x2000;
                    f.registers.data[0x45404]|=0x1000;return f.registers.data[0x45404];
                }
                return value;
            };
            if(during) {IS(f.owner.open(),Ownership);CHECK(f.owner.state()==DisplayCoreOwnerState::Faulted);}
            else {
                IS(f.owner.open(),Ok);CHECK(f.owner.pipes()==1);
                f.registers.data[0x45400]|=0x2000;f.registers.data[0x45404]|=0x1000;
                IS(f.owner.displayReady(),Ownership);DisplayCoreUse rejected{};
                IS(f.owner.retainUse(rejected),Ownership);CHECK(!rejected.id);
            }
            CHECK(f.controller.displayGeneration && f.owner.power().pipes()==1);
            IS(f.owner.close(),Ok);CHECK((f.registers.data[0x45404]&0x1000)!=0);
        }
    });
    test("core_owner_failed_restore_retains_mapping_and_disables_readiness",[]{
        CoreFixture f;IS(f.owner.open(),Ok);f.registers.data[0x45400]&=~0x20000U;
        IS(f.owner.close(),Busy);CHECK(f.owner.state()==DisplayCoreOwnerState::Faulted && f.controller.displayGeneration);
        CHECK(f.registers.data[0x45404]==0x8003fc0f);IS(f.owner.displayReady(),NotReady);IS(f.owner.open(),Busy);
        f.registers.data[0x45400]|=0x20000U;f.controller.displayCloseResult=BigSurfGpu::Result::Io;
        IS(f.owner.close(),IO);CHECK(f.owner.power().state()==InheritedPowerState::Empty && f.controller.displayGeneration);
        IS(f.owner.displayReady(),NotReady);f.controller.displayCloseResult=BigSurfGpu::Result::Ok;
        IS(f.owner.close(),Ok);CHECK(!f.controller.displayGeneration);
    });
    test("core_owner_open_failures_and_no_powered_pipes",[]{
        CoreFixture f;f.controller.displayOpenResult=BigSurfGpu::Result::Io;IS(f.owner.open(),IO);
        CHECK(f.owner.state()==DisplayCoreOwnerState::Empty && !f.registers.operations);
        f.controller.displayOpenResult=BigSurfGpu::Result::Ok;
        f.registers.data[0x45400]=0xa;f.registers.data[0x45404]=0x80000005;
        IS(f.owner.open(),NotReady);CHECK(f.owner.state()==DisplayCoreOwnerState::Faulted);
        CHECK(!f.registers.trace.writes(0x45404) && f.controller.displayGeneration);IS(f.owner.close(),Ok);
        f.registers.data[0x510a0]=0x07800000;IS(f.owner.open(),Unsupported);IS(f.owner.close(),Ok);
    });
    test("core_owner_qualifies_queue_pause_and_holds_its_use",[]{
        CoreFixture f;IS(f.owner.open(),Ok);DisplayCoreUse use{};IS(f.owner.retainUse(use),Ok);
        FlipQueuePause queue(f.owner.registers(),f.owner.delay(),f.owner,f.owner.power(),0,{});
        // Fixture DMC enable=0, idle queue: read-only ownership path.
        IS(queue.acquire(),Ok);IS(f.owner.close(),Busy);IS(queue.ready(),Ok);
        IS(queue.restore(),Ok);IS(f.owner.releaseUse(use),Ok);IS(f.owner.close(),Ok);
    });
    test("core_owner_pmdemand_timeout_recovery_and_policy_restore",[]{
        struct DemandCoreMemory : FullWellMemory {
            unsigned requests=0,remaining=0;bool stuck=false;
            DemandCoreMemory() {
                data[0x45230]=0x008000f2;data[0x45234]=0x28c21c73;
                onRead=[this](uint32_t address,uint32_t value) {
                    if(address==0x45234 && (value&0x80000000U) && !stuck && remaining && !--remaining)
                        return data[address]=value&~0x80000000U;
                    return value;
                };
            }
            Status write32(uint32_t address,uint32_t value) override {
                if(address==0x45404)return FullWellMemory::write32(address,value);
                CHECK(address==0x45230 || address==0x45234);
                if(fault())return Status::IO;
                trace.push('W',address,value);data[address]=value;
                if(address==0x45234 && (value&0x80000000U)){++requests;remaining=2;}
                return Status::Ok;
            }
        } registers;
        Clock clock;CoreRegisterPort port(registers,clock);BigSurfGpu::Controller controller;
        controller.displayPort=&port;DisplayCoreOwner owner(controller);IS(owner.open(),Ok);
        DisplayCoreUse use{};IS(owner.retainUse(use),Ok);
        PmDemand policy(owner.registers(),owner.delay(),true);PmDemandParams inherited{};
        IS(policy.read(inherited),Ok);CHECK(inherited.qclkBandwidth==128 && inherited.pipes==3);
        auto requested=inherited;requested.qclkBandwidth=65535;registers.stuck=true;
        IS(policy.pre(inherited,requested,true),Timeout);IS(owner.close(),Busy);
        CHECK(owner.state()==DisplayCoreOwnerState::Held && controller.displayGeneration && registers.requests==1);
        PmDemandParams rejected{};IS(policy.read(rejected),NotReady);
        registers.stuck=false;IS(policy.pre(inherited,requested,true),Ok);IS(policy.read(rejected),Ok);
        CHECK(rejected.qclkBandwidth==65535 && registers.requests==2);
        IS(policy.post(inherited),Ok);CHECK(registers.requests==3);
        CHECK(registers.data[0x45230]==0x008000f2 && registers.data[0x45234]==0x28c21c73);
        IS(owner.releaseUse(use),Ok);IS(owner.close(),Ok);CHECK(!controller.displayGeneration);
    });
    test("core_owner_use_can_retire_after_power_loss_but_close_cannot_hide_it",[]{
        CoreFixture f;IS(f.owner.open(),Ok);DisplayCoreUse use{};IS(f.owner.retainUse(use),Ok);
        f.registers.data[0x45404]&=~0x800U;IS(f.owner.displayReady(),Ownership);
        DisplayCoreUse rejected{};IS(f.owner.retainUse(rejected),Ownership);
        // Caller asserts dependent work is retired; releasing bookkeeping does
        // not cause any power/map operation or certify the lost hardware state.
        auto count=f.registers.operations;IS(f.owner.releaseUse(use),Ok);CHECK(f.registers.operations==count);
        IS(f.owner.close(),Ok); // BIOS still holds all wells, so restoration is safe.
    });
    unsigned openOps=0,closeOps=0;
    {CoreFixture f;IS(f.owner.open(),Ok);openOps=f.registers.operations;auto before=f.registers.operations;
     IS(f.owner.close(),Ok);closeOps=f.registers.operations-before;}
    for(bool landed:{false,true})for(unsigned point=1;point<=openOps;++point)
        test("core_owner.open_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            CoreFixture f;f.registers.failAt=point;f.registers.landFailedWrite=landed;
            IS(f.owner.open(),IO);IS(f.owner.displayReady(),NotReady);
            CHECK(f.owner.state()==DisplayCoreOwnerState::Faulted && f.controller.displayGeneration);
            f.registers.failAt=0;IS(f.owner.close(),Ok);
            CHECK(!f.controller.displayGeneration && f.registers.data[0x45404]==0x80015405);
        });
    for(bool landed:{false,true})for(unsigned point=1;point<=closeOps;++point)
        test("core_owner.close_failure_"+std::to_string(landed)+"_"+std::to_string(point),[=]{
            CoreFixture f;IS(f.owner.open(),Ok);f.registers.failAt=f.registers.operations+point;
            f.registers.landFailedWrite=landed;IS(f.owner.close(),IO);IS(f.owner.displayReady(),NotReady);
            CHECK(f.owner.state()==DisplayCoreOwnerState::Faulted && f.controller.displayGeneration);
            f.registers.failAt=0;IS(f.owner.close(),Ok);
            CHECK(!f.controller.displayGeneration && f.registers.data[0x45404]==0x80015405);
        });
}
static void displayIoTests() {
    test("display_io.controller_lifetime_and_gated_register_access",[]{
        BigSurfGpu::Controller controller;RawDisplayPort raw;controller.displayPort=&raw;DisplayIo io(controller);
        uint32_t out=7;IS(io.read32(0x510a0,out),NotReady);IS(io.write32(0x45404,1),NotReady);
        io.sleepUs(10);CHECK(raw.elapsed==0);IS(io.close(),Ok);CHECK(!controller.displayCloses);
        IS(io.open(),Ok);CHECK(io.isOpen() && controller.displayOpens==1);IS(io.open(),Busy);
        controller.inFramebufferGate=true;
        raw.nextValue=0x05000004;IS(io.read32(0x510a0,out),Ok);CHECK(out==0x05000004);
        IS(io.write32(0x7019c,0x4000000),Ok);CHECK(raw.writeAddress==0x7019c && raw.writeValue==0x4000000);
        io.sleepUs(50);CHECK(raw.elapsed==50 && controller.displayOpens==1 && !controller.displayCloses);
        controller.inFramebufferGate=false;IS(io.close(),Ok);CHECK(!io.isOpen() && controller.displayCloses==1);
        IS(io.read32(0x510a0,out),NotReady);IS(io.open(),Ok);CHECK(controller.displayGeneration==2);IS(io.close(),Ok);
    });
    test("display_io.passive_trace_ring_records_successful_accesses_only",[]{
        using E=DisplayIo::TraceEntry;
        BigSurfGpu::Controller controller;RawDisplayPort raw;controller.displayPort=&raw;DisplayIo io(controller);
        E out[DisplayIo::traceSize+4]{};
        CHECK(io.trace(out,DisplayIo::traceSize)==0);
        uint32_t value=0;IS(io.read32(0x510a0,value),NotReady);CHECK(io.trace(out,4)==0);
        IS(io.open(),Ok);
        raw.nextValue=0x05000004;IS(io.read32(0x510a0,value),Ok);
        IS(io.write32(0x45404,0x800),Ok);
        IS(io.read32(0xa188,value),Invalid);
        raw.readResult=BigSurfGpu::Result::Io;IS(io.read32(0x70180,value),IO);raw.readResult=BigSurfGpu::Result::Ok;
        const auto reads=raw.reads,writes=raw.writes;
        CHECK(io.trace(out,DisplayIo::traceSize)==2);
        CHECK(out[0].offset==0x510a0 && out[0].value==0x05000004);
        CHECK(out[1].offset==(0x45404|DisplayIo::traceWrite) && out[1].value==0x800);
        CHECK(io.trace(out,1)==1 && out[0].offset==(0x45404|DisplayIo::traceWrite));
        CHECK(raw.reads==reads && raw.writes==writes); // trace() does no MMIO
        for(uint32_t i=0;i<DisplayIo::traceSize+3;++i){raw.nextValue=i;IS(io.read32(0x40000+4*i,value),Ok);}
        CHECK(io.trace(out,DisplayIo::traceSize+4)==DisplayIo::traceSize);
        CHECK(out[0].offset==0x40000+4*3 && out[0].value==3);
        CHECK(out[DisplayIo::traceSize-1].offset==0x40000+4*(DisplayIo::traceSize+2) &&
              out[DisplayIo::traceSize-1].value==DisplayIo::traceSize+2);
        IS(io.close(),Ok);CHECK(io.trace(out,DisplayIo::traceSize)==DisplayIo::traceSize);
        IS(io.open(),Ok);io.freezeTrace();raw.nextValue=0x1234;IS(io.read32(0x40000,value),Ok);
        CHECK(io.trace(out,DisplayIo::traceSize)==DisplayIo::traceSize &&
              out[DisplayIo::traceSize-1].offset==0x40000+4*(DisplayIo::traceSize+2)); // frozen
        IS(io.close(),Ok);
    });
    test("display_io.restricted_bar0_register_ranges",[]{
        BigSurfGpu::Controller controller;RawDisplayPort raw;controller.displayPort=&raw;DisplayIo io(controller);IS(io.open(),Ok);
        const uint32_t accepted[]={0x40000,0x45230,0x45404,0x510a0,0x5f078,0x7019c,0x8f034,0x9fffc,
                                  0x16fa00,0x16fa40,0x16fc10,0x16fc60,0x16fcfc,0xc7200,0xc7204,0xc7208,0xc720c,0xc7300,0xc730c};
        for(auto address:accepted){CHECK(DisplayIo::permits(address));uint32_t value=0;IS(io.read32(address,value),Ok);IS(io.write32(address,0),Ok);}
        const uint32_t denied[]={0,0xa188,0x4800,0x3fffc,0x40001,0x510a2,0xa0000,0x16f9fc,0x16fd00,
                                0x1901f8,0x38a188,0x800000,0xfffffffc,0xc71fc,0xc7210,0xc72fc,0xc7310,0xc8250};
        const auto reads=raw.reads,writes=raw.writes;
        for(auto address:denied){CHECK(!DisplayIo::permits(address));uint32_t value=99;IS(io.read32(address,value),Invalid);CHECK(value==99);IS(io.write32(address,1),Invalid);}
        CHECK(raw.reads==reads && raw.writes==writes);IS(io.close(),Ok);
    });
    test("display_io_transport_failures_preserve_outputs_and_retained_mapping",[]{
        using R=BigSurfGpu::Result;
        BigSurfGpu::Controller controller;RawDisplayPort raw;controller.displayPort=&raw;DisplayIo io(controller);
        controller.displayOpenResult=R::Io;IS(io.open(),IO);CHECK(!io.isOpen());
        controller.displayOpenResult=R::Ok;IS(io.open(),Ok);
        const R errors[]={R::Invalid,R::Exhausted,R::Conflict,R::NotReady,R::Busy,R::Io,R::Fault};
        const Status expected[]={Status::Invalid,Status::IO,Status::Ownership,Status::NotReady,Status::Busy,Status::IO,Status::IO};
        for(unsigned i=0;i<7;++i) {
            uint32_t value=99;raw.nextValue=55;raw.readResult=raw.writeResult=errors[i];
            CHECK(io.read32(0x510a0,value)==expected[i] && value==99);
            CHECK(io.write32(0x45404,0x800)==expected[i]);CHECK(io.isOpen());
        }
        raw.readResult=R::Ok;raw.nextValue=0xffffffff;uint32_t value=0;
        // Some interrupt masks legitimately read all ones; interpretation is
        // the register-specific client's responsibility, not this transport's.
        IS(io.read32(0x44404,value),Ok);CHECK(value==0xffffffff);
        controller.displayCloseResult=R::Busy;IS(io.close(),Busy);CHECK(io.isOpen());
        IS(io.read32(0x510a0,value),Ok);
        controller.displayCloseResult=R::Ok;IS(io.close(),Ok);CHECK(!io.isOpen());
    });
}
#include "EarlyRedirectTests.hpp"
#include "EarlyAdoptionTests.hpp"
#include "TakeoverFallbackTests.hpp"
static void surfaceInheritedTests() {
    test("surface_inherited.features_accept_cmtg_vrr_and_pipe_scaler_as_observed",[]{
        FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        r.data[0x60400]=0x8a010006;surfaceInheritedState(r.data);
        r.trace.events.clear();InheritedLinkRoute route{9,9};
        IS(checkInheritedFeatures(r,power,0,route),Ok);
        CHECK(route.port==0 && route.lanes==4 && route.ddiControl2==0x8 && route.vrrControl==0xa4000036 &&
              route.pipeScaler==0x80000200 && route.cmtgSecondary() && route.vrr() && route.scaled() &&
              route.vrrGuardband()==0x36);
        for(auto e:r.trace.events)CHECK(e.kind=='R'); // recorded, never written
    });
    test("surface_inherited.features_keep_every_other_refusal",[]{
        const std::pair<uint32_t,uint32_t> refused[]={
            {0x60404,0x8|0x10},             // port sync stays refused
            {0x60420,0xa4000036|1U<<28},    // VRR DC balance adjust
            {0x60420,0xa4000036|1U<<27},    // CMRR
            {0x60420,0x84000036},           // VRR enable without flip line
            {0x68180,0x80000200|1U<<25},    // scaler bound to plane 1, not the pipe
            {0x68180,0x80000200|7U<<25},
            {0x68280,0x80000200}};          // a second enabled scaler
        for(const auto &entry:refused) {
            FeatureMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            surfaceInheritedState(r.data);r.data[entry.first]=entry.second;InheritedLinkRoute route{9,9};
            IS(checkInheritedFeatures(r,power,0,route),Unsupported);CHECK(route.port==9 && route.lanes==9);
        }
    });
    test("surface_inherited.plane_matches_pipe_source_with_scaler",[]{
        Clock c;PlaneMemory r(0,c);surfaceScaledPlane(r.data);surfaceInheritedState(r.data);
        ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        IS(plane.capture(surfaceScanout(),0xfea00000),Ok);
        CHECK(plane.snapshot().scaler==0x80000200 && plane.snapshot().scalerSize==((2880U<<16)|1920));
        PlaneRetirement out{};IS(plane.relocate(0x1000000,3145728,1000,out),Ok);
        CHECK(r.trace.values(0x7019c)==std::vector<uint32_t>({0x1000000}));
        for(auto e:r.trace.events)if(e.kind=='W')CHECK(e.address==0x7019c);
    });
    test("surface_inherited.plane_scaler_window_and_source_are_exact",[]{
        // Unscaled, the 1024x768 plane does not match the native transcoder.
        const std::pair<uint32_t,uint32_t> bad[]={
            {0x68180,0},                          // no scaler: active must equal the plane
            {0x68180,0x80000200|1U<<25},          // plane-bound scaler
            {0x68174,(1023U<<16)|1920},           // window narrower than the source: downscale
            {0x68174,(2880U<<16)|767},
            {0x68174,(2881U<<16)|1920},           // outside the active area
            {0x68170,1U<<16},
            {0x68170,1},
            {0x6001c,0x03ff02fe}};                // PIPESRC differs from the plane
        for(const auto &entry:bad) {
            Clock c;PlaneMemory r(0,c);surfaceScaledPlane(r.data);surfaceInheritedState(r.data);
            r.data[entry.first]=entry.second;ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
            IS(plane.capture(surfaceScanout(),0xfea00000),Unsupported);CHECK(!plane.attemptedWrite());
        }
        // A changed scaler during the switch is a lost ownership, not a retirement.
        Clock c;PlaneMemory r(0,c);surfaceScaledPlane(r.data);surfaceInheritedState(r.data);
        ScanoutLease lease;InheritedPlane plane(r,c,lease,0);IS(plane.capture(surfaceScanout(),0xfea00000),Ok);
        r.data[0x68174]=(2878U<<16)|1920;PlaneRetirement out{};
        IS(plane.relocate(0x1000000,3145728,1000,out),Ownership);CHECK(!plane.attemptedWrite());
    });
    test("surface_inherited.timing_reads_source_and_vrr_lines",[]{
        TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        surfaceInheritedState(r.data,4938);r.data[0x6001c]=0x03ff02ff;
        InheritedTiming t;r.trace.events.clear();
        IS(readInheritedTiming(r,power,0,timingClock(),t),Ok);
        CHECK(t.mode.width==2880 && t.mode.height==1920 && t.scaled && t.planeWidth()==1024 && t.planeHeight()==768);
        CHECK(t.vrr.enabled && t.vrr.vmin==1975 && t.vrr.vmax==4938 && t.vrr.flipline==1975 && t.vrr.guardband==0x36);
        CHECK(r.trace.reads(0x60424)==2 && r.trace.reads(0x60434)==2 && r.trace.reads(0x60438)==2);
        for(auto e:r.trace.events)CHECK(e.kind=='R');
        // Without the scaler the source must be the full mode; without VRR the
        // VRR registers are never read.
        TimingMemory plain(0);Clock d2;InheritedPower p2(plain,d2);IS(p2.acquire(1),Ok);
        InheritedTiming u;IS(readInheritedTiming(plain,p2,0,timingClock(),u),Ok);
        CHECK(!u.scaled && !u.vrr.enabled && u.planeWidth()==2880 && !plain.trace.reads(0x60424));
        plain.data[0x6001c]=0x03ff02ff;IS(readInheritedTiming(plain,p2,0,timingClock(),u),Unsupported);
    });
    test("surface_inherited.timing_rejects_inconsistent_vrr_and_downscale",[]{
        const std::pair<uint32_t,uint32_t> bad[]={
            {0x60434,4938},                  // vmin above vmax
            {0x60438,1973},                  // flipline below vmin
            {0x60438,4938},                  // flipline above vmax
            {0x60420,0xa4000000},            // zero guardband
            {0x60420,0xa4000038},            // guardband reaches into active (1975 - 56 < 1920)
            {0x6001c,(2880U<<16)|1919}};     // source wider than the active area
        for(const auto &entry:bad) {
            TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
            surfaceInheritedState(r.data,4938);r.data[0x6001c]=0x03ff02ff;r.data[entry.first]=entry.second;
            InheritedTiming t;t.mode.width=7;IS(readInheritedTiming(r,power,0,timingClock(),t),Unsupported);
            CHECK(t.mode.width==7);
        }
        TimingMemory r(0);Clock delay;InheritedPower power(r,delay);IS(power.acquire(1),Ok);
        surfaceInheritedState(r.data,4938);r.data[0x6001c]=0x03ff02ff;r.data[0x60424]=0xffffffff;
        InheritedTiming t;IS(readInheritedTiming(r,power,0,timingClock(),t),IO);
    });
    test("surface_inherited.watermarks_use_plane_source_width",[]{
        const LunarLatencies latencies{{6,8,9,18,36,72},20};LinearWatermarks full,scaled;
        IS(computeLinearWatermarks(panelMode(),latencies,256,full),Ok);
        IS(computeLinearWatermarks(panelMode(),latencies,256,scaled,1024),Ok);
        // ceil(2880*4/512)+1 = 24 and ceil(1024*4/512)+1 = 9 blocks per line.
        CHECK(full.blocksPerLine==24 && scaled.blocksPerLine==9 && full.lineTimeUs==scaled.lineTimeUs);
        // WM0 method 1: 6us*355500kHz*4/512000 + 1 = 17.66 blocks; lines over 9 blocks = 2.
        CHECK(full.levels[0].lines==1 && scaled.levels[0].lines==2);
        LinearWatermarks unchanged{};unchanged.blocksPerLine=77;
        IS(computeLinearWatermarks(panelMode(),latencies,256,unchanged,2881),Invalid);CHECK(unchanged.blocksPerLine==77);
    });
    test("surface_inherited.prefill_adds_scaler_lines_and_uses_vrr_guardband",[]{
        const LunarLatencies latencies{{6,8,9,18,36,72},20};
        LinearPrefill plain,scaled,vrr;
        IS(computeLinearPrefill(prefillTiming(52),192000,latencies,256,plain),Ok);
        auto t=prefillTiming(52);t.scaled=true; // same plane width: only skl_scaler_1st_prefill_lines
        IS(computeLinearPrefill(t,192000,latencies,256,scaled),Ok);
        // 4.29578125 + 4 x 0.92578125 = 7.99890625 lines -> 8 (was 5).
        CHECK(plain.requiredLines[0]==5 && scaled.requiredLines[0]==8);
        auto v=prefillTiming(52);v.vrr={1975,4938,1975,0x36,true};
        IS(computeLinearPrefill(v,192000,latencies,256,vrr),Ok);
        CHECK(plain.availableLines==52 && vrr.availableLines==0x36); // intel_crtc_vblank_length
        v.vrr.guardband=4;LinearPrefill unchanged;unchanged.availableLines=999;
        IS(computeLinearPrefill(v,192000,latencies,256,unchanged),Unqualified);CHECK(unchanged.availableLines==999);
    });
    test("surface_inherited.retirement_budget_tracks_vrr_vmax",[]{
        InheritedTiming t;t.mode=panelMode(); // 3000x1975 at 355.5 MHz: 16.667 ms
        CHECK(retirementBudgetUs(t,100000)==100000);             // 3 x 16.7 ms -> floor
        t.vrr={1975,1975,1975,0x36,true};CHECK(retirementBudgetUs(t,100000)==100000);
        t.vrr.vmax=4938;  // ceil(4938*3000/355.5 MHz) = 41671 us
        CHECK(t.longestFrameLines()==4938 && retirementBudgetUs(t,100000)==125013);
        t.vrr.vmax=0x100000;CHECK(retirementBudgetUs(t,100000)==maxRetirementUs);
        t.vrr.enabled=false;CHECK(t.longestFrameLines()==1975 && retirementBudgetUs(t,100000)==100000);
        t.mode.vTotal=12000;CHECK(retirementBudgetUs(t,100000)==303798); // 3 x 101266 us, timing based
        InheritedTiming empty;CHECK(retirementBudgetUs(empty,100000)==100000 && retirementBudgetUs(empty,600000)==maxRetirementUs);
    });
    test("surface_inherited.display_probe_freezes_trace_at_policy_refusal",[]{
        InitialRamFixture f;f.closeUnused();
        f.registers.data[0x45250]=1; // a DMC handler in use: the C10 owner refuses (Unqualified)
        DisplayProbeFindings found{};
        CHECK(runDisplayProbe(f.core,f.geometry,false,found)!=Status::Ok);
        CHECK(found.plane==Status::Ok && found.policy!=Status::Ok);
        DisplayIo::TraceEntry out[DisplayIo::traceSize]{};
        const auto count=f.core.io().trace(out,DisplayIo::traceSize);
        CHECK(found.policy==Status::Unqualified && count && out[count-1].offset==0x45250); // the refusing read, not cleanup
    });
    test("surface_inherited.activation_records_its_retirement_budget",[]{
        InitialRamFixture f;CHECK(f.session->budgetUs()==0);
        IS(f.session->prepare(f.source),Ok);PlaneRetirement out{};IS(f.activate(out),Ok);
        // The fixture's 80x10 timing has microsecond frames: the 1000 us floor.
        CHECK(f.session->budgetUs()==1000);
    });
    test("surface_inherited.display_probe_samples_the_frame_counter",[]{
        for(bool frames:{true,false}) {
            InitialRamFixture f;f.closeUnused();f.frames=frames;DisplayProbeFindings found{};
            // A stalled counter refuses (flipPolicyTable frame-counter), after the preview.
            CHECK(runDisplayProbe(f.core,f.geometry,false,found)==(frames?Status::Ok:Status::Timeout));
            CHECK(found.frames==(frames?Status::Ok:Status::Timeout) && found.policy==Status::Ok && !found.retained);
            CHECK(frames?found.frameEnd-found.frameStart==frameWindowUs/100:found.frameEnd==found.frameStart);
            CHECK(found.retirementBudgetUs==retirementFloorUs && found.timing.mode.width==61);
        }
    });
    test("surface_inherited.probe_policy_and_flip_preserve_inherited_state",[]{
        for(uint32_t vmax:{1975U,4938U}) {
            ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data,vmax);
            IS(f.core.open(),Ok);InheritedProbe found{};
            IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
            CHECK(found.pipe==0 && found.surface==0xfea00000 && found.routes[0].vrrControl==0xa4000036 &&
                  found.routes[0].ddiControl2==0x8 && found.routes[0].pipeScaler==0x80000200 &&
                  found.plane.scaler==0x80000200 && found.plane.pipeSource==0x03ff02ff);
            InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false);
            IS(policy.open(),Ok);
            const auto &t=policy.resources().timings[0];
            CHECK(t.scaled && t.planeWidth()==1024 && t.vrr.enabled && t.vrr.vmax==vmax && t.vrr.guardband==0x36);
            const auto budget=retirementBudgetUs(t,100000);CHECK(budget==(vmax==4938?125013U:100000U));
            InheritedScanout owner(f.core,policy,0);
            IS(owner.open(surfaceScanout(),0xfea00000,budget),Ok);
            InheritedPlane plane(f.core.registers(),f.core.delay(),owner,0);
            IS(plane.capture(surfaceScanout(),0xfea00000),Ok);
            PlaneRetirement out{};IS(plane.relocate(0x1000000,3145728,budget,out),Ok);
            CHECK(out.previousSurface==0xfea00000 && out.currentSurface==0x1000000);
            for(uint32_t address:{0x60404U,0x60420U,0x60424U,0x60434U,0x60438U,0x68180U,0x68170U,0x68174U,
                                  0x68280U,0x6001cU,0x70180U,0x70190U})CHECK(!f.registers.trace.writes(address));
            CHECK(f.registers.trace.values(0x7019c)==std::vector<uint32_t>({0x1000000}));
            IS(plane.relocate(0x2000000,3145728,budget,out),NotReady); // retired; one switch only
        }
    });
}
static void surfaceWatermarkTests() {
    // The flip-only path inherits the firmware's watermarks; Linux's 1024-wide
    // formula (2 WM0 lines) still refuses every other path.
    test("surface_watermarks.formula_refuses_firmware_wm0_lines",[]{
        ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
        surfaceObservedWatermarks(f.registers.data);IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false);
        IS(policy.open(),Unqualified);CHECK(!f.registers.requests);
        const auto &c=policy.checks();
        const auto *wm0=findCheck(c,"wm-level",PolicyCheckKind::Failed,0);
        CHECK(wm0 && wm0->values[1]==25 && wm0->values[2]==1 && wm0->values[5]>=2 && wm0->status==Status::Unqualified);
        CHECK(c.first==Status::Unqualified && c.failed>=1 && !findCheck(c,"wm-preserved",PolicyCheckKind::Inherited));
        IS(policy.close(),Ok);IS(f.core.close(),Ok);
    });
    test("surface_watermarks.preserved_flip_inherits_and_records_firmware_values",[]{
        ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
        surfaceObservedWatermarks(f.registers.data);IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false,InheritedWatermarkUse::PreservedFlip);
        IS(policy.open(),Ok);
        const auto &c=policy.checks();CHECK(!c.failed && c.first==Status::Ok);
        const auto *kept=findCheck(c,"wm-preserved",PolicyCheckKind::Inherited);
        CHECK(kept && kept->values[0]==0x80004019 && kept->values[1]==0x8000c049 && kept->values[2]==0x4007 &&
              kept->values[3]==0x4007 && kept->values[5]==0x8480);
        const auto *levels=findCheck(c,"wm-preserved-levels",PolicyCheckKind::Inherited);
        CHECK(levels && levels->count==5 && levels->values[0]==0x4019 && levels->values[4]==0x4019);
        // The formula shortfall is recorded as inherited, not refused.
        const auto *wm0=findCheck(c,"wm-level",PolicyCheckKind::Inherited,0);
        CHECK(wm0 && wm0->values[1]==25 && wm0->values[2]==1 && wm0->values[5]>=2);
        const auto &wm=policy.resources().watermarks[0];
        CHECK(wm.levels[0].blocks==25 && wm.levels[0].lines==1 && wm.enabledLevels==1 && wm.sagvQualified &&
              wm.sagv.blocks==73 && wm.sagv.lines==3 && policy.resources().use==InheritedWatermarkUse::PreservedFlip);
        IS(policy.ready(),Ok); // verify re-reads them the same way
        // The flip writes PLANE_SURF only; no watermark, DDB or IPC register.
        InheritedScanout owner(f.core,policy,0);const auto budget=retirementBudgetUs(policy.resources().timings[0],100000);
        IS(owner.open(surfaceScanout(),0xfea00000,budget),Ok);
        InheritedPlane plane(f.core.registers(),f.core.delay(),owner,0);
        IS(plane.capture(surfaceScanout(),0xfea00000),Ok);
        PlaneRetirement out{};IS(plane.relocate(0x1000000,3145728,budget,out),Ok);
        for(uint32_t address=0x70240;address<=0x7027c;address+=4)CHECK(!f.registers.trace.writes(address));
        CHECK(!f.registers.trace.writes(0x45004));
        CHECK(f.registers.trace.values(0x7019c)==std::vector<uint32_t>({0x1000000}));
        // A changed watermark is still a lost ownership.
        f.registers.data[0x70258]=0x8000c048;CHECK(policy.ready()!=Status::Ok);
    });
    test("surface_watermarks.reader_judges_by_use",[]{
        ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
        surfaceObservedWatermarks(f.registers.data);IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false,InheritedWatermarkUse::PreservedFlip);
        IS(policy.open(),Ok);const auto r=policy.resources();
        auto &core=f.core;InheritedWatermarks formula{},preserved{};formula.ddbEnd=777;
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,formula),Unqualified);
        CHECK(formula.ddbEnd==777); // transactional without a collector
        PolicyChecks c{};
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,preserved,
                                   InheritedWatermarkUse::PreservedFlip,&c),Ok);
        CHECK(!c.failed && preserved.levels[0].lines==1);
        // With a collector, Formula evaluates every check and returns Ok.
        PolicyChecks all{};InheritedWatermarks evaluated{};
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,evaluated,
                                   InheritedWatermarkUse::Formula,&all),Ok);
        CHECK(all.failed>=1 && all.first==Status::Unqualified && findCheck(all,"wm-level",PolicyCheckKind::Failed,0));
        // Watermark encoding refuses on Formula and is observed on the flip-only path.
        f.registers.data[0x70240]=0x80000019; // WM0 with zero lines
        PolicyChecks bad{},kept{};InheritedWatermarks unused{};
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,unused),Unqualified);
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,unused,
                                   InheritedWatermarkUse::Formula,&bad),Ok);
        CHECK(bad.failed>=1 && findCheck(bad,"wm-encoding",PolicyCheckKind::Failed,0x70240));
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,unused,
                                   InheritedWatermarkUse::PreservedFlip),Ok);
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,unused,
                                   InheritedWatermarkUse::PreservedFlip,&kept),Ok);
        CHECK(!kept.failed && findCheck(kept,"wm-encoding",PolicyCheckKind::Inherited,0x70240));
        // Plane geometry still refuses on both.
        f.registers.data[0x70240]=0x80004019;f.registers.data[0x70190]=0x2ff03fe;
        IS(readInheritedWatermarks(core.registers(),core.power(),0,r.timings[0],r.clocks,r.latencies,unused,
                                   InheritedWatermarkUse::PreservedFlip),Ownership);
        f.registers.data[0x70190]=0x2ff03ff;
        f.registers.data[0x70240]=0x80004019;IS(policy.close(),Ok);IS(f.core.close(),Ok);
    });
    test("surface_watermarks.preview_reports_every_refusal_in_one_pass",[]{
        // Formula path with the Surface WMs plus a too-slow CDCLK: both the
        // watermark and the clock refusal come back from one preview.
        ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
        surfaceObservedWatermarks(f.registers.data);IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false);
        f.registers.data[0x70244]=0x80008021; // WM1 enabled but, model, insufficient for its latency
        IS(policy.preview(),Unqualified);
        const auto &c=policy.checks();
        CHECK(findCheck(c,"wm-level",PolicyCheckKind::Failed,0) && findCheck(c,"wm-level",PolicyCheckKind::Failed,1));
        CHECK(c.failed>=2 && c.first==Status::Unqualified);
        char text[1024];CHECK(formatPolicyChecks(c,PolicyCheckKind::Failed,text,sizeof(text))==c.failed);
        CHECK(std::strstr(text,"wm-level[0] Unqualified: level=0 blocks=25 lines=1"));
        IS(policy.close(),Ok);IS(f.core.close(),Ok);
    });
    test("surface_watermarks.format_checks",[]{
        PolicyChecks c{};char text[256];
        CHECK(formatPolicyChecks(c,PolicyCheckKind::Failed,text,sizeof(text))==0 && !text[0]);
        softRefusal(&c,Status::Unqualified,"wm-level","level,blocks,lines",0,3,0,25,1);
        inheritedValue(&c,"wm-preserved","%wm0,%ddb,blocks",0,3,0x80004019,0x4007,25);
        hardRefusal(&c,Status::Ownership,"ddb-allocation","",1);
        CHECK(c.failed==2 && c.first==Status::Unqualified && c.count==3);
        CHECK(formatPolicyChecks(c,PolicyCheckKind::Failed,text,sizeof(text))==2);
        CHECK(!std::strcmp(text,"wm-level[0] Unqualified: level=0 blocks=25 lines=1; ddb-allocation[1] Ownership"));
        CHECK(formatPolicyChecks(c,PolicyCheckKind::Inherited,text,sizeof(text))==1);
        CHECK(!std::strcmp(text,"wm-preserved[0]: wm0=0x80004019 ddb=0x4007 blocks=25"));
        char small[40];CHECK(formatPolicyChecks(c,PolicyCheckKind::Failed,small,sizeof(small))==0 && !small[0]);
        char tiny[1]={'x'};CHECK(formatPolicyChecks(c,PolicyCheckKind::Failed,tiny,1)==0 && !tiny[0]);
        PolicyChecks full{};
        for(unsigned i=0;i<PolicyChecks::capacity+3;++i)softRefusal(&full,Status::Unqualified,"x","",0);
        CHECK(full.count==PolicyChecks::capacity && full.dropped==3 && full.failed==PolicyChecks::capacity+3);
        char big[1024];CHECK(formatPolicyChecks(full,PolicyCheckKind::Failed,big,sizeof(big))==PolicyChecks::capacity);
        CHECK(std::strstr(big,"; dropped=3"));
        // Without a collector a soft refusal stops.
        CHECK(softRefusal(nullptr,Status::Unqualified,"x","",0));
    });
    test("surface_watermarks.display_probe_publishes_checks",[]{
        InitialRamFixture f;f.closeUnused();DisplayProbeFindings found{};
        IS(runDisplayProbe(f.core,f.geometry,false,found),Ok);
        CHECK(!found.checks.failed && findCheck(found.checks,"wm-preserved",PolicyCheckKind::Inherited));
        CHECK(found.timing.mode.width==61);
    });
}
// Surface watermark fixture.
// the firmware link is HBR (270000 kHz) x4 for the 355.5 MHz mode: 8.640 vs
// 8.532 Gbit/s, 1.27% headroom against the chooser's 3%. Link M/N 79/60 keeps
// the fixture's pixel clock (the Surface read 355501 kHz).
static void surfaceHbrLink(NativeModel &r) {
    activeClockFixture(r,3,false,4,false);
    r.data[0x60044]=60;r.data[0x60034]=80;
}
static void surfaceFlipPolicyTests() {
    test("surface_flip_policy.table_splits_refuse_and_observe",[]{
        unsigned count=0;const auto *rows=flipPolicyTable(count);
        CHECK(rows && count>=40);
        for(unsigned i=0;i<count;++i) {
            CHECK(rows[i].name && rows[i].reason && *rows[i].reason);
            for(unsigned k=i+1;k<count;++k)CHECK(!samePolicyName(rows[i].name,rows[k].name));
        }
        // Qualifications of what a programming path would write: observed.
        for(const char *n:{"link-rate","link-decode","cdclk-voltage","cdclk","bandwidth","pmdemand-encode",
                           "dbuf-topology","joined-mbus","ddb-allocation","ddb-other-plane","ddb-encoding",
                           "wm-encoding","wm-ddb-margin","wm0-disabled","wm-level","wm-level-order",
                           "wm-level-monotonic","wm-sagv","wm-transition","prefill","link-inherited",
                           "wm-preserved","wm-preserved-levels"})
            CHECK(flipRule(n)==FlipRule::Observe);
        // What the flip depends on or could disturb, and a pipe that is not running: refused.
        for(const char *n:{"wm-plane","wm-other-plane","wm-plane-size","ddb-disabled","ddb-interval",
                           "dbuf-slice-power","pipe-power","active-pipes","timing","wm-capture-changed",
                           "globals-changed","c10-link-timing","c10-open","global-ddb","pmdemand-read","capture",
                           "plane-match","inherited-features","power-well","inherited-pte","pat","dma",
                           "ggtt-window","frame-counter"})
            CHECK(flipRule(n)==FlipRule::Refuse);
        unsigned outside=0;for(unsigned i=0;i<count;++i)if(rows[i].outside){++outside;CHECK(rows[i].rule==FlipRule::Refuse);}
        CHECK(outside==8);
        CHECK(flipRule("not-a-check")==FlipRule::Refuse && flipRule(nullptr)==FlipRule::Refuse);
        const PolicyJudge formula{nullptr,InheritedWatermarkUse::Formula,0},flip{nullptr,InheritedWatermarkUse::PreservedFlip,0};
        CHECK(!formula.observes("link-rate") && flip.observes("link-rate") && !flip.observes("wm-plane"));
        CHECK(formula.soft(Status::Unqualified,"link-rate","") && !flip.soft(Status::Unqualified,"link-rate",""));
        CHECK(flip.soft(Status::Unqualified,"wm-plane","") && flip.hard(Status::Ownership,"pipe-power","")==Status::Ownership);
        CHECK(flip.hard(Status::Ownership,"ddb-allocation","")==Status::Ok &&
              formula.hard(Status::Ownership,"ddb-allocation","")==Status::Ownership);
        PolicyChecks c{};const PolicyJudge collected{&c,InheritedWatermarkUse::PreservedFlip,1};
        CHECK(!collected.soft(Status::Unqualified,"link-rate","rate-khz",1,270000));
        CHECK(c.count==1 && !c.failed && c.entries[0].kind==PolicyCheckKind::Inherited && c.entries[0].pipe==1);
    });
    test("surface_flip_policy.h1_link_headroom_observed_on_flip_refused_on_formula",[]{
        for(bool flip:{false,true}) {
            ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
            surfaceObservedWatermarks(f.registers.data);surfaceHbrLink(f.registers);
            IS(f.core.open(),Ok);InheritedProbe found{};
            IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
            InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false,
                                   flip?InheritedWatermarkUse::PreservedFlip:InheritedWatermarkUse::Formula);
            const auto kind=flip?PolicyCheckKind::Inherited:PolicyCheckKind::Failed;
            if(flip){IS(policy.open(),Ok);}else{IS(policy.preview(),Unqualified);}
            const auto &c=policy.checks();
            const auto *link=findCheck(c,"link-rate",kind,270000);
            CHECK(link && link->values[1]==4 && link->values[2]==355500 && link->status==(flip?Status::Ok:Status::Unqualified));
            if(flip) {
                CHECK(!c.failed && c.first==Status::Ok && policy.state()==InheritedPolicyState::Held);
                const auto *kept=findCheck(c,"link-inherited",PolicyCheckKind::Inherited,270000);
                CHECK(kept && kept->values[1]==4 && kept->values[2]==355500);
                char text[1536];CHECK(formatPolicyChecks(c,PolicyCheckKind::Inherited,text,sizeof(text))>=4);
                CHECK(std::strstr(text,"link-rate[0]: rate-khz=270000 lanes=4 pixel-khz=355500"));
                // No PMDemand request: the policy holds the inherited one.
                CHECK(!f.registers.requests && !f.registers.trace.writes(0x45230) && !f.registers.trace.writes(0x45234));
                const auto &held=policy.held(),&inherited=policy.inherited();
                CHECK(held.pipes==inherited.pipes && held.cdclkMHz==inherited.cdclkMHz && held.ddiMHz==inherited.ddiMHz);
                IS(policy.ready(),Ok);
                InheritedScanout owner(f.core,policy,0);const auto budget=retirementBudgetUs(policy.resources().timings[0],100000);
                IS(owner.open(surfaceScanout(),0xfea00000,budget),Ok);
                InheritedPlane plane(f.core.registers(),f.core.delay(),owner,0);
                IS(plane.capture(surfaceScanout(),0xfea00000),Ok);
                PlaneRetirement out{};IS(plane.relocate(0x1000000,3145728,budget,out),Ok);
                CHECK(f.registers.trace.values(0x7019c)==std::vector<uint32_t>({0x1000000}));
                CHECK(!f.registers.trace.writes(0x45230) && !f.registers.trace.writes(0x45234) && !f.registers.requests);
                continue; // the plane now scans RAM: no teardown, as production
            } else CHECK(c.failed>=2 && findCheck(c,"wm-level",PolicyCheckKind::Failed,0) && !findCheck(c,"link-inherited",PolicyCheckKind::Inherited));
            IS(policy.close(),Ok);IS(f.core.close(),Ok);
            CHECK(!f.registers.requests);
        }
    });
    test("surface_flip_policy.programming_qualifications_observed_pipe_state_refused",[]{
        ScanoutFixture f;surfaceScaledPlane(f.registers.data);surfaceInheritedState(f.registers.data);
        surfaceObservedWatermarks(f.registers.data);surfaceHbrLink(f.registers);
        IS(f.core.open(),Ok);InheritedProbe found{};
        IS(probeInheritedScanout(f.core,surfaceScanout(),found),Ok);
        InheritedPolicy policy(f.core,found.profiles[0],found.profiles[1],false,InheritedWatermarkUse::PreservedFlip);
        IS(policy.open(),Ok);const auto r=policy.resources();
        // A slow CDCLK, no memory points, a mismatched and a second DDB allocation, a duplicate-free bad PLL.
        auto bad=r;bad.clocks.cdclkKHz=100000;bad.memory.count=0;
        bad.ddb.allocations[0][0].relativeEnd=uint16_t(bad.ddb.allocations[0][0].relativeEnd-1);
        bad.ddb.allocations[0][1].enabled=true;bad.links[0].pll.rateKHz=123456;
        {
            bad.use=InheritedWatermarkUse::PreservedFlip;PolicyChecks c{};LunarRamDemand d{};
            IS(qualifyLunarRamResources(bad,false,d,&c),Ok);CHECK(!c.failed);
            for(const char *n:{"cdclk","ddb-allocation","ddb-other-plane","bandwidth","link-decode"})
                CHECK(findCheck(c,n,PolicyCheckKind::Inherited));
            LunarRamDemand quiet{};IS(qualifyLunarRamResources(bad,false,quiet),Ok); // no collector: same verdict
        }
        {
            bad.use=InheritedWatermarkUse::Formula;PolicyChecks c{};LunarRamDemand d{};
            CHECK(qualifyLunarRamResources(bad,false,d)!=Status::Ok);
            qualifyLunarRamResources(bad,false,d,&c);CHECK(c.failed>=1 && !findCheck(c,"cdclk",PolicyCheckKind::Inherited));
        }
        // A pipe that is not running, or an invalid timing, refuses on both.
        for(auto use:{InheritedWatermarkUse::Formula,InheritedWatermarkUse::PreservedFlip}) {
            auto off=r;off.use=use;off.ddb.poweredPipes=0;PolicyChecks c{};LunarRamDemand d{};
            IS(qualifyLunarRamResources(off,false,d,&c),Ownership);CHECK(findCheck(c,"pipe-power",PolicyCheckKind::Failed));
            auto mode=r;mode.use=use;mode.timings[0].mode.pixelClockHz=0;PolicyChecks m{};
            CHECK(qualifyLunarRamResources(mode,false,d,&m)!=Status::Ok && findCheck(m,"timing",PolicyCheckKind::Failed));
            auto empty=r;empty.use=use;empty.ddb.activePipes=0;
            IS(qualifyLunarRamResources(empty,false,d),Unsupported);
        }
        IS(policy.close(),Ok);IS(f.core.close(),Ok);
    });
}
int main(){
    earlyRedirectTests();earlyAdoptionTests();takeoverFallbackTests();arithmeticTests();edidTests();c10ReadoutTests();demandTests();regressionTests();inheritedPlaneTests();ramConsoleTests();ramApertureTests();inheritedPowerTests();fullPowerTests();watermarkTests();lunarClockTests();inheritedFeatureTests();inheritedTimingTests();linearPrefillTests();inheritedWatermarkTests();globalDdbTests();lunarBandwidthTests();flipQueueTests();handoffTests();displayIoTests();coreOwnerTests();inheritedC10OwnerTests();inheritedResourceTests();inheritedPolicyTests();inheritedScanoutTests();inheritedProbeTests();initialRamTests();surfaceInheritedTests();surfaceWatermarkTests();surfaceFlipPolicyTests();budgetTests();
    std::printf("{\"summary\":true,\"passed\":%u,\"failed\":%u}\n",passed,failed);
    return failed?1:0;
}
