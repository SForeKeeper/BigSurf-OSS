// SPDX-License-Identifier: BSD-3-Clause
// Exercise selection, fallback and serialization with ACPI object and EFI byte doubles.
#include "BiosAntenna.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
// The firmware double exposes only the Linux Wi-Fi GUID and SGOM variable.
// EfiTables performs the same service lookup, size query and read as attach.
using EFI_CHAR16 = int16_t;
using EFI_STATUS = uint32_t;
struct EFI_GUID { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct IOService {
    std::vector<uint8_t> sgom;
    unsigned queries = 0, reads = 0;
    static IOService *serviceMatching(const char *name);
    static IOService *copyMatchingService(IOService *matching) { return matching; }
    void release() {}
};
static IOService runtime;
IOService *IOService::serviceMatching(const char *name) {
    return std::strcmp(name, "AppleEFIRuntime") == 0 ? &runtime : nullptr;
}
static EFI_STATUS bigsurfEfiGetVariable(const IOService *service, const EFI_CHAR16 *name,
                                        const EFI_GUID *guid, uint32_t *, uint32_t *length, void *bytes) {
    constexpr char16_t expected[] = u"UefiCnvWlanSarGeoOffsetMapping";
    constexpr EFI_GUID wifi = {0x92daaf2f,0xc02b,0x455b,{0xb2,0xec,0xf5,0xa3,0x59,0x4f,0x4a,0xea}};
    if (bytes) ++runtime.reads;
    else ++runtime.queries;
    if (service != &runtime || std::memcmp(guid, &wifi, sizeof(wifi)) || runtime.sgom.empty())
        return 0x8000000eU;
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
        if (name[i] != expected[i]) return 0x8000000eU;
    const uint32_t capacity = *length;
    *length = static_cast<uint32_t>(runtime.sgom.size());
    if (!bytes || capacity < *length) return 0x80000005U;
    std::memcpy(bytes, runtime.sgom.data(), *length);
    return 0;
}
static void *IOMalloc(size_t length) { return std::malloc(length); }
static void IOFree(void *bytes, size_t) { std::free(bytes); }
#include "PlatformEfi.hpp"

struct Object {
    enum Type {Other,Integer,Array} type=Other;uint64_t value=0;std::vector<Object> children;
    static Object number(uint64_t n){return {Integer,n,{}};}
    static Object array(std::initializer_list<Object> children){return {Array,0,children};}
};
struct Access {
    using Node=const Object *;
    static unsigned count(Node n){return n && n->type==Object::Array?n->children.size():0;}
    static Node at(Node n,unsigned i){return i<count(n)?&n->children[i]:nullptr;}
    static bool integer(Node n,uint64_t &v){if(!n || n->type!=Object::Integer)return false;v=n->value;return true;}
};
static Object acpi(SarTable kind,unsigned revision,unsigned profiles=3) {
    Object package=Object::array({Object::number(7)});
    if(kind==SarTable::Wgds) {
        if(revision>=3)package.children.push_back(Object::number(profiles));
        unsigned bands=revision<2?2:revision==4?4:3;
        for(unsigned i=0;i<(revision<3?3:8)*bands*3;++i)package.children.push_back(Object::number(20+i));
    } else {
        package.children.push_back(Object::number(0xab)); // enabled + reduced flags 0x55
        if(kind==SarTable::Ewrd)package.children.push_back(Object::number(profiles));
        const unsigned bands=revision==0?5:revision==3?12:11,chains=revision<2?2:4;
        for(unsigned i=0;i<bands*chains*(kind==SarTable::Wrds?1:3);++i)package.children.push_back(Object::number(1+i));
    }
    return Object::array({Object::number(revision),Object::array({Object::number(18),Object::number(0)}),package});
}
static std::vector<uint8_t> uefi(SarTable kind,unsigned revision,unsigned profiles=3) {
    unsigned bands=kind==SarTable::Wgds?(revision==3?3:4):(revision==2?11:12);
    unsigned header=kind==SarTable::Wgds?2:kind==SarTable::Wrds?5:9;
    unsigned values=kind==SarTable::Wgds?8*bands*3:4*bands*(kind==SarTable::Wrds?1:3);
    std::vector<uint8_t> bytes(header+values,0);bytes[0]=revision;
    if(kind==SarTable::Wgds)bytes[1]=profiles;
    else {put32(bytes.data()+1,1);if(kind==SarTable::Ewrd)put32(bytes.data()+5,profiles);}
    for(unsigned i=0;i<values;++i)bytes[header+i]=1+i;
    return bytes;
}
static bool decode(BiosSar &sar,SarTable kind,const std::vector<uint8_t> &bytes){return sar.uefi(kind,{bytes.data(),bytes.size()});}
static bool same(const BiosSar &a,const BiosSar &b) {
    if(a.wrdsSource!=b.wrdsSource || a.ewrdSource!=b.ewrdSource || a.reducedFlags!=b.reducedFlags ||
       a.wrdsRevision!=b.wrdsRevision || a.ewrdRevision!=b.ewrdRevision || a.extendedCount!=b.extendedCount ||
       a.geographic.source!=b.geographic.source || a.geographic.revision!=b.geographic.revision || a.geographic.count!=b.geographic.count)return false;
    for(unsigned p=0;p<4;++p){if(a.profiles[p].enabled!=b.profiles[p].enabled)return false;for(unsigned c=0;c<4;++c)for(unsigned bnd=0;bnd<12;++bnd)if(a.profiles[p].chains[c][bnd]!=b.profiles[p].chains[c][bnd])return false;}
    for(unsigned p=0;p<8;++p)for(unsigned bnd=0;bnd<4;++bnd) {
        const auto &x=a.geographic.bands[p][bnd],&y=b.geographic.bands[p][bnd];
        if(x.maximum!=y.maximum || x.chainA!=y.chainA || x.chainB!=y.chainB)return false;
    }
    return true;
}
struct Provider : EfiTables {
    Object tables[3];std::vector<uint8_t> variables[3];std::vector<unsigned> calls;
    bool acpi(SarTable kind,BiosSar &sar){unsigned k=static_cast<unsigned>(kind);calls.push_back(k);return sar.acpi<Access>(kind,&tables[k]);}
    bool uefi(SarTable kind,BiosSar &sar){unsigned k=static_cast<unsigned>(kind);calls.push_back(k+3);return decode(sar,kind,variables[k]);}
};
// Load through the same WGDS selection as attach. The map contains valid,
// out-of-range and zero profile indices, including in its final country pair.
static void sgomTables() {
    Provider provider;
    provider.tables[2] = acpi(SarTable::Wgds, 3, 3);
    runtime.sgom.assign(339, 0x31);
    runtime.sgom[0] = 1;
    runtime.sgom[1] = 0x4f;
    runtime.sgom[2] = 0x42;
    runtime.sgom.back() = 0x3f;
    BiosSar sar;
    sar.load(provider, 0);
    check(runtime.queries == 1 && runtime.reads == 1 && sar.sgomEnabled, "ACPI WGDS permits the native UEFI SGOM read with GLAI unlocked");
    std::vector<uint8_t> expected(340, 0x31);
    expected[0] = 0;
    expected[1] = 2;
    expected[337] = 0x30;
    expected[338] = expected[339] = 0;
    check(!std::memcmp(sar.sgomCommand, expected.data(), expected.size()), "both nibbles use the WGDS profile count and both reserved bytes stay zero");
    runtime.sgom.push_back(0xff);
    sar.load(provider, 0);
    check(sar.sgomEnabled && !std::memcmp(sar.sgomCommand, expected.data(), expected.size()), "trailing EFI extensions are outside the wire table");
    runtime.sgom[0] = 2;
    sar.load(provider, 0);
    check(!sar.sgomEnabled, "unsupported revision disables a previously loaded SGOM");
    runtime.sgom[0] = 1;
    runtime.sgom.resize(338);
    sar.load(provider, 0);
    check(!sar.sgomEnabled, "truncated SGOM is disabled");
    runtime.sgom.clear();
    sar.load(provider, 0);
    check(!sar.sgomEnabled, "missing SGOM is optional");
    provider.tables[2] = Object{};
    const auto reads = runtime.queries;
    sar.load(provider, 1);
    check(!sar.sgomEnabled && runtime.queries == reads, "missing WGDS skips the EFI SGOM read");
}
struct AntennaProvider {
    Object root;
    std::vector<uint8_t> variable;
    unsigned acpiReads = 0, efiReads = 0;
    template<class Table> bool acpi(Table &table) {
        ++acpiReads;
        return table.template acpi<Access>(&root);
    }
    template<class Table> bool uefi(Table &table) {
        ++efiReads;
        return table.uefi({variable.data(), variable.size()});
    }
};

static Object antennaPackage(unsigned revision, std::vector<Object> fields) {
    return Object::array({Object::number(revision), {Object::Array, 0, fields}});
}

// A missing or malformed BIOS source must never donate gains to the next source.
static void ppagTables() {
    for (unsigned rev = 0; rev <= 5; ++rev) {
        const unsigned bands = rev == 5 ? 12 : rev == 0 ? 5 : 11;
        const uint32_t modes = 0x8000ffff, expected = rev < 3 ? 3 : rev == 3 ? 0x7ff : modes;
        std::vector<Object> fields = {Object::number(7), Object::number(modes)};
        std::vector<uint8_t> efi(5 + 2 * bands);
        efi[0] = rev;
        put32(efi.data() + 1, modes);
        for (unsigned i = 0; i < 2 * bands; ++i) {
            fields.push_back(Object::number(uint64_t(-20) + i));
            efi[5+i] = static_cast<uint8_t>(-20 + i);
        }
        AntennaProvider provider{antennaPackage(rev, fields), efi};
        for (uint8_t lock : {0, 1, 2}) {
            BiosPpag ppag;
            loadAntennaTable(provider, lock, ppag);
            const auto source = lock && rev ? BiosSource::Uefi : BiosSource::Acpi;
            check(ppag.source==source && ppag.revision==rev && ppag.flags==expected,
                  "GLAI selects the enabled PPAG source and its revision-specific modes");
            std::vector<uint8_t> wire;
            auto send = [&](CommandId id, Bytes bytes) {
                check(id.group==4 && id.opcode==7, "PPAG goes to PHY ops");
                wire.assign(bytes.data, bytes.data + bytes.size);
                return Error::Firmware;
            };
            check(ppag.configure(true, 5, 5, send)==Error::Firmware && wire.size()==32,
                  "PPAG refusal ends runtime setup");
            check(wire[0]==static_cast<unsigned>(source) && wire[1]==rev &&
                  u16(wire.data()+2)==0 && u32(wire.data()+4)==expected, "PPAG v8 BIOS header");
            for (unsigned c=0; c<2; ++c) for (unsigned b=0; b<12; ++b)
                check(wire[8+12*c+b]==(b<bands?efi[5+c*bands+b]:0), "chain-major signed gain and band padding");
            wire.clear();
            ppag.configure(false, 5, 5, send);
            check(wire.empty(), "unknown platform never submits PPAG");
            if (rev) {
                ppag.configure(true, source==BiosSource::Acpi?rev-1:5, source==BiosSource::Uefi?rev-1:5, send);
                check(wire.empty(), "firmware ceiling applies to the selected BIOS source");
            }
        }
        check(provider.efiReads==2 && provider.acpiReads==(rev?1U:3U), "per-table fallback read count");
        if (rev==4) {
            provider.variable.resize(29);
            BiosPpag ppag;
            loadAntennaTable(provider, 1, ppag);
            check(ppag.source==BiosSource::Acpi, "v5-sized EFI table with v4 revision falls back to ACPI");
            provider.root.children.back().children.back() = {};
            loadAntennaTable(provider, 1, ppag);
            check(ppag.source==BiosSource::None && !ppag.flags && !ppag.gains[0][0],
                  "malformed final ACPI gain leaves firmware default");
        }
    }
}

// WTAS with a cleared enable bit is a valid BIOS result. An uncleared list
// on the next read could otherwise disable TAS in countries the BIOS removed.
static void tasTables() {
    for (unsigned rev=0; rev<=2; ++rev) {
        std::vector<Object> fields(19, Object{});
        fields[0]=Object::number(7); fields[1]=Object::number(0x18001);
        fields[2]=Object::number(1); fields[3]=Object::number(0x4a50);
        AntennaProvider provider{antennaPackage(rev, fields), std::vector<uint8_t>(39)};
        provider.variable[0]=rev;
        put32(provider.variable.data()+1, 0x18000);
        provider.variable[5]=1;
        put16(provider.variable.data()+6, 0x5553);
        for (uint8_t lock : {0, 2}) {
            BiosTas tas;
            loadAntennaTable(provider, lock, tas);
            bool efi = rev && lock;
            check(tas.source==(efi?BiosSource::Uefi:BiosSource::Acpi) && tas.revision==rev &&
                  tas.selection==(efi?0x18000U:0x18001U), "WTAS source, revision and raw selection");
            for (bool approved : {true,false}) {
                std::vector<uint8_t> wire;
                tas.configure(approved, [&](CommandId id, Bytes bytes) {
                    check(id.group==12 && id.opcode==3, "TAS goes to the regulatory group");
                    wire.assign(bytes.data, bytes.data+bytes.size);
                });
                unsigned count = approved?1:efi?2:3;
                check(wire.size()==44 && u16(wire.data())==count &&
                      u16(wire.data()+2)==(efi?0x5553:0x4a50), "WTAS MCCs keep BIOS order");
                if (!approved) check(u16(wire.data()+2*count)==0x4341 &&
                                     u16(wire.data()+2*(count-1))==0x5553, "US and CA appended uniquely");
                for (unsigned i=2+2*count; i<36; ++i) check(!wire[i], "unused MCCs and padding are zero");
                check(wire[36]==static_cast<unsigned>(tas.source) && wire[37]==rev &&
                      u16(wire.data()+38)==0 && u32(wire.data()+40)==tas.selection, "WTAS v5 BIOS header");
            }
        }
        BiosTas tas;
        provider.variable[5]=17;
        loadAntennaTable(provider, 2, tas);
        check(tas.source==BiosSource::Acpi,"impossible EFI list length falls back to ACPI");
        provider.root.children.back().children[3]={};
        loadAntennaTable(provider, 2, tas);
        check(tas.source==BiosSource::None && !tas.count,"bad listed ACPI element discards whole WTAS");
        provider.variable[0]=2;
        provider.variable[5]=16;
        put16(provider.variable.data()+6,0x4a50);
        loadAntennaTable(provider, 2, tas);
        unsigned calls=0;
        tas.configure(false,[&](CommandId,Bytes){++calls;});
        check(!calls,"full unapproved list with no room for mandatory countries skips TAS");
    }
}

int main() {
    sgomTables();
    ppagTables();
    tasTables();
    BiosSar sar;
    for(unsigned revision=0;revision<=3;++revision) {
        auto root=acpi(SarTable::Wrds,revision);
        check(sar.acpi<Access>(SarTable::Wrds,&root),"all ACPI WRDS revisions accepted");
        const unsigned bands=revision==0?5:revision==3?12:11,chains=revision<2?2:4;
        check(sar.wrdsSource==BiosSource::Acpi && sar.wrdsRevision==revision && sar.reducedFlags==0x55 && sar.profiles[0].enabled,"ACPI WRDS metadata and flag shift");
        for(unsigned c=0;c<4;++c)for(unsigned b=0;b<12;++b)
            check(sar.profiles[0].chains[c][b]==(c<chains && b<bands?1+c*bands+b:0),"WRDS exact chain/subband mapping with omitted bands reset");
        auto ext=acpi(SarTable::Ewrd,revision,2);check(sar.acpi<Access>(SarTable::Ewrd,&ext),"all ACPI EWRD revisions accepted");
        for(unsigned p=0;p<3;++p)for(unsigned c=0;c<4;++c)for(unsigned b=0;b<12;++b) {
            unsigned expected=0;
            if(p<2 && c<chains && b<bands)expected=c<2?1+p*2*bands+c*bands+b:1+4*bands+p*2*bands+(c-2)*bands+b;
            check(sar.profiles[p+1].chains[c][b]==expected,"ACPI EWRD groups non-CDB then CDB chains using valid profile count");
        }
        check(sar.profiles[1].enabled && sar.profiles[2].enabled && !sar.profiles[3].enabled && sar.extendedCount==2,"unused extended profile cleared");
    }
    for(unsigned revision=2;revision<=3;++revision) {
        auto raw=uefi(SarTable::Wrds,revision);check(decode(sar,SarTable::Wrds,raw),"UEFI WRDS exact revision sizes");
        check(sar.wrdsSource==BiosSource::Uefi && sar.reducedFlags==0 && sar.profiles[0].enabled,"UEFI does not inherit ACPI reduced flags");
        auto ext=uefi(SarTable::Ewrd,revision,2);check(decode(sar,SarTable::Ewrd,ext),"UEFI EWRD accepted");
        unsigned bands=revision==2?11:12;
        for(unsigned p=0;p<3;++p)for(unsigned c=0;c<4;++c)for(unsigned b=0;b<12;++b)
            check(sar.profiles[p+1].chains[c][b]==(p<2 && b<bands?1+p*4*bands+c*bands+b:0),"UEFI EWRD stores all four chains per profile, no ACPI regrouping");
    }
    for(unsigned revision=0;revision<=4;++revision) {
        auto root=acpi(SarTable::Wgds,revision,5);check(sar.acpi<Access>(SarTable::Wgds,&root),"all geographic ACPI revisions accepted");
        unsigned bands=revision<2?2:revision==4?4:3,count=revision<3?3:5;
        for(unsigned p=0;p<8;++p)for(unsigned b=0;b<4;++b) {
            const auto &v=sar.geographic.bands[p][b];unsigned value=p<count?20+(p*bands+(b<bands?b:1))*3:0;
            check(v.maximum==value && v.chainA==(p<count?value+1:0) && v.chainB==(p<count?value+2:0),"ACPI geo fills omitted bands from 5 GHz and zeros unused profiles");
        }
    }
    for(unsigned revision=3;revision<=4;++revision) {
        auto raw=uefi(SarTable::Wgds,revision,5);check(decode(sar,SarTable::Wgds,raw),"UEFI geographic revisions accepted");
        const unsigned bands=revision==3?3:4;
        for(unsigned p=0;p<8;++p)for(unsigned b=0;b<4;++b) {
            const auto &v=sar.geographic.bands[p][b];unsigned value=p<5 && b<bands?1+(p*bands+b)*3:0;
            check(v.maximum==value && v.chainA==(value?value+1:0) && v.chainB==(value?value+2:0),"UEFI geo leaves absent bands and unused profiles zero");
        }
    }
    auto base=acpi(SarTable::Wrds,3);check(sar.acpi<Access>(SarTable::Wrds,&base),"restore base before malformed table tests");
    const BiosSar before=sar;
    for(SarTable kind:{SarTable::Wrds,SarTable::Ewrd,SarTable::Wgds}) {
        auto root=acpi(kind,3),broken=root;broken.children[2].children.pop_back();
        check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"short ACPI table rejected transactionally");
        broken=root;broken.children[0]=Object{};check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"revision type validated");
        broken=root;broken.children[0]=Object::number(UINT64_MAX);check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"revision cannot narrow to a supported value");
        broken=root;broken.children[2].children[4]=Object{};check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"limit must be integer");
        broken=root;broken.children[2].children[4]=Object::number(256);check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"limit range checked before narrowing");
        broken=root;broken.children[2].children[0]=Object::number(18);check(!sar.acpi<Access>(kind,&broken) && same(sar,before),"Bluetooth domain cannot supply Wi-Fi policy");
        auto raw=uefi(kind,3),bad=raw;bad.push_back(0);check(!decode(sar,kind,bad) && same(sar,before),"UEFI table requires exact size");
        for(unsigned length=0;length<raw.size();++length) {
            bad.assign(raw.begin(),raw.begin()+length);check(!decode(sar,kind,bad) && same(sar,before),"every truncated UEFI table rejected without partial state");
        }
        bad=raw;bad[0]=0;check(!decode(sar,kind,bad) && same(sar,before),"UEFI revision zero unsupported for SAR");
    }
    for(uint64_t count:{4ULL,0x100000002ULL,UINT64_MAX}) {
        auto root=acpi(SarTable::Ewrd,3);root.children[2].children[2]=Object::number(count);
        check(!sar.acpi<Access>(SarTable::Ewrd,&root) && same(sar,before),"extended count cannot exceed three or wrap");
    }
    for(unsigned count:{0U,2U,9U,255U}) {
        auto root=acpi(SarTable::Wgds,3,count);auto raw=uefi(SarTable::Wgds,3,count);
        check(!sar.acpi<Access>(SarTable::Wgds,&root) && !decode(sar,SarTable::Wgds,raw) && same(sar,before),"geographic count requires three through eight");
    }
    auto padded=acpi(SarTable::Wgds,3,3);padded.children[2].children.resize(2+3*3*3);
    check(!sar.acpi<Access>(SarTable::Wgds,&padded),"new ACPI geographic revisions require full eight-profile package even with three valid");
    for(SarTable kind:{SarTable::Wrds,SarTable::Ewrd}) {
        auto mixed=acpi(kind,0),newer=acpi(kind,3);
        mixed.children.push_back(newer.children[2]);
        check(!sar.acpi<Access>(kind,&mixed),"Linux newest-size-first lookup rejects revision mismatch instead of selecting another package");
    }
    auto mixedGeo=acpi(SarTable::Wgds,3);auto shortGeo=mixedGeo.children[2];shortGeo.children.resize(40);
    mixedGeo.children.insert(mixedGeo.children.begin()+2,shortGeo);
    check(!sar.acpi<Access>(SarTable::Wgds,&mixedGeo),"geographic package-range lookup cannot skip first malformed Wi-Fi package");
    auto disabled=acpi(SarTable::Wrds,3);disabled.children[2].children[1]=Object::number(2);
    check(sar.acpi<Access>(SarTable::Wrds,&disabled) && !sar.profiles[0].enabled,"ACPI WRDS mode tests bit zero");
    auto wideBase=acpi(SarTable::Wrds,3);
    wideBase.children[2].children[1]=Object::number(0x100000043ULL);
    uint8_t wideCommand[116];
    check(sar.acpi<Access>(SarTable::Wrds,&wideBase) && sar.sarCommand(1,1,wideCommand) &&
          u32(wideCommand+112)==0x21,"wide WRDS integer enables both chains with the low-word reduced-power flags");
    auto wideExtended=acpi(SarTable::Ewrd,3,2);
    wideExtended.children[2].children[1]=Object::number(1ULL<<32);
    check(sar.acpi<Access>(SarTable::Ewrd,&wideExtended) && sar.sarCommand(2,3,wideCommand) &&
          !sar.profiles[3].enabled,"EWRD with only a high mode bit enables both supplied extended profiles");
    for(auto kind:{SarTable::Wrds,SarTable::Ewrd}) {
        auto malformed=acpi(kind,3);
        malformed.children[2].children[1]=Object{};
        check(!sar.acpi<Access>(kind,&malformed),"ACPI SAR mode must be an integer");
    }
    auto enabled=uefi(SarTable::Wrds,3);put32(enabled.data()+1,2);
    check(decode(sar,SarTable::Wrds,enabled) && sar.profiles[0].enabled,"UEFI follows Linux bool mode conversion");
    auto empty=uefi(SarTable::Ewrd,3,0);check(decode(sar,SarTable::Ewrd,empty) && !sar.extendedCount && !sar.profiles[1].enabled,"zero extended count resets profiles");

    Provider provider;for(unsigned i=0;i<3;++i){provider.tables[i]=acpi(static_cast<SarTable>(i),3);provider.variables[i]=uefi(static_cast<SarTable>(i),3);}
    sar.load(provider,1);check(provider.calls==std::vector<unsigned>({3,4,5}) && sar.wrdsSource==BiosSource::Uefi && sar.geographic.source==BiosSource::Uefi,"locked source priority applied independently to each table");
    provider.calls.clear();sar.load(provider,0);check(provider.calls==std::vector<unsigned>({0,1,2}) && sar.wrdsSource==BiosSource::Acpi,"unlocked GLAI selects ACPI for WRDS/EWRD/WGDS");
    provider.calls.clear();provider.variables[1].clear();sar.load(provider,2);
    check(provider.calls==std::vector<unsigned>({3,4,1,5}) && sar.ewrdSource==BiosSource::Acpi && sar.wrdsSource==BiosSource::Uefi,"one malformed UEFI table falls back without replacing other sources");
    provider.calls.clear();provider.tables[0]=Object{};provider.variables[0].clear();sar.load(provider,1);
    check(provider.calls==std::vector<unsigned>({3,0,5}) && sar.wrdsSource==BiosSource::None && sar.geographic.source==BiosSource::Uefi,"missing base skips EWRD but retains orphan geo diagnostics");
    unsigned sends=0;check(sar.configure([&](CommandId,Bytes){++sends;return Error::None;})==Error::None && sends==0,"orphan geographic table never sent");

    base=acpi(SarTable::Wrds,3);auto geo=acpi(SarTable::Wgds,4,3);auto ext=acpi(SarTable::Ewrd,3,3);
    check(sar.acpi<Access>(SarTable::Wrds,&base) && sar.acpi<Access>(SarTable::Wgds,&geo) && sar.acpi<Access>(SarTable::Ewrd,&ext),"prepare complete literal command fixture");
    uint8_t command[116],expected[116]={};expected[0]=2;
    for(unsigned i=0;i<24;++i)expected[10+2*i]=i+1;expected[112]=0x55;
    check(sar.sarCommand(1,1,command) && !std::memcmp(command,expected,sizeof(command)),"literal 116-byte v11 command: common header, two chains, zero CDB/timer and flags at 112");
    check(sar.sarCommand(2,3,command) && u16(command+10)==1 && u16(command+34)==37,"per-chain profile selection preserves own chain index");
    check(!sar.sarCommand(0,1,command) && !sar.sarCommand(1,5,command),"profile zero disables nothing and out-of-range cannot index memory");
    sar.profiles[2].enabled=false;check(!sar.sarCommand(1,3,command),"one disabled selected chain suppresses the whole command");
    uint8_t geographic[136],geoExpected[136]={};
    for(unsigned i=0;i<12;++i){geoExpected[4+4*i]=20+3*i;geoExpected[6+4*i]=21+3*i;geoExpected[7+4*i]=22+3*i;}
    geoExpected[132]=1;geoExpected[133]=4;
    check(sar.geoCommand(geographic) && !std::memcmp(geographic,geoExpected,sizeof(geographic)),"literal 136-byte v6 command and source/revision trailer");
    sends=0;check(sar.configure([&](CommandId id,Bytes bytes){++sends;check(sends==1?id.opcode==0x9f && bytes.size==116:id.group==4 && id.opcode==5 && bytes.size==136,"native configuration sends SAR then geographic table");return Error::None;})==Error::None && sends==2,"configuration installs both tables");
    sends=0;check(sar.configure([&](CommandId,Bytes){++sends;return Error::Timeout;})==Error::Timeout && sends==1,"SAR command failure prevents geographic command and propagates activation failure");
    sends=0;check(sar.configure([&](CommandId,Bytes){return ++sends==2?Error::Firmware:Error::None;})==Error::Firmware && sends==2,"geographic failure propagates activation failure");
    // Surface BE201 table metadata from ioreg -lw0 (25G241). The band values
    // are synthetic. iwl_mld_init_sar returns success before geo init when
    // its default WRDS profile is disabled, even with valid WGDS profiles.
    Provider surface;
    auto &wrds = surface.variables[static_cast<unsigned>(SarTable::Wrds)];
    wrds = uefi(SarTable::Wrds, 2);
    put32(wrds.data() + 1, 0);
    surface.variables[static_cast<unsigned>(SarTable::Ewrd)] = uefi(SarTable::Ewrd, 2, 0);
    surface.variables[static_cast<unsigned>(SarTable::Wgds)] = uefi(SarTable::Wgds, 3, 3);
    sar.load(surface, 1);
    check(sar.wrdsSource == BiosSource::Uefi && sar.wrdsRevision == 2 && !sar.profiles[0].enabled,
          "Surface WRDS revision 2 loads with the base profile disabled");
    check(sar.ewrdSource == BiosSource::Uefi && sar.ewrdRevision == 2 && sar.extendedCount == 0,
          "Surface EWRD revision 2 supplies no extended profiles");
    check(sar.geographic.source == BiosSource::Uefi && sar.geographic.revision == 3 && sar.geographic.count == 3,
          "Surface WGDS revision 3 loads all three profiles");
    std::vector<CommandId> sarCommands;
    const auto result = sar.configure([&](CommandId id, Bytes) {
        sarCommands.push_back(id);
        return Error::None;
    });
    check(result == Error::None && sarCommands.empty(), "Surface SAR stage succeeds with an empty command list");
    std::printf("PASS BiosSarTests checks=%u\n",checks);
}
