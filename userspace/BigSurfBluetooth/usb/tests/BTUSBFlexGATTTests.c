#include "../BTUSBFlexGATT.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define H(g, ...) do { const uint8_t p[] = {__VA_ARGS__}; btusb_flex_gatt_att(g,1,p,sizeof(p)); } while (0)
#define D(g, ...) do { const uint8_t p[] = {__VA_ARGS__}; btusb_flex_gatt_att(g,0,p,sizeof(p)); } while (0)
static struct btusb_flex_gatt_entry get(struct btusb_flex_gatt *g, uint16_t handle) {
    struct btusb_flex_gatt_entry e;
    assert(btusb_flex_gatt_lookup(g,handle,&e)); return e;
}
static void discover(struct btusb_flex_gatt *g) {
    /* GAP service, two HID service instances, and Generic Attribute service. */
    H(g,0x10,1,0,0xff,0xff,0,0x28);
    D(g,0x11,6, 1,0,0x0f,0,0,0x18, 0x10,0,0x2f,0,0x12,0x18,
      0x30,0,0x4f,0,0x12,0x18, 0x50,0,0x5f,0,1,0x18);
    H(g,8,1,0,0xff,0xff,3,0x28);
    D(g,9,7,
      2,0,2,3,0,4,0x2a,
      0x11,0,0x10,0x12,0,0x4d,0x2a,
      0x18,0,4,0x19,0,0x4c,0x2a,
      0x1b,0,6,0x1c,0,0x4e,0x2a,
      0x21,0,2,0x22,0,0x4d,0x2a,
      0x31,0,0x10,0x32,0,0x4d,0x2a,
      0x51,0,0x20,0x52,0,5,0x2a,
      0x54,0,2,0x55,0,0x2a,0x2b);
    H(g,8,0x55,0,0xff,0xff,3,0x28);
    D(g,1,8,0x55,0,0x0a);
    H(g,4,0x13,0,0x17,0);
    D(g,5,1,0x13,0,2,0x29,0x14,0,8,0x29);
    H(g,4,0x23,0,0x2f,0);
    D(g,5,1,0x23,0,8,0x29);
    H(g,4,0x33,0,0x4f,0);
    D(g,5,1,0x33,0,2,0x29,0x34,0,8,0x29);
}
static void refs(struct btusb_flex_gatt *g) {
    H(g,0x0a,0x14,0); D(g,0x0b,7,1);
    H(g,0x0a,0x23,0); D(g,0x0b,7,3);
    H(g,0x0a,0x34,0); D(g,0x0b,7,1);
}
static void mapping(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create(); assert(g);
    discover(g);
    assert(btusb_flex_gatt_count(g)==6);
    assert(!btusb_flex_gatt_take_update(g));
    struct btusb_flex_gatt_entry e=get(g,0x12);
    assert(e.service==0x10 && e.service_uuid==0x1812 && e.declaration==0x11 && e.uuid==0x2a4d);
    assert(e.cccd==0x13 && e.reference==0x14 && !e.report_known);
    H(g,0x0a,0x14,0); D(g,0x0b,7,1); assert(!btusb_flex_gatt_take_update(g));
    H(g,0x0a,0x23,0); D(g,0x0b,7,3); assert(!btusb_flex_gatt_take_update(g));
    H(g,0x0a,0x34,0); D(g,0x0b,7,1);
    assert(btusb_flex_gatt_take_update(g)); assert(!btusb_flex_gatt_take_update(g));
    e=get(g,0x14); assert(e.value==0x12 && e.report_id==7 && e.report_type==1 && e.report_known);
    e=get(g,0x23); assert(e.value==0x22 && e.report_id==7 && e.report_type==3 && !e.cccd);
    e=get(g,0x33); assert(e.value==0x32 && e.service==0x30 && e.report_id==7 && e.report_type==1);
    assert(get(g,0x19).uuid==0x2a4c); assert(get(g,0x1c).uuid==0x2a4e);
    /* Repeated discovery and identical reads do not emit duplicate maps. */
    discover(g); refs(g); assert(!btusb_flex_gatt_take_update(g));
    /* New Reference evidence, then a PPCP read each change the map once. */
    H(g,0x0a,0x14,0); D(g,0x0b,9,1);
    assert(get(g,0x12).report_id==9); assert(btusb_flex_gatt_take_update(g));
    H(g,0x0a,3,0); D(g,0x0b,6,0,12,0,0,0,200,0);
    e=get(g,3); assert(e.ppcp_known && e.interval_min==6 && e.interval_max==12 && !e.latency && e.supervision_timeout==200);
    assert(btusb_flex_gatt_take_update(g));
    H(g,0x0a,3,0); D(g,0x0b,6,0,12,0,0,0,200,0);
    assert(!btusb_flex_gatt_take_update(g));
    /* Stable iterator order does not depend on the order replies arrive. */
    uint16_t last=0;
    for(size_t i=0;i<btusb_flex_gatt_count(g);++i) {
        assert(btusb_flex_gatt_at(g,i,&e)); assert(e.declaration>last); last=e.declaration;
    }
    assert(!btusb_flex_gatt_at(g,99,&e));
    btusb_flex_gatt_destroy(g);
}
static void correlation(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create(); discover(g);
    /* Unsolicited, wrong-opcode and unrelated reads cannot assign IDs. */
    D(g,0x0b,8,1); assert(!get(g,0x12).report_known);
    H(g,0x0a,0x12,0); D(g,0x0b,8,1); assert(!get(g,0x12).report_known);
    H(g,0x0a,0x14,0); D(g,9,4,0x14,0,8,1); assert(!get(g,0x12).report_known);
    D(g,0x0b,8,1); assert(get(g,0x12).report_known);
    /* A write request supersedes a pending read, but a command/confirmation
     * and incoming notification can legally interleave with a read response. */
    H(g,0x0a,0x14,0); H(g,0x12,0x13,0,1,0); D(g,0x13); D(g,0x0b,9,1);
    assert(get(g,0x12).report_id==8);
    H(g,0x0a,0x14,0); H(g,0x52,0x19,0,1); H(g,0x1e); D(g,0x1b,0x12,0,9,1); D(g,0x0b,10,1);
    assert(get(g,0x12).report_id==10);
    H(g,0x0c,0x14,0,1,0); D(g,0x0d,11,1); assert(get(g,0x12).report_id==10);
    H(g,0x0c,0x14,0,0,0); D(g,0x0d,11,1); assert(get(g,0x12).report_id==11);
    H(g,0x0a,0x14,0); D(g,0x0b,12,0); assert(get(g,0x12).report_id==11);
    H(g,0x0a,0x14,0); D(g,0x0b,12,4); assert(get(g,0x12).report_id==11);
    H(g,0x0a,0x14,0); D(g,0x0b,12,1,0); assert(get(g,0x12).report_id==11);
    H(g,0x0a,0x14,0); D(g,1,0x0a,0x14,0,0x0a); D(g,0x0b,12,1);
    assert(get(g,0x12).report_id==11);
    H(g,8,0x14,0,0x14,0,4,0x2a); D(g,9,4,0x14,0,77,1);
    assert(get(g,0x12).report_id==11); /* requested UUID conflicts with known descriptor */
    /* Report Reference discovered/read in one Read By Type transaction. */
    H(g,8,0x23,0,0x34,0,8,0x29); D(g,9,4,0x23,0,6,2,0x34,0,6,3);
    assert(get(g,0x22).report_id==6 && get(g,0x22).report_type==2);
    assert(get(g,0x32).report_id==6 && get(g,0x32).report_type==3);
    /* Typed PPCP read is not enough to invent its characteristic/service. */
    H(g,8,1,0,0xff,0xff,4,0x2a); D(g,9,10,3,0,8,0,16,0,1,0,240,0);
    assert(get(g,3).ppcp_known && get(g,3).interval_max==16);
    btusb_flex_gatt_destroy(g);
}
static void ownership(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create();
    H(g,0x10,1,0,0xff,0xff,0,0x28); D(g,0x11,6,0x10,0,0x2f,0,0x12,0x18);
    H(g,8,0x10,0,0x2f,0,3,0x28); D(g,9,7,0x11,0,0x10,0x12,0,0x4d,0x2a);
    H(g,4,0x13,0,0x2f,0); D(g,5,1,0x13,0,2,0x29,0x14,0,8,0x29,0x1a,0,8,0x29);
    H(g,0x0a,0x14,0); D(g,0x0b,1,1);
    /* Without discovery coverage an unseen characteristic could own it. */
    assert(!get(g,0x12).reference && !get(g,0x12).report_known);
    H(g,8,0x12,0,0x2f,0,3,0x28); D(g,9,7,0x18,0,2,0x19,0,0x99,0x2a);
    assert(get(g,0x12).reference==0x14 && get(g,0x12).report_known);
    H(g,8,0x19,0,0x2f,0,3,0x28); D(g,1,8,0x19,0,0x0a);
    assert(get(g,0x12).reference==0x14); /* unrelated descriptor not stolen */
    struct btusb_flex_gatt_entry e; assert(!btusb_flex_gatt_lookup(g,0x1a,&e));
    assert(btusb_flex_gatt_take_update(g));
    /* Unrelated newly learned characteristics do not re-emit identical maps. */
    H(g,8,0x20,0,0x2f,0,3,0x28); D(g,9,7,0x21,0,2,0x22,0,0x98,0x2a);
    assert(!btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_destroy(g);
}
static void reconnect_invalidation(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create(); discover(g); refs(g);
    assert(btusb_flex_gatt_take_update(g));
    H(g,0x0a,0x14,0); btusb_flex_gatt_link(g,0xffff); btusb_flex_gatt_link(g,0x123);
    D(g,0x0b,99,1); assert(get(g,0x12).report_id==7); assert(!btusb_flex_gatt_take_update(g));
    /* Notification cannot masquerade as Service Changed; unknown indication
     * handle and malformed range cannot invalidate either. */
    D(g,0x1b,0x52,0,1,0,0xff,0xff); D(g,0x1d,0x12,0,1,0,0xff,0xff);
    D(g,0x1d,0x52,0,2,0,1,0); assert(btusb_flex_gatt_count(g)==6);
    D(g,0x1d,0x52,0,1,0,0xff,0xff); assert(!btusb_flex_gatt_count(g));
    assert(btusb_flex_gatt_take_update(g)); assert(!btusb_flex_gatt_take_update(g));
    discover(g); refs(g); assert(btusb_flex_gatt_take_update(g));
    /* Database Out Of Sync requires a corresponding outstanding request. */
    D(g,1,0x0a,0x14,0,0x12); assert(btusb_flex_gatt_count(g)==6);
    H(g,0x0a,0x14,0); D(g,1,0x0a,0x14,0,0x12); assert(!btusb_flex_gatt_count(g));
    assert(btusb_flex_gatt_take_update(g));
    discover(g); refs(g); assert(btusb_flex_gatt_take_update(g));
    H(g,0x0a,0x55,0); D(g,0x0b,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
    assert(btusb_flex_gatt_count(g)==6); assert(!btusb_flex_gatt_take_update(g));
    H(g,0x0a,0x55,0); D(g,0x0b,1,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
    assert(!btusb_flex_gatt_count(g)); assert(btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_reset(g); assert(!btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_destroy(g);
}
static void uuid128(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create();
    /* Bluetooth base UUID in ATT little-endian order. */
    H(g,0x10,1,0,0xff,0xff,0,0x28);
    D(g,0x11,20,0x10,0,0x2f,0,0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0,0x12,0x18,0,0);
    H(g,8,0x10,0,0x2f,0,3,0x28);
    D(g,9,21,0x11,0,0x10,0x12,0,0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0,0x4d,0x2a,0,0);
    H(g,8,0x12,0,0x2f,0,3,0x28); D(g,1,8,0x12,0,0x0a);
    H(g,4,0x13,0,0x2f,0);
    D(g,5,2,
      0x13,0,0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0,2,0x29,0,0,
      0x14,0,0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0,8,0x29,0,0);
    H(g,0x0a,0x14,0); D(g,0x0b,0,1);
    struct btusb_flex_gatt_entry e=get(g,0x12);
    assert(e.service_uuid==0x1812 && e.report_known && !e.report_id && e.report_type==1 && e.cccd==0x13);
    assert(btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_destroy(g);
}
static void typed_values(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create();
    H(g,8,1,0,0xff,0xff,4,0x2a); D(g,9,10,3,0,6,0,12,0,0,0,200,0);
    struct btusb_flex_gatt_entry e=get(g,3);
    assert(e.ppcp_known && e.interval_max==12 && !e.declaration && !e.service);
    assert(!btusb_flex_gatt_take_update(g));
    H(g,0x10,1,0,0xff,0xff,0,0x28); D(g,0x11,6,1,0,0x0f,0,0,0x18);
    assert(btusb_flex_gatt_take_update(g));
    H(g,8,1,0,0x0f,0,3,0x28); D(g,9,7,2,0,2,3,0,4,0x2a);
    assert(btusb_flex_gatt_count(g)==1);
    e=get(g,3); assert(e.declaration==2 && e.ppcp_known && e.interval_max==12);
    assert(btusb_flex_gatt_take_update(g));
    H(g,0x0a,3,0); D(g,0x0b,8,0,16,0,0,0,200,0);
    assert(get(g,3).interval_max==16);
    btusb_flex_gatt_destroy(g);
}
static void find_service(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create();
    H(g,6,1,0,0xff,0xff,0,0x28,0x12,0x18); D(g,7,0x10,0,0x2f,0);
    H(g,8,0x10,0,0x2f,0,3,0x28); D(g,9,7,0x11,0,4,0x12,0,0x4c,0x2a);
    assert(get(g,0x12).service_uuid==0x1812); assert(btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_destroy(g);
}
static void acl(struct btusb_flex_gatt *g,int host,unsigned pb,unsigned cid,const uint8_t *p,size_t n,unsigned total) {
    uint8_t packet[600]; size_t header=pb==1?4:8;
    packet[0]=0x23; packet[1]=(uint8_t)(1|(pb<<4)); packet[2]=(uint8_t)(n+header-4); packet[3]=(uint8_t)((n+header-4)>>8);
    if(pb!=1) {packet[4]=(uint8_t)total;packet[5]=(uint8_t)(total>>8);packet[6]=(uint8_t)cid;packet[7]=(uint8_t)(cid>>8);}
    memcpy(packet+header,p,n); btusb_flex_gatt_acl(g,host,packet,n+header);
}
static void raw_acl(struct btusb_flex_gatt *g, int host, unsigned pb, const uint8_t *p, size_t n) {
    uint8_t packet[600];
    packet[0]=0x23; packet[1]=(uint8_t)(1|(pb<<4)); packet[2]=(uint8_t)n; packet[3]=(uint8_t)(n>>8);
    memcpy(packet+4,p,n); btusb_flex_gatt_acl(g,host,packet,n+4);
}
static void fragmentation(void) {
    const uint8_t req[]={8,0x10,0,0x2f,0,3,0x28};
    const uint8_t response[]={9,7,0x11,0,4,0x12,0,0x4c,0x2a};
    /* All possible splits of both the request and response. */
    for(size_t h=0;h<sizeof(req);++h) for(size_t d=0;d<sizeof(response);++d) {
        struct btusb_flex_gatt *g=btusb_flex_gatt_create(); btusb_flex_gatt_link(g,0x123);
        acl(g,1,2,4,req,h,sizeof(req)); acl(g,1,1,4,req+h,sizeof(req)-h,0);
        acl(g,0,2,4,response,d,sizeof(response));
        assert(!btusb_flex_gatt_count(g));
        acl(g,0,1,4,response+d,sizeof(response)-d,0);
        assert(btusb_flex_gatt_count(g)==1); assert(get(g,0x12).uuid==0x2a4c);
        btusb_flex_gatt_destroy(g);
    }
    /* Include every split of the four-byte L2CAP header and both directions
     * in flight at once; their assembly buffers must remain independent. */
    const uint8_t hr[]={7,0,4,0,8,0x10,0,0x2f,0,3,0x28};
    const uint8_t dr[]={9,0,4,0,9,7,0x11,0,4,0x12,0,0x4c,0x2a};
    for(size_t h=0;h<sizeof(hr);++h) for(size_t d=0;d<sizeof(dr);++d) {
        struct btusb_flex_gatt *g=btusb_flex_gatt_create(); btusb_flex_gatt_link(g,0x123);
        raw_acl(g,1,0,hr,h); raw_acl(g,0,2,dr,d);
        raw_acl(g,1,1,hr+h,sizeof(hr)-h); raw_acl(g,0,1,dr+d,sizeof(dr)-d);
        assert(btusb_flex_gatt_count(g)==1);
        btusb_flex_gatt_destroy(g);
    }
    struct btusb_flex_gatt *g=btusb_flex_gatt_create(); btusb_flex_gatt_link(g,0x123);
    /* Wrong CID, orphan continuation and oversized ATT are discarded. */
    acl(g,1,2,5,req,sizeof(req),sizeof(req)); acl(g,0,2,4,response,sizeof(response),sizeof(response));
    assert(!btusb_flex_gatt_count(g));
    acl(g,1,1,4,req,sizeof(req),0); acl(g,0,2,4,response,sizeof(response),sizeof(response));
    assert(!btusb_flex_gatt_count(g));
    acl(g,1,2,4,req,2,518); acl(g,1,1,4,req+2,sizeof(req)-2,0);
    acl(g,0,2,4,response,sizeof(response),sizeof(response)); assert(!btusb_flex_gatt_count(g));
    /* A non-ATT start drops a stale fragmented ATT response. */
    acl(g,1,0,4,req,sizeof(req),sizeof(req)); acl(g,0,2,4,response,3,sizeof(response));
    acl(g,0,2,6,response,2,sizeof(response)); acl(g,0,1,4,response+3,sizeof(response)-3,0);
    assert(!btusb_flex_gatt_count(g));
    acl(g,1,0,4,req,sizeof(req),sizeof(req));
    acl(g,0,3,4,response,sizeof(response),sizeof(response)); assert(btusb_flex_gatt_count(g)==1);
    btusb_flex_gatt_destroy(g);
}
static void malformed_and_capacity(void) {
    struct btusb_flex_gatt *g=btusb_flex_gatt_create();
    /* No response is interpreted without the request's discovery type. */
    H(g,8,1,0,0xff,0xff,0x4d,0x2a); D(g,9,7,0x11,0,0x10,0x12,0,0x4d,0x2a);
    assert(btusb_flex_gatt_count(g)==1);
    assert(get(g,0x11).value==0x11 && !get(g,0x11).declaration && !get(g,0x11).report_known);
    btusb_flex_gatt_reset(g);
    H(g,8,1,0,0xff,0xff,3,0x28); D(g,9,7,0x11,0,0x10,0x12,0,0x4d,0x2a,0);
    assert(!btusb_flex_gatt_count(g));
    H(g,8,1,0,0xff,0xff,3,0x28); D(g,9,7,0x11,0,0x10,0x11,0,0x4d,0x2a);
    assert(!btusb_flex_gatt_count(g));
    H(g,8,0x20,0,0x2f,0,3,0x28); D(g,9,7,0x11,0,0x10,0x12,0,0x4d,0x2a);
    assert(!btusb_flex_gatt_count(g));
    /* Entire list validates before mutation, including a bad later entry. */
    H(g,8,1,0,0xff,0xff,3,0x28);
    D(g,9,7,0x11,0,0x10,0x12,0,0x4d,0x2a,0x10,0,0x10,0x13,0,0x4d,0x2a);
    assert(!btusb_flex_gatt_count(g));
    /* Repeated partial/malformed PDUs cannot exhaust or corrupt the map. */
    for(unsigned i=0;i<300;++i) {
        uint8_t req[]={8,1,0,0xff,0xff,3,0x28};
        unsigned decl=1+2*i;
        uint8_t res[]={9,7,(uint8_t)decl,(uint8_t)(decl>>8),4,(uint8_t)(decl+1),(uint8_t)((decl+1)>>8),0x4c,0x2a};
        btusb_flex_gatt_att(g,1,req,sizeof(req)); btusb_flex_gatt_att(g,0,res,sizeof(res));
    }
    assert(btusb_flex_gatt_count(g)==BTUSB_FLEX_GATT_MAX_ATTRIBUTES);
    assert(btusb_flex_gatt_overflowed(g)); assert(!btusb_flex_gatt_take_update(g));
    btusb_flex_gatt_reset(g); assert(!btusb_flex_gatt_overflowed(g)); assert(!btusb_flex_gatt_count(g));
    btusb_flex_gatt_destroy(g);
}
int main(void) {
    mapping(); correlation(); ownership(); reconnect_invalidation(); uuid128(); typed_values(); find_service(); fragmentation(); malformed_and_capacity();
    puts("BTUSBFlexGATTTests: mapping, correlated reads, ownership, reconnect/invalidation, UUIDs, ACL fragmentation, malformed/capacity passed");
    return 0;
}
