#ifndef BIGSURF_TOUCHPAD_FEATURES_HPP
#define BIGSURF_TOUCHPAD_FEATURES_HPP
#include <stdint.h>
#include <stddef.h>
namespace TypeCover {
// Bounded descriptor subset for standard PTP configuration. Offsets exclude ID.
// intensity (Haptics 0x0E:0x23) and threshold (Digitizer 0x0D:0xB0, Button Press
// Threshold) are optional settings (#372): a missing, duplicated or non-variable
// one is left absent and never fails the parse.
struct TouchpadFeatures {
    struct Field { unsigned id=0, bit=0, width=0; bool present=false; int32_t min=0, max=0; } mode, surface, buttons, intensity, threshold;
    unsigned bits[256] {};
    // Logical range of a setting field, as Linux hid_parser_global reads it:
    // the maximum is unsigned when the minimum is not negative.
    static bool inRange(const Field& f, unsigned value) {
        return f.present && f.min >= 0 && value >= unsigned(f.min) && value <= unsigned(f.max) && value < (1u<<f.width);
    }
    bool parse(const uint8_t* b, size_t n) {
        *this = TouchpadFeatures{};
        if(!b || !n)return false;
        bool dupIntensity=false, dupThreshold=false;
        struct G { unsigned page=0, size=0, count=0, id=0; int32_t lmin=0; uint32_t lmax=0; unsigned lmaxBytes=0; } g, stack[8];
        unsigned depth=0, collections=0, usages[64]{}, count=0, minimum=0; bool range=false;
        for (size_t i=0;i<n;) {
            unsigned p=b[i++], sz=p&3; if(sz==3) sz=4;
            if(p==254 || sz>n-i) return false;
            unsigned v=0; for(unsigned j=0;j<sz;j++) v|=unsigned(b[i++])<<(8*j);
            unsigned type=(p>>2)&3, tag=p>>4;
            if(type==1) {
                switch(tag) {
                case 0:g.page=v;break; case 7:g.size=v;break;
                case 1:g.lmin=sz==1?int32_t(int8_t(v)):sz==2?int32_t(int16_t(v)):int32_t(v);break;
                case 2:g.lmax=v;g.lmaxBytes=sz;break;
                case 8:if(!v || v>255)return false;g.id=v;break;
                case 9:g.count=v;break;
                case 10:if(depth==8)return false;stack[depth++]=g;break;
                case 11:if(!depth)return false;g=stack[--depth];break;
                }
            } else if(type==2 && tag==0) {
                if(count==64)return false;
                usages[count++]=sz==4?v:(g.page<<16)|v;
            } else if(type==2 && tag==1) {
                minimum=sz==4?v:(g.page<<16)|v; range=true;
            } else if(type==2 && tag==2) {
                unsigned maximum=sz==4?v:(g.page<<16)|v;
                if(!range || maximum<minimum)return false;
                // Only configuration usages are needed from long usage ranges.
                if(maximum-minimum<64 && count+maximum-minimum+1<=64)
                    for(unsigned j=0;j<=maximum-minimum;j++) usages[count++]=minimum+j;
                else if(minimum<=0x000d0058 && maximum>=0x000d0052)return false;
                range=false;
            } else if(type==0) {
                if(tag==10) { if(++collections>32)return false; }
                if(tag==12) { if(!collections)return false; --collections; }
                if(tag==11) {
                    if(!g.id || !g.size || g.size>1904 || g.count>1904/g.size || bits[g.id]>1904-g.count*g.size)return false;
                    for(unsigned j=0;j<count && j<g.count;j++) {
                        Field* f=usages[j]==0x000d0052?&mode:usages[j]==0x000d0057?&surface:usages[j]==0x000d0058?&buttons:nullptr;
                        if(f && !(v&1)) {
                            if(!(v&2))return false;
                            if(f->present || g.size>8)return false;
                            f->id=g.id; f->bit=bits[g.id]+j*g.size; f->width=g.size; f->present=true;
                        }
                        bool* dup=usages[j]==0x000e0023?&dupIntensity:usages[j]==0x000d00b0?&dupThreshold:nullptr;
                        Field* s=usages[j]==0x000e0023?&intensity:usages[j]==0x000d00b0?&threshold:nullptr;
                        if(s && !(v&1)) {
                            int32_t smax=g.lmin<0?(g.lmaxBytes==1?int32_t(int8_t(g.lmax)):g.lmaxBytes==2?int32_t(int16_t(g.lmax)):int32_t(g.lmax)):int32_t(g.lmax);
                            if(s->present || *dup || !(v&2) || g.size>8 || g.lmin<0 || smax<g.lmin) { *s=Field{}; *dup=true; }
                            else { s->id=g.id; s->bit=bits[g.id]+j*g.size; s->width=g.size; s->present=true; s->min=g.lmin; s->max=smax; }
                        }
                    }
                    bits[g.id]+=g.size*g.count;
                }
                count=0; range=false;
            }
        }
        return !depth && !collections && mode.present;
    }
    unsigned bytes(unsigned id)const{return 1+(bits[id]+7)/8;}
    static bool put(uint8_t* b,size_t n,const Field& f,unsigned value) {
        if(!b || !f.present || !f.width || f.width>8 || value>=(1u<<f.width) || n<2 || b[0]!=f.id || f.bit>8*(n-1) || f.width>8*(n-1)-f.bit)return false;
        for(unsigned j=0;j<f.width;j++) {
            unsigned k=f.bit+j; uint8_t mask=uint8_t(1u<<(k%8));
            b[1+k/8]=(b[1+k/8]&~mask)|((value&(1u<<j))?mask:0);
        }
        return true;
    }
    static bool matches(const uint8_t* b,size_t n,const Field& f,unsigned value) {
        if(!b || n<2 || !f.present || !f.width || f.width>8 || f.bit>8*(n-1) || f.width>8*(n-1)-f.bit || b[0]!=f.id)return false;
        unsigned got=0;for(unsigned j=0;j<f.width;j++)got|=((b[1+(f.bit+j)/8]>>((f.bit+j)%8))&1u)<<j;
        return got==value;
    }
};
}
#endif
