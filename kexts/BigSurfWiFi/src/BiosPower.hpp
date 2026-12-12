// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
// GLAI and SPLC revision 0 both contain a two-element Wi-Fi-domain package.
// Access retains the distinction between integers, arrays and other ACPI types.
template<class Access> bool biosWifiScalar(typename Access::Node root,uint64_t &value) {
    uint64_t revision=0;
    if(Access::count(root)<2 || !Access::integer(Access::at(root,0),revision) || revision)return false;
    for(unsigned i=1;i<Access::count(root);++i) {
        const auto package=Access::at(root,i);uint64_t domain=0;
        if(Access::count(package)!=2 || !Access::integer(Access::at(package,0),domain) || domain!=7)continue;
        // The pinned Linux SPLC reader tests integer.value against the type
        // constant here. Validate the actual type, as its GLAI reader does.
        return Access::integer(Access::at(package,1),value);
    }
    return false;
}
inline bool biosUefiSplc(Bytes bytes,uint64_t &value) {
    if(!bytes.data || bytes.size<5 || bytes.data[0])return false;
    value=u32(bytes.data+1);return true;
}
// AppleEFIRuntime exposes EFI status and lengths as 32-bit values. Its native
// wrapper owns runtime serialization; Reader supplies that wrapper and memory.
template<class Reader,class Consume> bool readBiosVariable(Reader &reader,uint32_t minimum,Consume consume) {
    uint32_t length=0;
    if(reader.get(length,nullptr)!=0x80000005U || length<minimum || length>65536)return false;
    const auto allocated=length;auto *bytes=reader.allocate(allocated);if(!bytes)return false;
    const auto status=reader.get(length,bytes);
    const bool valid=status==0 && length>=minimum && length<=allocated && consume(Bytes{bytes,length});
    reader.free(bytes,allocated);return valid;
}
template<class Reader> bool readBiosSplc(Reader &reader,uint64_t &value) {
    return readBiosVariable(reader,5,[&value](Bytes bytes){return biosUefiSplc(bytes,value);});
}
struct BiosPower {
    enum class Source:uint8_t {Default,Acpi,Uefi};
    static constexpr uint32_t MinimumMw=150,DefaultFmMw=3450,States=20;
    uint32_t maximumMw=DefaultFmMw;
    uint64_t rawMw=0;
    uint8_t lockStatus=0;
    bool lockValid=false,tableValid=false;
    Source source=Source::Default;
    // Match Linux regulatory.c source priority. A well-formed but out-of-range
    // UEFI budget chooses the RF default, not a different ACPI value.
    template<class Provider> void load(Provider &provider) {
        *this=BiosPower{};uint64_t lock=0;
        lockValid=provider.acpi("GLAI",lock) && lock<=2;
        if(lockValid)lockStatus=static_cast<uint8_t>(lock);
        if(lockStatus && provider.uefi(rawMw)){tableValid=true;source=Source::Uefi;}
        else if(provider.acpi("SPLC",rawMw)){tableValid=true;source=Source::Acpi;}
        if(tableValid && rawMw>=MinimumMw && rawMw<=DefaultFmMw)maximumMw=static_cast<uint32_t>(rawMw);
    }
    bool command(unsigned state,uint8_t (&bytes)[12]) const {
        if(state>=States || maximumMw<MinimumMw || maximumMw>DefaultFmMw)return false;
        const uint32_t budget=((maximumMw-MinimumMw)*(States-1-state))/(States-1)+MinimumMw;
        put32(bytes,1);put32(bytes+4,budget);put32(bytes+8,0);return true;
    }
};
}
