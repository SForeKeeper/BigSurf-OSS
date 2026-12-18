/* SPDX-License-Identifier: BSD-3-Clause */
/* Identity adapter for the driver's complete EAPOL control-port transport.
 * Upstream always constructs an l2 object when reading the interface address,
 * including when control-port RX/TX bypasses raw sockets. Never silently fall
 * back to a raw packet path or report a frame sent without transmitting it. */
#include "utils/includes.h"
#include "utils/common.h"
#include "l2_packet.h"

struct l2_packet_data {u8 address[ETH_ALEN];};
struct l2_packet_data *l2_packet_init(const char *ifname,const u8 *own_addr,unsigned short protocol,
    void (*rx_callback)(void *,const u8 *,const u8 *,size_t),void *rx_context,int l2_hdr) {
    (void)rx_context;
    if(!ifname || !*ifname || !own_addr || is_zero_ether_addr(own_addr) ||
       is_multicast_ether_addr(own_addr) || protocol!=0x888e || rx_callback || l2_hdr)return NULL;
    struct l2_packet_data *l2=os_zalloc(sizeof(*l2));
    if(l2)os_memcpy(l2->address,own_addr,ETH_ALEN);return l2;
}
struct l2_packet_data *l2_packet_init_bridge(const char *bridge,const char *ifname,const u8 *own_addr,
    unsigned short protocol,void (*rx_callback)(void *,const u8 *,const u8 *,size_t),void *rx_context,int l2_hdr) {
    (void)bridge;(void)ifname;(void)own_addr;(void)protocol;(void)rx_callback;(void)rx_context;(void)l2_hdr;
    return NULL;
}
void l2_packet_deinit(struct l2_packet_data *l2){os_free(l2);}
int l2_packet_get_own_addr(struct l2_packet_data *l2,u8 *address) {
    if(!l2 || !address)return -1;os_memcpy(address,l2->address,ETH_ALEN);return 0;
}
int l2_packet_send(struct l2_packet_data *l2,const u8 *destination,u16 protocol,const u8 *buffer,size_t length) {
    (void)l2;(void)destination;(void)protocol;(void)buffer;(void)length;return -1;
}
int l2_packet_get_ip_addr(struct l2_packet_data *l2,char *buffer,size_t length) {
    (void)l2;(void)buffer;(void)length;return -1;
}
void l2_packet_notify_auth_start(struct l2_packet_data *l2){(void)l2;}
int l2_packet_set_packet_filter(struct l2_packet_data *l2,enum l2_packet_filter_type type) {
    // No RX socket exists; the driver validates EAPOL source and destination.
    return l2 && type==L2_PACKET_FILTER_PKTTYPE?0:-1;
}
