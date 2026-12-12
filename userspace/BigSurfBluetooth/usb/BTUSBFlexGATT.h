#ifndef BTUSB_FLEX_GATT_H
#define BTUSB_FLEX_GATT_H
#include <stddef.h>
#include <stdint.h>

/* Passive fixed-bearer ATT observer. No file, controller or host I/O.
 * One instance per peer identity, owned/serialized by the existing Flex loop.
 * Keep it across same-peer reconnects; destroy/reset for a different peer.
 * Capacity exhaustion leaves an explicitly incomplete map (never guesses).
 */
#define BTUSB_FLEX_GATT_MAX_ATTRIBUTES 128
#define BTUSB_FLEX_GATT_MAX_SERVICES 32
#define BTUSB_FLEX_GATT_NAME_SIZE 80
struct btusb_flex_gatt;
struct btusb_flex_gatt_entry {
    uint16_t service, service_uuid, declaration, value, uuid, cccd, reference;
    uint8_t properties, report_known, report_id, report_type, ppcp_known;
    uint16_t interval_min, interval_max, latency, supervision_timeout;
};
struct btusb_flex_gatt *btusb_flex_gatt_create(void);
void btusb_flex_gatt_destroy(struct btusb_flex_gatt *g);
/* Reset all learned evidence, e.g. on unpair/peer change. */
void btusb_flex_gatt_reset(struct btusb_flex_gatt *g);
/* Drops transport/request state only. handle is HCI connection handle (zero
 * is valid), or 0xffff on disconnect. Call on every connection transition. */
void btusb_flex_gatt_link(struct btusb_flex_gatt *g, uint16_t handle);
/* Full HCI ACL packet without H4 byte. host=1 is host->controller.
 * Handles only fixed ATT CID4; fragmented PDUs are decoded only when complete.
 * EATT is deliberately not inferred from arbitrary dynamic CIDs. */
void btusb_flex_gatt_acl(struct btusb_flex_gatt *g, int host, const uint8_t *packet, size_t length);
/* Complete ATT PDU entry point; useful when caller already reassembled CID4. */
void btusb_flex_gatt_att(struct btusb_flex_gatt *g, int host, const uint8_t *pdu, size_t length);
/* Lookup characteristic by value, declaration, CCCD or Report Reference.
 * service=0/declaration=0/report_known=0 mean absent evidence, not a default
 * identity. A typed read may prove UUID/value without discovering declaration. */
int btusb_flex_gatt_lookup(const struct btusb_flex_gatt *g, uint16_t handle,
                           struct btusb_flex_gatt_entry *entry);
size_t btusb_flex_gatt_count(const struct btusb_flex_gatt *g);
int btusb_flex_gatt_at(const struct btusb_flex_gatt *g, size_t index, struct btusb_flex_gatt_entry *entry);
void btusb_flex_gatt_name(const struct btusb_flex_gatt *g, uint16_t handle, char *out, size_t capacity);
/* Consume one map-change event after all observed Report characteristics have
 * service, Reference value and (if notifying/indicating) CCCD evidence, with no
 * ATT request in flight. Duplicate discovery gives no new event. An invalidated
 * map emits once even though empty. Partial maps remain available to lookup.
 * Call after feeding each packet, then enumerate with count/at for one map line.
 * Completeness means observed reports only, never an assertion of full DB scan.
 */
int btusb_flex_gatt_take_update(struct btusb_flex_gatt *g);
int btusb_flex_gatt_overflowed(const struct btusb_flex_gatt *g);
#endif
