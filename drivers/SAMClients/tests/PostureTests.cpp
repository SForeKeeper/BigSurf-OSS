#include "../TelemetryCore.hpp"
#include <cassert>
#include <cstring>
#include <initializer_list>
using namespace BigSurfSAM;
struct Fake : Transport {
    unsigned sources=0, states=0;
    bool failState=false;
    uint8_t count=1;
    bool read(const Command &c,uint8_t *p,uint16_t cap,uint16_t &n) override {
        n=0;
        if(c.category!=0x26) return false;
        if(c.command==1) {
            ++sources; assert(cap==24); memset(p,0,cap);p[0]=count;n=24;return true;
        }
        ++states;
        if(failState)return false;
        assert(cap==4); memset(p,0,cap);p[0]=2;n=4;return true;
    }
};
int main() {
    uint8_t p[25]={1}; PostureSources out{};
    assert(!postureSources(p,24,out));
    assert(postureSources(p,24,out,true)&&out.count==1);
    for(unsigned n=0;n<8;n++)assert(!postureSources(p,n,out,true));
    assert(!postureSources(p,25,out,true));
    p[23]=1;out.count=99;assert(!postureSources(p,24,out,true)&&out.count==99);
    p[23]=0;p[0]=5;assert(!postureSources(p,24,out,true));p[0]=1;
    Fake f;PostureCache cache;
    for(unsigned i=0;i<100;i++)assert(collect(f,false,true,false,&cache).postureValid);
    assert(f.sources==1&&f.states==100);
    f.failState=true;assert(!collect(f,false,true,false,&cache).postureValid&&!cache.valid);
    f.failState=false;assert(collect(f,false,true,false,&cache).postureValid&&f.sources==2);
    cache.reset(3);assert(!cache.valid&&cache.epoch==3);
    assert(collect(f,false,true,false,&cache).postureValid&&f.sources==3);
    for(uint8_t count: {uint8_t(0),uint8_t(5)}) {
        cache.reset(4);f.count=count;
        assert(!collect(f,false,true,false,&cache).postureValid&&!cache.valid);
    }
    // surface_aggregator_tabletsw warns on several sources and uses the first.
    cache.reset(5);f.count=2;assert(collect(f,false,true,false,&cache).postureValid&&cache.valid);
}
