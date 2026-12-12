// SPDX-License-Identifier: BSD-3-Clause
#include "PlatformFirmware.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
struct Object {
    enum Type {Other,Integer,Array} type=Other;
    uint64_t value=0;std::vector<Object> children;
    static Object number(uint64_t v){return {Integer,v,{}};}
    static Object array(std::initializer_list<Object> v){return {Array,0,v};}
};
struct Access {
    using Node=const Object *;
    static unsigned count(Node n){return n && n->type==Object::Array?n->children.size():0;}
    static Node at(Node n,unsigned i){return i<count(n)?&n->children[i]:nullptr;}
    static bool integer(Node n,uint64_t &v){if(!n || n->type!=Object::Integer)return false;v=n->value;return true;}
};
static Object table(uint64_t value) {
    return Object::array({Object::number(0),Object::array({Object::number(7),Object::number(value)})});
}
struct Provider {
    Object lock=table(1),splc=table(2500);
    uint8_t data[8]={0,0xb8,0x0b,0,0,0,0,0};size_t size=5;
    bool present=true;unsigned uefiCalls=0,acpiCalls=0;
    bool acpi(const char *name,uint64_t &v){++acpiCalls;return biosWifiScalar<Access>(!std::strcmp(name,"GLAI")?&lock:&splc,v);}
    bool uefi(uint64_t &v){++uefiCalls;return present && biosUefiSplc({data,size},v);}
};
struct Reader {
    uint32_t queryStatus=0x80000005U,readStatus=0,queryLength=5,readLength=5;
    unsigned calls=0,allocations=0,frees=0;bool failAllocation=false;
    uint32_t get(uint32_t &length,uint8_t *bytes) {
        ++calls;
        if(!bytes){check(length==0,"EFI length query starts at zero");length=queryLength;return queryStatus;}
        check(length==queryLength,"EFI data read receives allocated capacity");
        if(length>=5){bytes[0]=0;bytes[1]=0xc4;bytes[2]=9;bytes[3]=bytes[4]=0;}
        length=readLength;return readStatus;
    }
    uint8_t *allocate(uint32_t n){++allocations;return failAllocation?nullptr:static_cast<uint8_t *>(std::malloc(n));}
    void free(uint8_t *bytes,uint32_t n){check(n==queryLength,"free uses allocation size despite returned-size change");++frees;std::free(bytes);}
};
int main() {
    const char kernel[]="Darwin Kernel Version 25.6.0: root:xnu-12377.161.15.700.19~2/RELEASE_X86_64\n";
    check(firmwareAbiTarget(25,6,0,kernel,sizeof(kernel)),"exact audited kernel permits private EFI wrapper");
    check(!firmwareAbiTarget(25,6,1,kernel,sizeof(kernel)) && !firmwareAbiTarget(26,6,0,kernel,sizeof(kernel)),"different kernel versions rejected");
    check(!firmwareAbiTarget(25,6,0,kernel,sizeof(kernel)-2) && !firmwareAbiTarget(25,6,0,nullptr,256),"truncated and null kernel strings rejected");
    check(!firmwareAbiTarget(25,6,0,"root:xnu-12377.161.15.700.19~2/RELEASE_X86_64_extra",256),"suffix extension cannot masquerade as audited build");
    uint64_t value=999;Object root=table(2500);
    check(biosWifiScalar<Access>(&root,value) && value==2500,"ordinary SPLC integer budget accepted, not confused with ACPI type constant");
    root.children.insert(root.children.begin()+1,Object::array({Object::number(18),Object::number(1234)}));
    check(biosWifiScalar<Access>(&root,value) && value==2500,"unrelated Bluetooth domain skipped");
    root.children[0]=Object::number(1);check(!biosWifiScalar<Access>(&root,value),"unsupported revision rejected");
    root=table(1);root.children[0]=Object{};check(!biosWifiScalar<Access>(&root,value),"revision must be integer");
    root=table(1);root.children[1].children[1]=Object{};check(!biosWifiScalar<Access>(&root,value),"value must be integer");
    root=table(1);root.children[1].children[0]=Object{};check(!biosWifiScalar<Access>(&root,value),"domain must be integer");
    root=table(1);root.children[1].children.push_back(Object::number(0));check(!biosWifiScalar<Access>(&root,value),"domain package has exact size two");
    root=table(1);root.children.resize(1);check(!biosWifiScalar<Access>(&root,value),"top-level package needs domain");
    check(!biosWifiScalar<Access>(nullptr,value),"missing ACPI package rejected");
    const uint8_t literal[]={0,0x78,0x56,0x34,0x12,0xff};
    check(biosUefiSplc({literal,sizeof(literal)},value) && value==0x12345678,"packed UEFI integer decoded little-endian at unaligned offset one");
    check(!biosUefiSplc({literal,4},value) && !biosUefiSplc({nullptr,5},value),"short or null UEFI table rejected");
    uint8_t revision[]={1,1,0,0,0};check(!biosUefiSplc({revision,5},value),"unsupported UEFI revision rejected");
    Reader reader;check(readBiosSplc(reader,value) && value==2500 && reader.calls==2 && reader.frees==1,"two-phase EFI read parses budget and frees storage");
    for(uint32_t size:{0U,4U,65537U,UINT32_MAX}) {
        reader=Reader{};reader.queryLength=size;
        check(!readBiosSplc(reader,value) && reader.calls==1 && !reader.allocations,"invalid query size never allocates or reads");
    }
    reader=Reader{};reader.queryStatus=0;check(!readBiosSplc(reader,value) && !reader.allocations,"query must return EFI_BUFFER_TOO_SMALL");
    reader=Reader{};reader.failAllocation=true;check(!readBiosSplc(reader,value) && reader.calls==1 && !reader.frees,"allocation failure never reads or frees null");
    reader=Reader{};reader.readLength=6;check(!readBiosSplc(reader,value) && reader.frees==1,"growth between query/read rejected even on success status");
    reader=Reader{};reader.readLength=4;check(!readBiosSplc(reader,value) && reader.frees==1,"shrunken short table rejected and storage freed");
    reader=Reader{};reader.readStatus=0x8000000eU;check(!readBiosSplc(reader,value) && reader.frees==1,"variable deletion/read error cannot supply budget");
    reader=Reader{};reader.queryLength=65536;check(readBiosSplc(reader,value) && reader.frees==1,"bounded large allocation permits shorter valid returned table");
    Provider provider;BiosPower power;power.load(provider);
    check(power.lockValid && power.lockStatus==1 && power.maximumMw==3000 && power.source==BiosPower::Source::Uefi && provider.acpiCalls==1,"locked GUID gives UEFI first priority without reading SPLC");
    provider.lock=table(2);power.load(provider);check(power.maximumMw==3000 && power.lockStatus==2,"both documented locked states permit UEFI");
    provider.lock=table(0);provider.uefiCalls=0;power.load(provider);
    check(!provider.uefiCalls && power.maximumMw==2500 && power.source==BiosPower::Source::Acpi,"unlocked GUID never reads UEFI");
    provider.lock=table(3);power.load(provider);check(!power.lockValid && !provider.uefiCalls && power.maximumMw==2500,"unknown lock state cannot authorize UEFI");
    provider.lock=Object{};power.load(provider);check(!power.lockValid && !provider.uefiCalls && power.maximumMw==2500,"missing lock method falls back to ACPI");
    provider.lock=table(1);provider.present=false;power.load(provider);check(power.maximumMw==2500 && power.source==BiosPower::Source::Acpi,"missing UEFI falls back to ACPI");
    provider.present=true;provider.data[0]=1;power.load(provider);check(power.maximumMw==2500 && power.source==BiosPower::Source::Acpi,"malformed UEFI falls back to ACPI");
    provider.data[0]=0;provider.data[1]=1;provider.data[2]=0;power.load(provider);
    check(power.maximumMw==3450 && power.rawMw==1 && power.source==BiosPower::Source::Uefi,"well-formed out-of-range UEFI uses RF default, not ACPI budget");
    provider.present=false;
    for(const uint64_t invalid:{0ULL,149ULL,3451ULL,65535ULL,0xffffffffULL,0x100000096ULL,UINT64_MAX}) {
        provider.splc=table(invalid);power.load(provider);
        check(power.maximumMw==3450 && power.rawMw==invalid,"invalid ACPI budget cannot overflow or escape RF bounds");
    }
    for(const uint64_t valid:{150ULL,151ULL,2500ULL,3449ULL,3450ULL}) {
        provider.splc=table(valid);power.load(provider);check(power.maximumMw==valid,"inclusive BIOS power range accepted");
    }
    provider.splc=Object{};power.load(provider);
    check(!power.tableValid && power.source==BiosPower::Source::Default && power.maximumMw==3450,"missing tables reset prior state to FM default");
    uint8_t command[12]={};const uint8_t expected[]={1,0,0,0,0x7a,0x0d,0,0,0,0,0,0};
    check(power.command(0,command) && !std::memcmp(command,expected,12),"literal cTDP START state zero is 3450mW with zero window");
    const uint32_t expectedBudgets[20]={3450,3276,3102,2928,2755,2581,2407,2234,2060,1886,1713,1539,1365,1192,1018,844,671,497,323,150};
    for(unsigned state=0;state<20;++state)check(power.command(state,command) && u32(command+4)==expectedBudgets[state],"all Linux linear cooling states use integer truncation");
    check(!power.command(20,command) && !power.command(UINT32_MAX,command),"invalid cooling states never underflow budget");
    power.maximumMw=150;check(power.command(0,command) && u32(command+4)==150 && power.command(19,command) && u32(command+4)==150,"minimum BIOS budget stays constant across states");
    power.maximumMw=149;check(!power.command(0,command),"invalid stored budget rejected");
    std::printf("PASS BiosPowerTests checks=%u\n",checks);
}
