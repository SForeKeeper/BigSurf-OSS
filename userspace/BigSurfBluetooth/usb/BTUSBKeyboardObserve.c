// SPDX-License-Identifier: BSD-3-Clause
#include "BTUSBKeyboardObserve.h"
#include <string.h>
static void emit(struct ko_observer *o, const char *kind, uint64_t ns, unsigned usage, int64_t value) {
    o->ops.emit(o->ctx, kind, ns, usage, value);
}
int ko_start(struct ko_observer *o, struct ko_ops ops, void *ctx, int ble, uint64_t device, uint64_t event) {
    memset(o, 0, sizeof(*o));
    o->ops = ops; o->ctx = ctx; o->ble = ble;
    /* No registry query, callback registration or open before this check. */
    if (!ops.access_granted(ctx)) { emit(o, "no-access", 0, 0, 0); return 0; }
    o->identity.device_id = device; o->identity.event_id = event;
    if (!device || !event || !ops.resolve(ctx, &o->identity)) {
        emit(o, "identity-unavailable", 0, 0, 0); return 0;
    }
    struct ko_identity *i = &o->identity;
    if (i->device_id != device || i->event_id != event || !i->event_is_descendant ||
        i->usage_page != 1 || i->usage != 6 ||
        (ble ? (i->vendor != 1118 || i->product != 3194 || !i->ble_transport) :
               (!i->wired_ancestor || i->ble_transport))) {
        emit(o, "identity-rejected", 0, 0, 0); return 0;
    }
    if (!ops.open(ctx)) { emit(o, "open-failed", 0, 0, 0); return 0; }
    o->opened = 1;
    ops.subscribe(ctx, o);
    o->ready = 1;
    emit(o, "ready", 0, 0, 0);
    return 1;
}
void ko_value_callback(struct ko_observer *o, const struct ko_value *v) {
    if (!o->ready || o->finished) return;
    if (!v->valid || o->removed || !v->time_ns || v->time_ns < o->last_ns || ++o->events > 4096) {
        o->gap = 1; emit(o, "gap", v->time_ns, 0, 0); return;
    }
    o->last_ns = v->time_ns;
    /* Keyboard page, non-reserved scalar usage. No text or consumer payload. */
    if (v->page != 7 || v->usage < 4 || v->usage >= 256) return;
    if (v->value != 0 && v->value != 1) { o->gap = 1; emit(o, "non-scalar", v->time_ns, v->usage, v->value); return; }
    if (v->value) {
        if (!o->held[v->usage]) {
            o->held[v->usage] = 1; ++o->held_count; o->saw_down = 1;
        }
        emit(o, "down", v->time_ns, v->usage, 1);
    } else {
        emit(o, "up", v->time_ns, v->usage, 0);
        if (o->held[v->usage]) {
            o->held[v->usage] = 0; --o->held_count; o->saw_up = 1;
            if (!o->held_count) emit(o, "derived-neutral", v->time_ns, 0, 0);
        }
    }
}
void ko_remove_callback(struct ko_observer *o) {
    if (!o->ready || o->finished) return;
    o->removed = 1;
    /* Preserve unresolved held keys; removal is never a synthetic key-up. */
    if (o->held_count || !o->saw_up) o->gap = 1;
    emit(o, "removed", o->last_ns, 0, o->held_count);
}
int ko_finish(struct ko_observer *o) {
    int ok = o->ready && o->saw_down && o->saw_up && !o->held_count && !o->gap;
    if (!o->finished) {
        o->finished = 1;
        if (o->opened) o->ops.close(o->ctx);
        emit(o, ok ? "observed-release" : "incomplete", o->last_ns, 0, o->held_count);
    }
    return ok;
}
