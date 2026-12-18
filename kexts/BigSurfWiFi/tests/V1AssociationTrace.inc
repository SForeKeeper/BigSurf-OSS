// SPDX-License-Identifier: BSD-3-Clause
// Drive the single-link command paths in order against one firmware generation,
// then reinitialize the interface through its production TOP reset entry.
int main(int argc,char **argv) {
    check(argc==2,"pinned c107 image required");
    Fixture f(true);auto &m=f.m;
    auto *file=std::fopen(argv[1],"rb");check(file,"open firmware image");
    std::fseek(file,0,SEEK_END);const auto length=std::ftell(file);std::rewind(file);
    auto &image=m.device.image.bytes;image.resize(length);
    check(std::fread(image.data(),1,length,file)==size_t(length),"read firmware image");std::fclose(file);
    be201::Image info;
    check(be201::inspect(image.data(),image.size(),info)==be201::Result::Valid,"validated c107 image");
    m.device.antenna=info.antenna;
    for(size_t pos=88;pos<image.size();) {
        const auto type=u32(image.data()+pos),len=u32(image.data()+pos+4);pos+=8;
        if(type==48)m.device.imageVersions={image.data()+pos,len/4};
        pos+=(size_t(len)+3)&~size_t(3);
    }
    check(m.supplicantChannel.bind(&m),"v1 owner bound");
    // The host supplies DMA memory and a doorbell. Read the TX command bytes
    // at that boundary after MldTxQueue::transmit builds the actual descriptor.
    m.device.kickTx=[&](unsigned queue,unsigned next) {
        auto &q=queue==m.management.queue?m.management:m.data;
        const auto slot=(next-1)&255;
        auto *packet=static_cast<uint8_t *>(q.packets.data())+slot*4096;
        const auto *tfd=static_cast<uint8_t *>(q.descriptors.data())+slot*256;
        size_t total=0;
        for(unsigned tb=0;tb<u16(tfd);++tb)total+=u16(tfd+2+tb*10);
        check(total>=4 && total<=4096 && packet[0]==0x1c,"TX command spans the submitted transfer buffers");
        m.device.recordCommand({packet[1],packet[0]},{packet+4,total-4},99);
        unsigned count=0;return q.ledger.reclaim(next,count);
    };
    m.device.profile.resize(24+4*18);auto *mcc=m.device.profile.data();
    put16(mcc+4,0x434e);put32(mcc+8,ht::RegulatoryAllow80);mcc[16]=4;put32(mcc+20,18);
    for(unsigned i=0;i<18;++i)put32(mcc+24+4*i,0x60f);
    const uint8_t first[]={2,10,11,12,13,14},second[]={2,10,11,12,13,15};
    auto observe=[&](const uint8_t *bssid,bool connected) {
        std::vector<uint8_t> beacon(36);
        beacon[0]=0x80;std::memset(beacon.data()+4,255,6);
        std::memcpy(beacon.data()+10,bssid,6);std::memcpy(beacon.data()+16,bssid,6);
        put16(beacon.data()+32,100);put16(beacon.data()+34,0x411);
        const uint8_t ies[]={0,2,'A','P',1,4,12,24,48,0xec};
        beacon.insert(beacon.end(),ies,ies+sizeof(ies));vhtBeacon(beacon,0);
        check(m.roamCandidates.observe({beacon.data(),beacon.size()},5180,36,40,1,hostClockMs,true,connected),
              "cache VHT80 BSSID");
    };
    auto join=[&](const uint8_t *bssid,bool reassociate) {
        BSSupplicantAuth auth={};auth.frequency=5180;auth.ssidLength=2;std::memcpy(auth.ssid,"AP",2);
        std::memcpy(auth.bssid,bssid,6);auth.length=30;auth.cookie=1;
        auth.frame[0]=0xb0;auth.frame[26]=1;std::memcpy(auth.frame+4,bssid,6);
        std::memcpy(auth.frame+10,m.radio.ic_myaddr,6);std::memcpy(auth.frame+16,bssid,6);
        check(m.authenticateSupplicant(auth)==Error::None,"v1 authentication of selected BSS");
        m.externalAuth.protectedSessionStarted();m.sessionEndNs=1;
        uint64_t cookie=0;
        check(m.transmitSupplicantAuth()==Error::None && m.externalAuth.complete(1,cookie),"authentication TX completed");
        BSSupplicantAssociate request={};request.cookie=2;request.listenInterval=10;request.frequency=5180;
        request.ssidLength=2;std::memcpy(request.ssid,"AP",2);std::memcpy(request.bssid,bssid,6);
        if(reassociate)request.flags=BS_SUPPLICANT_ASSOC_REASSOCIATE;
        request.security=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
        const uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0xc0,0};
        request.ieLength=sizeof(rsn);std::memcpy(request.ies,rsn,sizeof(rsn));
        check(m.associateSupplicant(request)==Error::None && m.externalAssociation.complete(1,cookie),"association TX completed");
        std::vector<uint8_t> reply(30);reply[0]=reassociate?0x30:0x10;
        std::memcpy(reply.data()+4,m.radio.ic_myaddr,6);std::memcpy(reply.data()+10,bssid,6);
        std::memcpy(reply.data()+16,bssid,6);put16(reply.data()+24,0x411);put16(reply.data()+28,reassociate?0xc234:0xc123);
        const uint8_t rates[]={1,4,12,24,48,0xec};reply.insert(reply.end(),rates,rates+sizeof(rates));vhtBeacon(reply,1);
        check(m.externalAssociation.response({reply.data(),reply.size()},5180,m.radio.ic_myaddr,&m,
              ItlMld::commitSupplicantAssociation)==SupplicantAssociation::Response::Associated,"commit association response");
        if(m.negotiation.chandef.width!=80)
            std::fprintf(stderr,"reassoc=%u control=%u width=%u caps=%x flags=%x sku=%x\n",
                reassociate,m.negotiation.chandef.control,m.negotiation.chandef.width,m.regulatoryWidths.capabilities,
                m.regulatoryWidths.flags[14],m.nvm.sku);
        check(m.negotiation.peer.vht && m.negotiation.chandef.width==80,"VHT80 negotiated");
    };
    std::puts("[association]");
    check(m.loadNvm()==Error::None && m.configureRuntime()==Error::None,"load NVM and create interface");
    observe(first,false);join(first,false);
    m.device.pumpNotification=[&] {
        if(!m.keyFence.pending())return;
        uint8_t marker[12]={};put32(marker,8);put32(marker+8,u32(m.keyFence.command().data+16));
        check(m.keyFence.complete({marker,sizeof(marker)}),"complete firmware RX fence");
    };
    auto install=[&](uint8_t index,uint8_t fill) {
        BSSupplicantKey key={};key.action=1;key.index=index;key.group=index!=0;
        if(key.group)std::memset(key.peer,0xff,6);else std::memcpy(key.peer,f.node.ni_bssid,6);
        std::memset(key.material,fill,16);
        check(m.keySupplicant(key)==Error::None,"install traffic key");
    };
    install(0,1);install(1,2);install(4,3);
    BSSupplicantPort port={};port.authorized=1;check(m.portSupplicant(port)==Error::None,"authorize port");
    std::puts("[rekey]");
    install(1,4);install(1,4);install(5,5);
    std::puts("[roam]");
    check(m.blockAck.reorder.start(0,3,0,64,0,100),"existing BA agreement");
    observe(second,true);
    BSSupplicantRoam roam={};roam.leave.flags=BS_SUPPLICANT_DEAUTH_ROAM;roam.leave.reason=1;
    std::memcpy(roam.leave.peer,first,6);std::memcpy(roam.bssid,second,6);
    roam.frequency=5180;roam.ssidLength=2;std::memcpy(roam.ssid,"AP",2);
    check(m.roamSupplicant(roam)==Error::None,"release original peer for cached target");
    join(second,true);
    while(m.supplicantChannel.queued())m.supplicantChannel.pop();
    std::puts("[top-reset]");
    check(executeItlMldTopReset(m,monotonicMilliseconds)==Error::None,"restore runtime after coordinated TOP reset");
    check(m.supplicantChannel.front() && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,
          "recovery epoch delivered to v1 owner");
}
