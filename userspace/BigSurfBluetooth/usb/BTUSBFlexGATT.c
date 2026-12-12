#include "BTUSBFlexGATT.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ATT Vol 3 Part F: one outstanding request on the fixed bearer. Discovery
 * responses have meaning only paired with the request that supplied the UUID.
 * HOGP 1.0 4.8/4.8.1: a Report Reference, not payload bytes or notify properties,
 * establishes the Report ID/type pair. Never infer a report ID from a handle.
 */
#define ATT_MAX 517
struct service { uint16_t start, end, uuid; };
struct attribute {
    uint16_t handle, uuid, value;
    uint8_t kind, properties, known, id, type;
    uint16_t ppcp[4];
};
struct request { uint8_t op; uint16_t start, end, type, handle, offset; };
struct assembly { uint16_t expected, have; uint8_t active, bytes[ATT_MAX + 4]; };
struct btusb_flex_gatt {
    struct service services[BTUSB_FLEX_GATT_MAX_SERVICES];
    struct attribute attrs[BTUSB_FLEX_GATT_MAX_ATTRIBUTES];
    unsigned services_count, attrs_count, overflow, dirty, invalidated;
    struct service coverage[BTUSB_FLEX_GATT_MAX_ATTRIBUTES];
    unsigned coverage_count;
    uint16_t link;
    uint8_t hash[16], hash_known;
    struct request request;
    struct assembly rx[2];
    struct btusb_flex_gatt_entry published[BTUSB_FLEX_GATT_MAX_ATTRIBUTES];
    size_t published_count;
};
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint16_t uuid16(const uint8_t *p, size_t n) {
    static const uint8_t base[12] = {0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0};
    if (n == 2) return u16(p);
    return n == 16 && !memcmp(p, base, 12) && !u16(p + 14) ? u16(p + 12) : 0;
}
static int target(uint16_t uuid) {
    return uuid == 0x2a4d || uuid == 0x2a4c || uuid == 0x2a4e || uuid == 0x2a04;
}
struct btusb_flex_gatt *btusb_flex_gatt_create(void) {
    struct btusb_flex_gatt *g = calloc(1, sizeof(*g));
    if (g) g->link = 0xffff;
    return g;
}
void btusb_flex_gatt_destroy(struct btusb_flex_gatt *g) { free(g); }
void btusb_flex_gatt_reset(struct btusb_flex_gatt *g) {
    if (g) { memset(g, 0, sizeof(*g)); g->link = 0xffff; }
}
void btusb_flex_gatt_link(struct btusb_flex_gatt *g, uint16_t handle) {
    if (!g) return;
    g->link = handle <= 0x0eff ? handle : 0xffff;
    memset(g->rx, 0, sizeof(g->rx));
    memset(&g->request, 0, sizeof(g->request));
}
static void invalidate(struct btusb_flex_gatt *g) {
    g->services_count = g->attrs_count = g->coverage_count = g->overflow = g->hash_known = 0;
    memset(&g->request, 0, sizeof(g->request));
    g->dirty = g->invalidated = 1;
}
static const struct service *service_for(const struct btusb_flex_gatt *g, uint16_t h) {
    const struct service *found = NULL;
    for (unsigned i = 0; i < g->services_count; ++i) {
        const struct service *s = &g->services[i];
        if (h >= s->start && h <= s->end) {
            if (found) return NULL; /* conflicting evidence: never choose one */
            found = s;
        }
    }
    return found;
}
static struct attribute *attr(struct btusb_flex_gatt *g, uint16_t h) {
    for (unsigned i = 0; i < g->attrs_count; ++i)
        if (g->attrs[i].handle == h) return &g->attrs[i];
    return NULL;
}
static int characteristic(const struct attribute *a) { return a->kind == 1 || a->kind == 3; }
static void put_attr(struct btusb_flex_gatt *g, const struct attribute *a) {
    struct attribute learned = *a;
    if (a->kind == 1)
        for (unsigned i = 0; i < g->attrs_count; ++i)
            if (g->attrs[i].kind == 3 && g->attrs[i].value == a->value) {
                /* Upgrade typed-value evidence to a real declaration. */
                if (g->attrs[i].uuid == a->uuid) {
                    learned.known = g->attrs[i].known;
                    memcpy(learned.ppcp, g->attrs[i].ppcp, sizeof(learned.ppcp));
                }
                g->attrs[i] = g->attrs[--g->attrs_count]; g->dirty = 1; break;
            }
    struct attribute *old = attr(g, a->handle);
    if (!old) {
        if (g->attrs_count == BTUSB_FLEX_GATT_MAX_ATTRIBUTES) { g->overflow = 1; return; }
        old = &g->attrs[g->attrs_count++];
        memset(old, 0, sizeof(*old));
    }
    struct attribute next = learned;
    /* Repeated discovery must not discard an already read descriptor/value. */
    if (old->kind == a->kind && old->uuid == a->uuid && old->value == a->value) {
        next.known = old->known; next.id = old->id; next.type = old->type;
        memcpy(next.ppcp, old->ppcp, sizeof(next.ppcp));
    }
    if (memcmp(old, &next, sizeof(next))) { *old = next; g->dirty = 1; }
}
static void put_service(struct btusb_flex_gatt *g, uint16_t start, uint16_t end, uint16_t uuid) {
    struct service next = {start, end, uuid};
    for (unsigned i = 0; i < g->services_count; ++i)
        if (g->services[i].start == start) {
            if (memcmp(&g->services[i], &next, sizeof(next))) { g->services[i] = next; g->dirty = 1; }
            return;
        }
    if (g->services_count == BTUSB_FLEX_GATT_MAX_SERVICES) { g->overflow = 1; return; }
    g->services[g->services_count++] = next; g->dirty = 1;
}
/* Successful characteristic discovery covers through its last returned
 * declaration; Attribute Not Found covers the requested tail. Until then an
 * undiscovered declaration could intervene, so do not attach its descriptors.
 */
static void cover(struct btusb_flex_gatt *g, uint16_t start, uint16_t end) {
    for (unsigned i = 0; i < g->coverage_count;) {
        struct service *s = &g->coverage[i];
        if ((unsigned)start <= (unsigned)s->end + 1 && (unsigned)s->start <= (unsigned)end + 1) {
            if (s->start < start) start = s->start;
            if (s->end > end) end = s->end;
            g->coverage[i] = g->coverage[--g->coverage_count]; i = 0;
        } else ++i;
    }
    if (g->coverage_count == BTUSB_FLEX_GATT_MAX_ATTRIBUTES) { g->overflow = 1; return; }
    g->coverage[g->coverage_count++] = (struct service){start,end,0}; g->dirty = 1;
}
static int covered(const struct btusb_flex_gatt *g, uint16_t start, uint16_t end) {
    for (unsigned i = 0; i < g->coverage_count; ++i)
        if (g->coverage[i].start <= start && g->coverage[i].end >= end) return 1;
    return 0;
}
/* Descriptor ownership is the immediately preceding characteristic declaration
 * in the same discovered service, never the nearest Report ID or notify value.
 * Keep all characteristic declarations (including non-HID/vendor UUIDs) as
 * boundaries so their descriptors cannot be attached to the previous report.
 */
static const struct attribute *owner(const struct btusb_flex_gatt *g, uint16_t h) {
    const struct service *s = service_for(g, h);
    const struct attribute *best = NULL;
    if (!s) return NULL;
    for (unsigned i = 0; i < g->attrs_count; ++i) {
        const struct attribute *a = &g->attrs[i];
        if (a->kind == 1 && a->handle >= s->start && a->handle < h &&
            (!best || a->handle > best->handle)) best = a;
    }
    return best && best->value < h && best->value <= s->end && covered(g, best->handle, h) ? best : NULL;
}
static void entry(const struct btusb_flex_gatt *g, const struct attribute *a,
                  struct btusb_flex_gatt_entry *e) {
    memset(e, 0, sizeof(*e));
    const struct service *s = service_for(g, a->handle);
    if (s && a->value <= s->end) { e->service = s->start; e->service_uuid = s->uuid; }
    e->declaration = a->kind == 1 ? a->handle : 0;
    e->value = a->value; e->uuid = a->uuid; e->properties = a->properties;
    if (a->uuid == 0x2a04 && a->known) {
        e->ppcp_known = 1; e->interval_min = a->ppcp[0]; e->interval_max = a->ppcp[1];
        e->latency = a->ppcp[2]; e->supervision_timeout = a->ppcp[3];
    }
    for (unsigned i = 0; i < g->attrs_count; ++i) {
        const struct attribute *d = &g->attrs[i];
        if (d->kind != 2 || owner(g, d->handle) != a) continue;
        if (d->uuid == 0x2902) e->cccd = d->handle;
        if (d->uuid == 0x2908) {
            /* Duplicate references in one characteristic are not a valid map. */
            if (e->reference) { e->reference = 0; e->report_known = 0; return; }
            e->reference = d->handle;
            if (d->known) { e->report_known = 1; e->report_id = d->id; e->report_type = d->type; }
        }
    }
}
size_t btusb_flex_gatt_count(const struct btusb_flex_gatt *g) {
    size_t n = 0;
    if (g) for (unsigned i = 0; i < g->attrs_count; ++i) n += characteristic(&g->attrs[i]) && target(g->attrs[i].uuid);
    return n;
}
int btusb_flex_gatt_at(const struct btusb_flex_gatt *g, size_t index, struct btusb_flex_gatt_entry *e) {
    if (!g || !e) return 0;
    /* Handle order, independent of discovery order, for deterministic output. */
    uint16_t after = 0;
    for (size_t n = 0; n <= index; ++n) {
        const struct attribute *best = NULL;
        for (unsigned i = 0; i < g->attrs_count; ++i) {
            const struct attribute *a = &g->attrs[i];
            if (characteristic(a) && target(a->uuid) && a->handle > after && (!best || a->handle < best->handle)) best = a;
        }
        if (!best) return 0;
        after = best->handle;
        if (n == index) { entry(g, best, e); return 1; }
    }
    return 0;
}
int btusb_flex_gatt_lookup(const struct btusb_flex_gatt *g, uint16_t h, struct btusb_flex_gatt_entry *e) {
    if (!g || !e || !h) return 0;
    const struct attribute *found = NULL;
    for (unsigned i = 0; i < g->attrs_count; ++i) {
        const struct attribute *a = &g->attrs[i];
        if (characteristic(a) && (a->value == h || a->handle == h)) { found = a; break; }
        if (a->kind == 2 && a->handle == h) { found = owner(g, h); break; }
    }
    if (!found || !target(found->uuid)) return 0;
    entry(g, found, e);
    return h == e->value || h == e->declaration || h == e->cccd || h == e->reference;
}
void btusb_flex_gatt_name(const struct btusb_flex_gatt *g, uint16_t h, char *out, size_t capacity) {
    struct btusb_flex_gatt_entry e;
    if (!out || !capacity) return;
    if (!btusb_flex_gatt_lookup(g, h, &e)) { (void)snprintf(out, capacity, "h%04x:unknown", h); return; }
    const char *kind = e.uuid == 0x2a4c ? "control-point" : e.uuid == 0x2a4e ? "protocol-mode" :
                       e.uuid == 0x2a04 ? "ppcp" : "report-unresolved";
    const char *role = h == e.cccd ? "/cccd" : h == e.reference ? "/reference" : h == e.declaration ? "/declaration" : "";
    if (e.uuid == 0x2a4d && e.report_known) {
        const char *type = e.report_type == 1 ? "input" : e.report_type == 2 ? "output" : "feature";
        (void)snprintf(out, capacity, "s%04x/v%04x:report-id%u-%s%s", e.service, e.value, e.report_id, type, role);
    } else (void)snprintf(out, capacity, "s%04x/v%04x:%s%s", e.service, e.value, kind, role);
}
int btusb_flex_gatt_overflowed(const struct btusb_flex_gatt *g) { return g && g->overflow; }
int btusb_flex_gatt_take_update(struct btusb_flex_gatt *g) {
    if (!g || !g->dirty) return 0;
    if (g->invalidated) { g->invalidated = g->dirty = 0; g->published_count = 0; return 1; }
    if (g->request.op || g->overflow || g->rx[0].active || g->rx[1].active) return 0;
    struct btusb_flex_gatt_entry e;
    size_t count = btusb_flex_gatt_count(g);
    if (!count) return 0;
    for (size_t i = 0; i < count; ++i) {
        (void)btusb_flex_gatt_at(g, i, &e);
        if (!e.service || (e.uuid == 0x2a4d && (!e.report_known || ((e.properties & 0x30) && !e.cccd)))) return 0;
    }
    int changed = count != g->published_count;
    for (size_t i = 0; i < count; ++i) {
        (void)btusb_flex_gatt_at(g, i, &e);
        if (i >= g->published_count || memcmp(&g->published[i], &e, sizeof(e))) changed = 1;
        g->published[i] = e;
    }
    g->published_count = count; g->dirty = 0;
    return changed;
}
/* Read values only with a known handle/UUID association. A random two-byte
 * Read Response is emphatically not evidence of a Report Reference. */
static void read_value(struct btusb_flex_gatt *g, uint16_t h, uint16_t requested_type,
                       const uint8_t *p, size_t n) {
    struct attribute *a = attr(g, h);
    if (!a && (requested_type == 0x2908 || requested_type == 0x2902)) {
        struct attribute next; memset(&next, 0, sizeof(next));
        next.handle = h; next.kind = 2; next.uuid = requested_type;
        put_attr(g, &next); a = attr(g, h);
    }
    uint16_t uuid = requested_type;
    if (a && a->kind == 2) uuid = a->uuid;
    for (unsigned i = 0; i < g->attrs_count; ++i)
        if (characteristic(&g->attrs[i]) && g->attrs[i].value == h) { a = &g->attrs[i]; uuid = a->uuid; break; }
    if (!a && target(requested_type)) {
        /* A typed read proves UUID and value handle even if bonded discovery
         * skipped the declaration. Do not invent its declaration/properties. */
        struct attribute next; memset(&next,0,sizeof(next));
        next.kind=3; next.handle=next.value=h; next.uuid=requested_type;
        put_attr(g,&next); a=attr(g,h);
    }
    if (requested_type && uuid != requested_type) return; /* conflicting cached topology */
    if (uuid == 0x2b2a && n == 16) {
        if (g->hash_known && memcmp(g->hash, p, 16)) invalidate(g);
        memcpy(g->hash, p, 16); g->hash_known = 1; return;
    }
    if (!a) return;
    if (uuid == 0x2908 && n == 2 && p[1] >= 1 && p[1] <= 3) {
        if (!a->known || a->id != p[0] || a->type != p[1]) {
            a->known = 1; a->id = p[0]; a->type = p[1]; g->dirty = 1;
        }
    } else if (uuid == 0x2a04 && n == 8 && characteristic(a)) {
        uint16_t values[4]; for (unsigned i = 0; i < 4; ++i) values[i] = u16(p + 2*i);
        if (!a->known || memcmp(a->ppcp, values, sizeof(values))) {
            a->known = 1; memcpy(a->ppcp, values, sizeof(values)); g->dirty = 1;
        }
    }
}
static int valid_list(const uint8_t *p, size_t n, size_t width, const struct request *r, int groups) {
    if (n < 2 + width || (n - 2) % width) return 0;
    unsigned previous = 0;
    for (size_t at = 2; at < n; at += width) {
        unsigned h = u16(p + at);
        if (!h || h <= previous || h < r->start || h > r->end) return 0;
        previous = h;
        if (groups && (u16(p + at + 2) < h || u16(p + at + 2) > r->end)) return 0;
    }
    return 1;
}
void btusb_flex_gatt_att(struct btusb_flex_gatt *g, int host, const uint8_t *p, size_t n) {
    if (!g || !p || !n || n > ATT_MAX) return;
    if (host) {
        struct request r; memset(&r, 0, sizeof(r)); r.op = p[0];
        switch (p[0]) {
        case 0x04: if (n != 5) goto bad_request; break;
        case 0x06: if (n != 9 || u16(p + 5) != 0x2800) goto bad_request; r.type = u16(p + 7); break;
        case 0x08: case 0x10:
            if (n != 7 && n != 21) goto bad_request;
            r.type = uuid16(p + 5, n - 5); break;
        case 0x0a: if (n != 3) goto bad_request; r.handle = u16(p + 1); g->request = r; return;
        case 0x0c: if (n != 5) goto bad_request; r.handle = u16(p + 1); r.offset = u16(p + 3); g->request = r; return;
        default:
            /* Writes/MTU/unsupported read requests still consume a response;
             * do not leave a previous typed read pending across them. Commands,
             * confirmations and notifications do not consume request state. */
            if (!(p[0] & 0x40) && p[0] != 0x1e && !(p[0] & 1)) memset(&g->request, 0, sizeof(g->request));
            return;
        }
        r.start = u16(p + 1); r.end = u16(p + 3);
        if (!r.start || r.start > r.end) goto bad_request;
        g->request = r; return;
    bad_request:
        memset(&g->request, 0, sizeof(g->request)); return;
    }
    /* Service Changed: only a discovered 0x2A05 value can invalidate the DB.
     * Whole-map invalidation is conservative and avoids stale ownership when
     * changed service boundaries straddle the indicated handle range. */
    if ((p[0] == 0x1d || p[0] == 0x1b) && n >= 3) {
        if (p[0] == 0x1d && n == 7 && u16(p + 3) && u16(p + 3) <= u16(p + 5))
            for (unsigned i = 0; i < g->attrs_count; ++i)
                if (g->attrs[i].kind == 1 && g->attrs[i].uuid == 0x2a05 && g->attrs[i].value == u16(p + 1)) {
                    invalidate(g); break;
                }
        return;
    }
    struct request r = g->request;
    if (p[0] == 0x01) {
        if (n == 5 && r.op && p[1] == r.op) {
            memset(&g->request, 0, sizeof(g->request));
            if (p[4] == 0x12) invalidate(g); /* Database Out Of Sync */
            else if (p[4] == 0x0a && r.op == 0x08 && r.type == 0x2803 && u16(p+2) == r.start)
                cover(g, r.start, r.end);
        }
        return;
    }
    if (!r.op || p[0] != r.op + 1) return;
    memset(&g->request, 0, sizeof(g->request));
    if (r.op == 0x0a || r.op == 0x0c) {
        if (!r.offset) read_value(g, r.handle, 0, p + 1, n - 1);
        return;
    }
    if (r.op == 0x06) {
        if (n < 5 || (n - 1) % 4) return;
        unsigned last = 0;
        for (size_t at = 1; at < n; at += 4) {
            unsigned start = u16(p + at), end = u16(p + at + 2);
            if (start < r.start || start <= last || end < start || end > r.end) return;
            last = end;
        }
        for (size_t at = 1; at < n; at += 4) put_service(g, u16(p + at), u16(p + at + 2), r.type);
        return;
    }
    if (n < 2) return;
    unsigned width = p[1];
    if (r.op == 0x10 && (r.type == 0x2800 || r.type == 0x2801)) {
        if ((width != 6 && width != 20) || !valid_list(p,n,width,&r,1)) return;
        for (size_t at = 2; at < n; at += width)
            put_service(g,u16(p+at),u16(p+at+2),uuid16(p+at+4,width-4));
    } else if (r.op == 0x04) {
        width = p[1] == 1 ? 4 : p[1] == 2 ? 18 : 0;
        if (!width || !valid_list(p,n,width,&r,0)) return;
        for (size_t at = 2; at < n; at += width) {
            uint16_t uuid = uuid16(p+at+2,width-2);
            if (uuid != 0x2902 && uuid != 0x2908) continue;
            struct attribute a; memset(&a,0,sizeof(a)); a.kind=2; a.handle=u16(p+at); a.uuid=uuid;
            put_attr(g,&a);
        }
    } else if (r.op == 0x08 && r.type == 0x2803) {
        if ((width != 7 && width != 21) || !valid_list(p,n,width,&r,0)) return;
        for (size_t at = 2; at < n; at += width) {
            unsigned value = u16(p+at+3), decl = u16(p+at);
            if (value <= decl || (at+width < n && value >= u16(p+at+width))) return;
        }
        for (size_t at = 2; at < n; at += width) {
            struct attribute a; memset(&a,0,sizeof(a)); a.kind=1; a.handle=u16(p+at);
            a.properties=p[at+2]; a.value=u16(p+at+3); a.uuid=uuid16(p+at+5,width-5); put_attr(g,&a);
        }
        cover(g, r.start, u16(p+n-width));
    } else if (r.op == 0x08) {
        if (width < 3 || !valid_list(p,n,width,&r,0)) return;
        for (size_t at = 2; at < n; at += width) read_value(g,u16(p+at),r.type,p+at+2,width-2);
    }
}
void btusb_flex_gatt_acl(struct btusb_flex_gatt *g, int host, const uint8_t *p, size_t n) {
    if (!g || !p || n < 4 || (u16(p) & 0xfff) != g->link) return;
    struct assembly *a = &g->rx[host != 0];
    if (u16(p+2) != n-4 || (u16(p) & 0xc000)) goto broken;
    unsigned pb = (u16(p) >> 12) & 3;
    if (pb != 1) {
        if (a->active) memset(&g->request,0,sizeof(g->request));
        memset(a,0,sizeof(*a)); a->active=1;
    } else if (!a->active) goto broken;
    if (n-4 > sizeof(a->bytes)-a->have) goto broken;
    memcpy(a->bytes+a->have,p+4,n-4); a->have += (uint16_t)(n-4);
    /* Linux l2cap_recv_acldata also permits splitting the L2CAP length/header.
     * Until four header bytes arrive, no CID or ATT opcode has been inferred. */
    if (a->have < 4) { if (pb == 3) goto broken; return; }
    if (u16(a->bytes+2) != 4) { memset(a,0,sizeof(*a)); return; }
    unsigned expected=u16(a->bytes);
    if (!expected || expected > ATT_MAX) goto broken;
    a->expected=(uint16_t)(expected+4);
    if (a->have > a->expected || (pb == 3 && a->have != a->expected)) goto broken;
    if (a->have == a->expected) {
        unsigned length=a->expected-4;
        a->active=0; a->expected=a->have=0;
        btusb_flex_gatt_att(g,host,a->bytes+4,length);
    }
    return;
broken:
    memset(a,0,sizeof(*a));
    memset(&g->request,0,sizeof(g->request));
}
