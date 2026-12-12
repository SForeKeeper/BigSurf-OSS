// SPDX-License-Identifier: BSD-3-Clause
// Decode platform SAR tables and serialize the selected profiles for MLD startup.
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
enum class SarTable:uint8_t {Wrds,Ewrd,Wgds};
enum class BiosSource:uint8_t {None,Acpi,Uefi};
struct BiosSar {
    struct Profile {bool enabled=false;uint8_t chains[4][12]={};};
    struct GeoBand {uint8_t maximum=0,chainA=0,chainB=0;};
    struct Geographic {GeoBand bands[8][4]={};uint8_t count=0,revision=0;BiosSource source=BiosSource::None;};
    Profile profiles[4]={};Geographic geographic;
    BiosSource wrdsSource=BiosSource::None,ewrdSource=BiosSource::None;
    uint8_t wrdsRevision=0,ewrdRevision=0,extendedCount=0,reducedFlags=0;
    static constexpr size_t SgomMapBytes = 26 * 13;
    // iwl_sar_offset_mapping_cmd ends with two reserved zero bytes.
    uint8_t sgomCommand[SgomMapBytes + 2] = {};
    bool sgomEnabled = false;

    // Each nibble selects one WGDS profile. iwl_uefi_sgom_parse maps an
    // unknown profile to zero without disturbing the other country in the byte.
    bool parseSgom(Bytes bytes) {
        if (bytes.size < 1 + SgomMapBytes || bytes.data[0] != 1) return false;
        for (size_t i = 0; i < SgomMapBytes; ++i) {
            const unsigned low = bytes.data[1 + i] & 0xf;
            const unsigned high = bytes.data[1 + i] >> 4;
            sgomCommand[i] = static_cast<uint8_t>((high <= geographic.count ? high << 4 : 0) |
                                                  (low <= geographic.count ? low : 0));
        }
        return true;
    }

    template<class Access> static typename Access::Node package(typename Access::Node root,unsigned count,uint64_t &revision,unsigned maximum=0) {
        if(Access::count(root)<2 || !Access::integer(Access::at(root,0),revision))return nullptr;
        if(!maximum)maximum=count;
        for(unsigned i=1;i<Access::count(root);++i) {
            auto p=Access::at(root,i);uint64_t domain=0;
            if(Access::count(p)>=count && Access::count(p)<=maximum && Access::integer(Access::at(p,0),domain) && domain==7)return p;
        }
        return nullptr;
    }
    template<class Access> static bool number(typename Access::Node p,unsigned index,uint64_t limit,uint64_t &value) {
        return Access::integer(Access::at(p,index),value) && value<=limit;
    }
    template<class Access> static bool chains(typename Access::Node p,unsigned &position,Profile &profile,unsigned first,unsigned count,unsigned bands) {
        for(unsigned chain=first;chain<first+count;++chain)for(unsigned band=0;band<bands;++band) {
            uint64_t value=0;if(!number<Access>(p,position++,255,value))return false;
            profile.chains[chain][band]=static_cast<uint8_t>(value);
        }
        return true;
    }
    template<class Access> bool acpi(SarTable kind,typename Access::Node root) {
        uint64_t revision=0;
        if(Access::count(root)<2 || !Access::integer(Access::at(root,0),revision))return false;
        if(kind==SarTable::Wgds)return acpiGeo<Access>(root,revision);
        if(revision>3)return false;
        unsigned bands=0,chainCount=0;typename Access::Node p=nullptr;
        // Linux tries known package sizes from newest to oldest, then verifies
        // the revision. Do not bypass a malformed earlier matching package.
        for(int candidate=3;candidate>=0;--candidate) {
            bands=candidate==0?5:candidate==3?12:11;chainCount=candidate<2?2:4;
            const unsigned count=kind==SarTable::Wrds?2+chainCount*bands:3+3*chainCount*bands;
            p=package<Access>(root,count,revision);if(!p)continue;
            if(revision!=static_cast<unsigned>(candidate))return false;
            break;
        }
        if(!p)return false;
        uint64_t mode=0;if(!Access::integer(Access::at(p,1),mode))return false;
        if(kind==SarTable::Wrds) {
            // iwl_acpi_get_wrds_table takes 32-bit flags. EWRD tests the full
            // ACPI integer for a nonzero enable value.
            const auto flags=static_cast<uint32_t>(mode);
            Profile candidate;unsigned position=2;
            if(!chains<Access>(p,position,candidate,0,chainCount,bands))return false;
            candidate.enabled=flags&1;profiles[0]=candidate;
            reducedFlags=static_cast<uint8_t>(flags>>1);wrdsRevision=static_cast<uint8_t>(revision);wrdsSource=BiosSource::Acpi;
            return true;
        }
        uint64_t countProfiles=0;if(!number<Access>(p,2,3,countProfiles))return false;
        Profile candidates[3]={};unsigned position=3;
        // ACPI EWRD places all non-CDB profiles before all CDB profiles.
        for(unsigned i=0;i<countProfiles;++i)if(!chains<Access>(p,position,candidates[i],0,2,bands))return false;
        if(revision>=2)for(unsigned i=0;i<countProfiles;++i)if(!chains<Access>(p,position,candidates[i],2,2,bands))return false;
        for(unsigned i=0;i<3;++i){candidates[i].enabled=i<countProfiles && mode;profiles[i+1]=candidates[i];}
        extendedCount=static_cast<uint8_t>(countProfiles);ewrdRevision=static_cast<uint8_t>(revision);ewrdSource=BiosSource::Acpi;return true;
    }
    template<class Access> bool acpiGeo(typename Access::Node root,uint64_t revision) {
        if(revision>4)return false;
        const unsigned bands=revision<2?2:revision==4?4:3;
        const unsigned capacity=revision<3?3:8,header=revision<3?1:2;
        typename Access::Node p=nullptr;
        for(int candidate=4;candidate>=1;--candidate) {
            const unsigned candidateBands=candidate==1?2:candidate==4?4:3;
            const unsigned candidateCapacity=candidate<3?3:8,candidateHeader=candidate<3?1:2;
            const unsigned maximum=candidateHeader+candidateCapacity*candidateBands*3;
            const unsigned minimum=candidate<3?maximum:candidateHeader+3*candidateBands*3;
            auto found=package<Access>(root,minimum,revision,maximum);
            if(!found || !(revision==static_cast<unsigned>(candidate) || (candidate==1 && revision==0)))continue;
            // Newer revisions allow a valid-profile count of 3..8, but Linux
            // requires storage for the full eight-profile table.
            if(Access::count(found)!=header+capacity*bands*3)return false;
            p=found;break;
        }
        if(!p)return false;
        uint64_t count=3;
        if(revision>=3 && (!number<Access>(p,1,8,count) || count<3))return false;
        Geographic candidate;candidate.count=static_cast<uint8_t>(count);candidate.revision=static_cast<uint8_t>(revision);
        candidate.source=BiosSource::Acpi;unsigned position=header;
        for(unsigned i=0;i<count;++i)for(unsigned band=0;band<4;++band) {
            auto &entry=candidate.bands[i][band];
            if(band>=bands){entry=candidate.bands[i][1];continue;}
            uint64_t maximum=0,a=0,b=0;
            if(!number<Access>(p,position++,255,maximum) || !number<Access>(p,position++,255,a) || !number<Access>(p,position++,255,b))return false;
            entry={static_cast<uint8_t>(maximum),static_cast<uint8_t>(a),static_cast<uint8_t>(b)};
        }
        geographic=candidate;return true;
    }
    bool uefi(SarTable kind,Bytes bytes) {
        if(!bytes.data || !bytes.size)return false;
        const unsigned revision=bytes.data[0];
        if(kind==SarTable::Wgds) {
            if(revision!=3 && revision!=4)return false;
            const unsigned bands=revision==3?3:4;
            if(bytes.size!=2+8*bands*3 || bytes.data[1]<3 || bytes.data[1]>8)return false;
            Geographic candidate;candidate.count=bytes.data[1];candidate.revision=static_cast<uint8_t>(revision);candidate.source=BiosSource::Uefi;
            unsigned position=2;
            for(unsigned i=0;i<candidate.count;++i)for(unsigned band=0;band<bands;++band) {
                candidate.bands[i][band]={bytes.data[position],bytes.data[position+1],bytes.data[position+2]};position+=3;
            }
            // Unlike ACPI, Linux leaves absent UEFI bands zero-filled.
            geographic=candidate;return true;
        }
        if(revision!=2 && revision!=3)return false;
        const unsigned bands=revision==2?11:12,header=kind==SarTable::Wrds?5:9;
        const unsigned capacity=kind==SarTable::Wrds?1:3;
        if(bytes.size!=header+capacity*4*bands)return false;
        const unsigned count=kind==SarTable::Wrds?1:u32(bytes.data+5);if(count>3)return false;
        Profile candidates[3]={};unsigned position=header;
        for(unsigned i=0;i<count;++i) {
            // Linux's UEFI profile helper takes bool enabled, so a nonzero
            // 32-bit mode enables a profile. ACPI WRDS instead tests bit zero.
            candidates[i].enabled=u32(bytes.data+1)!=0;
            for(unsigned chain=0;chain<4;++chain)for(unsigned band=0;band<bands;++band)
                candidates[i].chains[chain][band]=bytes.data[position++];
        }
        if(kind==SarTable::Wrds) {
            profiles[0]=candidates[0];wrdsRevision=static_cast<uint8_t>(revision);wrdsSource=BiosSource::Uefi;
            reducedFlags=0; // Linux does not derive reduced-power flags from UEFI mode.
        } else {
            for(unsigned i=0;i<3;++i)profiles[i+1]=candidates[i];
            extendedCount=static_cast<uint8_t>(count);ewrdRevision=static_cast<uint8_t>(revision);ewrdSource=BiosSource::Uefi;
        }
        return true;
    }
    template<class Provider> void load(Provider &provider,uint8_t lockStatus) {
        *this=BiosSar{};
        const bool locked=lockStatus==1 || lockStatus==2;
        const bool base=(locked && provider.uefi(SarTable::Wrds,*this)) || provider.acpi(SarTable::Wrds,*this);
        if(base) {
            if(!(locked && provider.uefi(SarTable::Ewrd,*this)))provider.acpi(SarTable::Ewrd,*this);
        }
        // Retain an orphan WGDS for diagnostics, as Linux does, but never send
        // geographic offsets unless an enabled base SAR profile was installed.
        if(!(locked && provider.uefi(SarTable::Wgds,*this)))provider.acpi(SarTable::Wgds,*this);
        // iwl_uefi_get_sgom_table uses WGDS availability independently of
        // WRDS enablement and the GLAI lock used for the dual-source tables.
        if (geographic.source != BiosSource::None) sgomEnabled = provider.readSgom(*this);
    }
    bool sarCommand(unsigned profileA,unsigned profileB,uint8_t (&bytes)[116]) const {
        for(auto &byte:bytes)byte=0;
        if(!profileA || profileA>4 || !profileB || profileB>4 || wrdsSource==BiosSource::None)return false;
        const unsigned selected[2]={profileA-1,profileB-1};
        if(!profiles[selected[0]].enabled || !profiles[selected[1]].enabled)return false;
        put32(bytes,2); // SET_CHAINS, with unused link/power/timer fields zero.
        for(unsigned chain=0;chain<2;++chain)for(unsigned band=0;band<12;++band)
            put16(bytes+10+2*(chain*12+band),profiles[selected[chain]].chains[chain][band]);
        // Linux MLD sends one non-CDB table; the second table stays zero.
        put32(bytes+112,reducedFlags);return true;
    }
    bool geoCommand(uint8_t (&bytes)[136]) const {
        for(auto &byte:bytes)byte=0;
        if(wrdsSource==BiosSource::None || !profiles[0].enabled || geographic.source==BiosSource::None)return false;
        // SET_TABLES operation is zero. All eight profiles/four bands are sent.
        for(unsigned i=0;i<8;++i)for(unsigned band=0;band<4;++band) {
            const auto &entry=geographic.bands[i][band];auto *out=bytes+4+4*(i*4+band);
            put16(out,entry.maximum);out[2]=entry.chainA;out[3]=entry.chainB;
        }
        bytes[132]=static_cast<uint8_t>(geographic.source);bytes[133]=geographic.revision;return true;
    }
    template<class Send> Error configure(Send send) const {
        if(!profiles[0].enabled)return Error::None;
        uint8_t sar[116]={};if(!sarCommand(1,1,sar))return Error::Invalid;
        const auto result=send(ReduceTxPower,Bytes{sar,sizeof(sar)});if(result!=Error::None)return result;
        if(geographic.source==BiosSource::None)return Error::None;
        uint8_t geo[136]={};if(!geoCommand(geo))return Error::Invalid;
        return send(GeographicSar,Bytes{geo,sizeof(geo)});
    }
};
}
