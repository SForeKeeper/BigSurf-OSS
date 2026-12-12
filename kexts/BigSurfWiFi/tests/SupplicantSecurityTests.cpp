// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantSecurity.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static const uint8_t peer[]={2,3,4,5,6,7};
struct Fixture {
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};SupplicantSecurity security;std::vector<unsigned> calls;
    Error beforeResult=Error::None,afterResult=Error::None,sendResult=Error::None;
    static Error before(void *context) {
        auto &f=*static_cast<Fixture *>(context);f.calls.push_back(10);
        check(!f.security.authorized(f.keys),"data closed during TX drain");return f.beforeResult;
    }
    static Error after(void *context) {
        auto &f=*static_cast<Fixture *>(context);f.calls.push_back(20);
        check(!f.security.authorized(f.keys),"data closed until RX key fence consumed");return f.afterResult;
    }
    static Error send(void *context,const wire::SecurityKey &command) {
        auto &f=*static_cast<Fixture *>(context);f.calls.push_back(command.action);
        check(!f.security.authorized(f.keys),"data closed during SEC_KEY command");return f.sendResult;
    }
    Error change(const BSSupplicantKey &request){return security.key(request,keys,this,send,before,after);}
};
static BSSupplicantKey key(bool group=false,unsigned id=0) {
    BSSupplicantKey request={};request.action=1;request.group=group;request.index=id;
    std::memcpy(request.peer,peer,6);if(group)std::memset(request.peer,255,6);
    for(unsigned i=0;i<16;++i)request.material[i]=i+1;
    return request;
}
int main() {
    Fixture f;auto ptk=key(),gtk=key(true,1),remove=ptk;remove.action=0;std::memset(remove.material,0,16);
    check(f.security.port(0,f.keys)==Error::None && !f.security.authorized(f.keys),"deauthorize before association is idempotent");
    check(f.security.port(1,f.keys)==Error::NotReady && !f.security.authorized(f.keys),"cannot authorize without association");
    check(f.change(ptk)==Error::NotReady && f.calls.empty(),"no install before association");
    check(f.change(remove)==Error::None && f.calls.empty(),"clear never-installed key before association");
    f.security.associate(peer,true);
    check(f.security.port(1,f.keys)==Error::None && !f.security.authorized(f.keys),"RSN port intent before keys opens no data");
    check(f.change(ptk)==Error::None && f.keys.active(0,false),"actual production PTK installed");
    check(f.calls==std::vector<unsigned>({10,1,20}),"TX drain then SEC_KEY then RX fence");
    check(f.security.port(1,f.keys)==Error::None && !f.security.authorized(f.keys),"PTK alone cannot authorize CCMP group profile");
    check(f.change(gtk)==Error::None && f.security.port(1,f.keys)==Error::None && f.security.authorized(f.keys),"PTK GTK and explicit authorization open data");
    f.calls.clear();check(f.change(ptk)==Error::None && f.calls.empty() && f.security.authorized(f.keys),"duplicate key preserves PN and authorized port without firmware reset");
    ptk.material[0]=99;
    check(f.change(ptk)==Error::None && f.calls==std::vector<unsigned>({10,3,1,20}) && f.security.authorized(f.keys),"rekey drains old TX removes/adds then fences old RX before resuming");
    f.calls.clear();check(f.security.port(0,f.keys)==Error::None && !f.security.authorized(f.keys),"supplicant revokes port");
    check(f.security.port(1,f.keys)==Error::None,"same acknowledged keys can reauthorize");
    check(f.change(remove)==Error::None && !f.security.authorized(f.keys),"PTK removal revokes authorization");
    check(f.change(ptk)==Error::Invalid && f.keys.faulted(),"removed identical PTK cannot reset replay state");
    Fixture open;open.security.associate(peer,false);
    check(open.security.port(1,open.keys)==Error::None && open.security.authorized(open.keys),"open BSS still requires explicit authorization");
    check(open.change(key())==Error::NotReady,"traffic key cannot be installed on open profile");
    open.security.reset();check(!open.security.authorized(open.keys),"disconnect destroys port grant");
    for(unsigned fault=0;fault<3;++fault) {
        Fixture bad;bad.security.associate(peer,true);
        if(fault==0)bad.beforeResult=Error::Timeout;
        if(fault==1)bad.sendResult=Error::Firmware;
        if(fault==2)bad.afterResult=Error::Timeout;
        check(bad.change(key())!=Error::None && bad.keys.faulted() && !bad.security.authorized(bad.keys),"any ambiguous mutation boundary faults security");
        const auto calls=bad.calls.size();check(bad.change(key(true))==Error::NotReady && bad.calls.size()==calls,"no mutations after fault");
    }
    Fixture invalid;invalid.security.associate(peer,true);
    auto r=key();r.index=1;check(invalid.change(r)==Error::Invalid,"extended pairwise ID unsupported");
    r=key();r.group=2;check(invalid.change(r)==Error::Invalid,"group flag bounded");
    r=key();r.action=2;check(invalid.change(r)==Error::Invalid,"action bounded");
    r=key();r.receivePn=CcmpKeys::MaxPn+1;check(invalid.change(r)==Error::Invalid,"RSC bounded to 48 bits");
    r=key();r.peer[0]^=2;check(invalid.change(r)==Error::Invalid,"PTK cannot target another BSSID");
    r=key(true);r.peer[0]=2;check(invalid.change(r)==Error::Invalid,"group request requires broadcast identity");
    r=key();r.reserved=1;check(invalid.change(r)==Error::Invalid,"reserved key fields rejected");
    r=remove;r.material[5]=1;check(invalid.change(r)==Error::Invalid,"delete cannot smuggle key material");
    r=remove;r.receivePn=1;check(invalid.change(r)==Error::Invalid,"delete cannot carry RSC");
    check(invalid.calls.empty(),"invalid key requests do not reach firmware or boundaries");
    check(invalid.security.port(2,invalid.keys)==Error::Invalid,"authorization boolean bounded");
    IntegrityKeys integrity;Fixture pmf;pmf.security.associate(peer,true,&integrity);
    check(pmf.security.managementProtected() && pmf.change(key())==Error::None && pmf.keys.managementKey(),
          "PMF association marks acknowledged PTK for protected management");
    check(pmf.change(key(true,1))==Error::None && pmf.security.port(1,pmf.keys)==Error::None &&
          !pmf.security.authorized(pmf.keys),"PMF port requires IGTK in addition to PTK and GTK");
    auto igtk=key(true,4);
    check(pmf.change(igtk)==Error::None && integrity.active(4) && pmf.security.port(1,pmf.keys)==Error::None &&
          pmf.security.authorized(pmf.keys),"IGTK acknowledgement and fence permit explicit PMF authorization");
    pmf.calls.clear();check(pmf.change(igtk)==Error::None && pmf.calls.empty(),"duplicate IGTK never repeats mutation boundaries");
    igtk.index=5;igtk.material[0]^=1;
    check(pmf.change(igtk)==Error::None && pmf.calls==std::vector<unsigned>({10,3,1,20}) &&
          integrity.active(5) && !integrity.active(4) && pmf.security.authorized(pmf.keys),"IGTK rotation fenced and authorized grant preserved");
    auto removeIgtk=igtk;removeIgtk.action=0;std::memset(removeIgtk.material,0,16);
    check(pmf.change(removeIgtk)==Error::None && !pmf.security.authorized(pmf.keys),"removing last IGTK closes PMF port");
    Fixture noPmf;noPmf.security.associate(peer,true);
    check(noPmf.change(key(true,4))==Error::NotReady && noPmf.calls.empty(),"IGTK cannot be installed without negotiated PMF");
    for(unsigned fault=0;fault<3;++fault) {
        IntegrityKeys badIntegrity;Fixture bad;bad.security.associate(peer,true,&badIntegrity);
        if(fault==0)bad.beforeResult=Error::Timeout;
        if(fault==1)bad.sendResult=Error::Firmware;
        if(fault==2)bad.afterResult=Error::Timeout;
        check(bad.change(key(true,4))!=Error::None && bad.keys.faulted() && badIntegrity.faulted() &&
              !bad.security.authorized(bad.keys),"IGTK firmware or boundary ambiguity closes both key owners");
    }
    RxKeyFence fence;check(fence.begin() && fence.pending(),"RX fence starts");const auto cmd=fence.command();
    const uint8_t literal[]={0,0,0,0,1,0,0,0,8,0,0,0,0,0,0,0,1,0,0,0};
    check(cmd.size==sizeof(literal) && !std::memcmp(cmd.data,literal,sizeof(literal)),"Linux RXQ sync v1 flags mask count opaque cookie literal");
    check(!fence.begin(),"only one RX fence in flight");
    uint8_t notification[]={8,0,0,0,0,0,0,0,1,0,0,0};
    for(unsigned size=0;size<12;++size)check(!fence.complete({notification,size}) && fence.pending(),"truncated sync notification never releases data");
    notification[8]=2;check(!fence.complete({notification,12}),"unrelated cookie rejected");notification[8]=1;
    notification[4]=1;check(!fence.complete({notification,12}),"wrong opaque payload type rejected");notification[4]=0;
    notification[0]=4;check(!fence.complete({notification,12}),"echo count mismatch rejected");notification[0]=8;
    check(fence.complete({notification,12}) && !fence.pending(),"exact marker releases RX fence");
    check(!fence.complete({notification,12}),"duplicate marker rejected");
    check(fence.begin() && !fence.complete({notification,12}),"old marker cannot satisfy next key transition");notification[8]=2;
    unsigned sleeps=0,pumps=0;
    check(drainBoundary([&](){return fence.pending();},[&](){++pumps;if(pumps==2)fence.complete({notification,12});return true;},[](){return true;},[&](){++sleeps;})==Error::None && sleeps==1,"RX fence waits through real marker callback");
    check(drainBoundary([](){return false;},[](){return true;},[](){return false;},[](){})==Error::NotReady,"reset cannot make an empty queue appear successful");
    sleeps=0;check(drainBoundary([](){return true;},[](){return true;},[](){return true;},[&](){++sleeps;},3)==Error::Timeout && sleeps==3,"TX/RX barriers bounded on missing completion");
    std::printf("PASS SupplicantSecurityTests checks=%u\n",checks);
}
