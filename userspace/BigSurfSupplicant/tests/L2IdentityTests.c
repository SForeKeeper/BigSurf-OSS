/* SPDX-License-Identifier: BSD-3-Clause */
#include "utils/includes.h"
#include "utils/common.h"
#include "l2_packet/l2_packet.h"
static unsigned checks;
static void check(int ok,const char *label){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",label);exit(1);}}
void *os_zalloc(size_t size){return calloc(1,size);}
static void receive(void *ctx,const u8 *src,const u8 *data,size_t len){(void)ctx;(void)src;(void)data;(void)len;}
int main(void) {
    u8 own[]={2,3,4,5,6,7},out[6],zero[6]={0},multi[]={1,3,4,5,6,7};
    struct l2_packet_data *l2=l2_packet_init("en7",own,0x888e,NULL,NULL,0);
    check(l2!=NULL,"control-port identity initializes");
    own[5]=9;
    check(l2_packet_get_own_addr(l2,out)==0 && !memcmp(out,"\2\3\4\5\6\7",6),"copied driver MAC survives caller mutation");
    check(l2_packet_get_own_addr(NULL,out)<0 && l2_packet_get_own_addr(l2,NULL)<0,"invalid identity destination rejected");
    check(l2_packet_send(l2,out,0x888e,(const u8 *)"test",4)<0,"no false-success raw transmission");
    check(l2_packet_set_packet_filter(l2,L2_PACKET_FILTER_PKTTYPE)==0,"control-port transport needs no raw socket filter");
    check(!l2_packet_init("en7",own,0x888e,receive,NULL,0),"unsupported raw RX must fail initialization");
    check(!l2_packet_init("en7",zero,0x888e,NULL,NULL,0),"zero address rejected");
    check(!l2_packet_init("en7",multi,0x888e,NULL,NULL,0),"multicast address rejected");
    check(!l2_packet_init("en7",NULL,0x888e,NULL,NULL,0),"missing address rejected");
    check(!l2_packet_init("en7",own,0x0800,NULL,NULL,0),"other protocol rejected");
    check(!l2_packet_init("en7",own,0x888e,NULL,NULL,1),"raw Ethernet headers unsupported");
    check(!l2_packet_init("",own,0x888e,NULL,NULL,0),"missing interface rejected");
    check(!l2_packet_init_bridge("bridge0","en7",own,0x888e,NULL,NULL,0),"unsupported bridge rejected");
    l2_packet_deinit(l2);l2_packet_deinit(NULL);
    printf("PASS L2IdentityTests checks=%u\n",checks);return 0;
}
