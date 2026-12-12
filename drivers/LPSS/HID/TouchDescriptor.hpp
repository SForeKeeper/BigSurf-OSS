// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <stddef.h>
namespace BigSurfTouch {
constexpr unsigned maxContacts=10, maxFields=192, maxGroups=16;
enum class Kind : uint8_t { None, Touch, Pen };
enum class Role : uint8_t { None, X, Y, Tip, Confidence, ID, Count, Scan, InRange, Pressure, TiltX, TiltY, Barrel, Eraser, Invert };
struct Field {
    uint16_t bit=0;
    uint8_t size=0, report=0, group=0;
    Kind kind=Kind::None;Role role=Role::None;
    int32_t minimum=0, maximum=0;
    int32_t physicalMin=0,physicalMax=0;uint32_t unit=0;int8_t exponent=0;
};
struct Contact { uint32_t id=0; int32_t x=0,y=0; bool tip=false,confidence=true,hasConfidence=false; };
struct Pen {
    uint32_t id=1;int32_t x=0,y=0,pressure=0,tiltX=0,tiltY=0;
    bool range=false,tip=false,barrel=false,eraser=false,invert=false;
    bool hasPressure=false,hasTiltX=false,hasTiltY=false;
};
struct Packet {
    Contact contacts[maxContacts]{};unsigned records=0;
    Pen pen{};bool hasPen=false,hasTouch=false,hasCount=false,hasScan=false;
    uint32_t count=0,scan=0;uint8_t scanBits=0;
};
inline int32_t signedValue(uint32_t value,unsigned bits) {
    if(bits==32)return int32_t(value);
    return (value&(uint32_t(1)<<(bits-1))) ? int32_t(int64_t(value)-(int64_t(1)<<bits)) : int32_t(value);
}
inline Role role(uint32_t usage) {
    switch(usage) {
        case 0x10030:return Role::X;case 0x10031:return Role::Y;
        case 0xd0042:return Role::Tip;case 0xd0047:return Role::Confidence;
        case 0xd0051:return Role::ID;case 0xd0054:return Role::Count;
        case 0xd0056:return Role::Scan;case 0xd0032:return Role::InRange;
        case 0xd0030:return Role::Pressure;case 0xd003d:return Role::TiltX;
        case 0xd003e:return Role::TiltY;case 0xd0044:return Role::Barrel;
        case 0xd0045:return Role::Eraser;case 0xd003c:return Role::Invert;
        default:return Role::None;
    }
}
struct Descriptor {
    Field fields[maxFields]{};
    uint16_t inputBits[256]{},touchGroups[256]{},penGroups[256]{};
    unsigned fieldCount=0,groups=0;
    bool numbered=false,hasTouch=false,hasPen=false,confidence=false;
    struct Globals {uint32_t page=0,size=0,count=0,rawMax=0;int32_t minimum=0,maximum=0;uint8_t report=0,maxSize=0;int32_t physicalMin=0,physicalMax=0;uint32_t unit=0;int8_t exponent=0;};
    bool parse(const uint8_t *bytes,size_t length) {
        fieldCount=groups=0;numbered=hasTouch=hasPen=confidence=false;
        for(unsigned i=0;i<256;i++)inputBits[i]=touchGroups[i]=penGroups[i]=0;
        if(!bytes||!length||length>4096)return false;
        Globals g{},saved[4]{};unsigned pushed=0;
        struct Collection {Kind kind;uint8_t group;};Collection stack[16]{};
        unsigned depth=0;uint32_t usages[32]{},usageMin=0,usageMax=0;unsigned usageCount=0;
        bool range=false,unNumbered=false;
        for(size_t offset=0;offset<length;) {
            uint8_t prefix=bytes[offset++];if(prefix==0xfe)return false;
            unsigned size=prefix&3;if(size==3)size=4;
            if(size>length-offset)return false;
            uint32_t value=0;for(unsigned i=0;i<size;i++)value|=uint32_t(bytes[offset++])<<(i*8);
            unsigned type=(prefix>>2)&3,tag=prefix>>4;
            if(type==1) {
                switch(tag) {
                    case 0:if(value>0xffff)return false;g.page=value;break;
                    case 1:if(!size)return false;g.minimum=signedValue(value,size*8);
                        if(g.minimum>=0&&g.maxSize&&g.maximum<g.minimum&&g.rawMax<=0x7fffffff)g.maximum=int32_t(g.rawMax);
                        break;
                    case 2:if(!size)return false;
                        g.rawMax=value;g.maxSize=uint8_t(size);
                        // Linux hid-core.c:440-448 chooses Logical Maximum signedness from the Logical Minimum
                        // current at that item, and hid_add_field accepts the result (max=-1). BigSurf re-reads
                        // the raw maximum as unsigned when a later non-negative minimum follows (a leniency).
                        if(g.minimum<0)g.maximum=signedValue(value,size*8);
                        else {if(value>0x7fffffff)return false;g.maximum=int32_t(value);}break;
                    case 3:if(!size)return false;g.physicalMin=signedValue(value,size*8);break;
                    case 4:if(!size)return false;g.physicalMax=g.physicalMin<0?signedValue(value,size*8):int32_t(value);break;
                    case 5:g.exponent=int8_t(signedValue(value&15,4));break;
                    case 6:g.unit=value;break;
                    case 7:if(value>32)return false;g.size=value;break;
                    case 8:if(!value||value>255||unNumbered)return false;g.report=uint8_t(value);numbered=true;break;
                    // Bound layout accounting independently of transducer extraction.
                    // Elan also declares large, unrelated vendor input reports.
                    case 9:if(value>0xffff)return false;g.count=value;break;
                    case 10:if(pushed==4)return false;saved[pushed++]=g;break;
                    case 11:if(!pushed)return false;g=saved[--pushed];break;
                    default:break; // Units/physical ranges do not affect bit extraction.
                }
            } else if(type==2) {
                uint32_t usage=size==4?value:(g.page<<16)|value;
                if(tag==0){if(usageCount==32)return false;usages[usageCount++]=usage;}
                else if(tag==1){usageMin=usage;range=true;}
                else if(tag==2)usageMax=usage;
                else if(tag==10)return false; // Delimiter alternatives are ambiguous.
            } else if(type==0) {
                if(tag==10) {
                    if(depth==16)return false;
                    uint32_t usage=usageCount?usages[0]:usageMin;
                    Collection c=depth?stack[depth-1]:Collection{Kind::None,0};
                    if(usage==0xd0004||(usage==0xd0022&&c.kind==Kind::Touch)) {
                        if(groups==maxGroups)return false;c={Kind::Touch,uint8_t(groups++)};
                    } else if(usage==0xd0002||usage==0xd0020) {
                        if(groups==maxGroups)return false;c={Kind::Pen,uint8_t(groups++)};
                    }
                    stack[depth++]=c;
                } else if(tag==12) {if(!depth)return false;--depth;}
                else if(tag==8) {
                    if(!g.size||!g.count||!depth)return false;
                    if(numbered&&!g.report)return false;
                    if(!g.report)unNumbered=true;
                    uint32_t start=inputBits[g.report];if(!start&&g.report)start=8;
                    // Even ignored reports must fit inputBits without truncation.
                    uint32_t end=start+g.size*g.count;if(end>0xffff)return false;
                    const Collection c=stack[depth-1];
                    if(c.kind!=Kind::None&&(g.count>1024||end>4096*8))return false;
                    if(range&&(usageMax<usageMin||usageMax-usageMin>1024))return false;
                    // Account for vendor blobs without iterating or extracting them.
                    for(unsigned i=0;c.kind!=Kind::None&&i<g.count;i++) {
                        uint32_t usage=usageCount?usages[i<usageCount?i:usageCount-1]:
                            (range?usageMin+(i<=usageMax-usageMin?i:usageMax-usageMin):0);
                        Role r=role(usage);
                        if((value&1)||r==Role::None||c.kind==Kind::None)continue;
                        if(!(value&2)||fieldCount==maxFields||g.maximum<g.minimum)return false;
                        if((r==Role::X||r==Role::Y||r==Role::Pressure||r==Role::TiltX||r==Role::TiltY)&&g.maximum==g.minimum)return false;
                        bool duplicate=false;
                        for(unsigned j=0;j<fieldCount;j++)
                            if(fields[j].report==g.report&&fields[j].group==c.group&&fields[j].role==r){duplicate=true;break;}
                        if(duplicate) {
                            // Linux maps a consecutive same-field repeat to ABS_MT_TOOL_X/Y
                            // (hid-multitouch.c mt_touch_input_mapping); other duplicates go through
                            // mt_store_field. BigSurf keeps the first X/Y.
                            if(c.kind==Kind::Touch&&(r==Role::X||r==Role::Y))continue;
                            return false;
                        }
                        fields[fieldCount++]={uint16_t(start+i*g.size),uint8_t(g.size),g.report,c.group,c.kind,r,g.minimum,g.maximum,g.physicalMin,g.physicalMax,g.unit,g.exponent};
                    }
                    inputBits[g.report]=uint16_t(end);
                }
                usageCount=0;usageMin=usageMax=0;range=false;
            } else return false;
        }
        if(depth||pushed||!fieldCount)return false;
        // A transducer's mandatory axes and state must occur together in a report.
        for(unsigned report=0;report<256;report++)for(unsigned group=0;group<groups;group++) {
            unsigned mask=0;Kind kind=Kind::None;
            for(unsigned i=0;i<fieldCount;i++) {
                const auto &f=fields[i];if(f.report!=report||f.group!=group)continue;
                kind=f.kind;
                if(f.role==Role::X)mask|=1;if(f.role==Role::Y)mask|=2;if(f.role==Role::Tip)mask|=4;
                if(f.role==Role::ID)mask|=8;if(f.role==Role::InRange)mask|=16;
                if(f.role==Role::Confidence)confidence=true;
            }
            if(!(mask&3))continue; // Application-level Count/Scan fields.
            if(kind==Kind::Touch){if((mask&15)!=15)return false;hasTouch=true;touchGroups[report]|=uint16_t(1u<<group);}
            else if(kind==Kind::Pen){if((mask&23)!=23)return false;hasPen=true;penGroups[report]|=uint16_t(1u<<group);}
        }
        // An unrelated collection can append to the same report ID. It must not
        // extend a relevant report past the adapter's existing 4096-byte bound.
        for(unsigned report=0;report<256;report++)
            if((touchGroups[report]||penGroups[report])&&inputBits[report]>4096*8)return false;
        return hasTouch||hasPen;
    }
    static bool extractRaw(const Field &f,const uint8_t *bytes,size_t length,int32_t &value) {
        if(!f.size||f.size>32||size_t(f.bit)+f.size>length*8)return false;
        uint32_t raw=0;
        for(unsigned i=0;i<f.size;i++)raw|=uint32_t((bytes[(f.bit+i)/8]>>((f.bit+i)%8))&1)<<i;
        value=f.minimum<0?signedValue(raw,f.size):int32_t(raw);
        return true;
    }
    static bool extract(const Field &f,const uint8_t *bytes,size_t length,int32_t &value) {
        return extractRaw(f,bytes,length,value)&&value>=f.minimum&&value<=f.maximum;
    }
    static int32_t scale(int32_t value,const Field &f,int32_t maximum) {
        return int32_t((int64_t(value)-f.minimum)*maximum/(int64_t(f.maximum)-f.minimum));
    }
    // Return 16.16 degrees. HID angular units are degrees (English rotation)
    // or radians (SI rotation); unqualified small signed ranges use degrees.
    static bool tilt(int32_t value,const Field &f,int32_t &out) {
        if(f.exponent < -4 || f.exponent > 4 || (f.unit!=0 && f.unit!=0x14 && f.unit!=0x12))return false;
        int64_t fixed=int64_t(value)*65536;
        if(f.physicalMax>f.physicalMin)
            fixed=int64_t(f.physicalMin)*65536+((int64_t(value)-f.minimum)*65536/(int64_t(f.maximum)-f.minimum))*(int64_t(f.physicalMax)-f.physicalMin);
        else if(f.minimum < -90 || f.maximum > 90)return false;
        for(int e=f.exponent;e>0;--e){if(fixed>1000000000||fixed< -1000000000)return false;fixed*=10;}
        for(int e=f.exponent;e<0;++e)fixed/=10;
        if(f.unit==0x12)fixed=fixed*180*113/355;
        if(fixed < -90*65536 || fixed > 90*65536)return false;
        out=int32_t(fixed);return true;
    }
    bool relevant(const uint8_t *bytes,size_t length) const {
        if(!bytes||!length)return true;
        unsigned report=numbered?bytes[0]:0;return touchGroups[report]||penGroups[report];
    }
    bool decode(const uint8_t *bytes,size_t length,Packet &out) const {
        if(!bytes||!length)return false;
        uint8_t report=numbered?bytes[0]:0;
        if(!inputBits[report])return false;
        // Linux hid-core.c hid_report_raw_event: a long report is truncated to
        // the descriptor size and a short one is zero-padded.
        const size_t need=(inputBits[report]+7u)/8u;
        uint8_t padded[256];
        if(length<need) {
            if(need>sizeof(padded))return false;
            for(size_t i=0;i<need;i++)padded[i]=i<length?bytes[i]:0;
            bytes=padded;
        }
        length=need;
        Packet p{};Contact contacts[maxGroups]{};Pen pens[maxGroups]{};
        bool touchSeen[maxGroups]{},penSeen[maxGroups]{};
        for(unsigned i=0;i<fieldCount;i++) {
            const auto &f=fields[i];if(f.report!=report)continue;
            int32_t v;if(!extractRaw(f,bytes,length,v))return false;
            bool inBounds=v>=f.minimum&&v<=f.maximum;
            // Linux hid-input.c hidinput_hid_event clamps out-of-range axis values.
            const int32_t clamped=v<f.minimum?f.minimum:(v>f.maximum?f.maximum:v);
            if(f.role==Role::Count){if(!inBounds||v<0||v>int32_t(maxContacts)||p.hasCount)return false;p.count=uint32_t(v);p.hasCount=true;p.hasTouch=true;continue;}
            if(f.role==Role::Scan){if(!inBounds||v<0||p.hasScan)return false;p.scan=uint32_t(v);p.scanBits=f.size;p.hasScan=true;continue;}
            if(f.kind==Kind::Touch && (touchGroups[report]&(1u<<f.group))) {
                auto &c=contacts[f.group];touchSeen[f.group]=true;p.hasTouch=true;
                // Inactive slots often hold 0 or 0xffff outside [minimum, maximum];
                // axes are clamped, never a reason to drop the report.
                switch(f.role) {
                    case Role::X:c.x=scale(clamped,f,32767);break;
                    case Role::Y:c.y=scale(clamped,f,32767);break;
                    case Role::Tip:if(!inBounds)return false;c.tip=v!=0;break;
                    case Role::Confidence:if(!inBounds)return false;c.confidence=v!=0;c.hasConfidence=true;break;
                    case Role::ID:if(!inBounds||v<0)return false;c.id=uint32_t(v);break;default:break;
                }
            } else if(f.kind==Kind::Pen && (penGroups[report]&(1u<<f.group))) {
                auto &pen=pens[f.group];penSeen[f.group]=true;
                switch(f.role) {
                    case Role::X:pen.x=scale(clamped,f,65535);break;
                    case Role::Y:pen.y=scale(clamped,f,65535);break;
                    case Role::ID:if(!inBounds||v<0)return false;pen.id=uint32_t(v);break;
                    case Role::InRange:if(!inBounds)return false;pen.range=v!=0;break;
                    case Role::Tip:if(!inBounds)return false;pen.tip=v!=0;break;
                    case Role::Barrel:if(!inBounds)return false;pen.barrel=v!=0;break;
                    case Role::Eraser:if(!inBounds)return false;pen.eraser=v!=0;break;
                    case Role::Invert:if(!inBounds)return false;pen.invert=v!=0;break;
                    case Role::Pressure:pen.pressure=scale(clamped,f,65535);pen.hasPressure=true;break;
                    // An unsupported tilt unit stays a reject.
                    case Role::TiltX:if(!tilt(clamped,f,pen.tiltX))return false;pen.hasTiltX=true;break;
                    case Role::TiltY:if(!tilt(clamped,f,pen.tiltY))return false;pen.hasTiltY=true;break;default:break;
                }
            }
        }
        for(unsigned i=0;i<groups;i++) {
            if(touchSeen[i]){
                if(p.records==maxContacts)return false;
                p.contacts[p.records++]=contacts[i];
            }
            if(penSeen[i]){
                if(p.hasPen)return false;
                p.hasPen=true;p.pen=pens[i];
            }
        }
        out=p;return p.hasTouch||p.hasPen;
    }
};
}
