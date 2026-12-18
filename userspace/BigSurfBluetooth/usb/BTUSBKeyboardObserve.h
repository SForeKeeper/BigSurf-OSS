// SPDX-License-Identifier: BSD-3-Clause
#ifndef BTUSB_KEYBOARD_OBSERVE_H
#define BTUSB_KEYBOARD_OBSERVE_H
#include <stdint.h>
#include <stddef.h>
/* One invocation observes exactly one explicitly selected losing keyboard.
 * The winning keyboard is outside this window's observation scope. */
struct ko_identity {
    uint64_t device_id, event_id;
    unsigned vendor, product, usage_page, usage;
    int wired_ancestor, ble_transport, event_is_descendant;
};
struct ko_value { uint64_t time_ns; unsigned page, usage; int64_t value; int valid; };
struct ko_observer;
struct ko_ops {
    int (*access_granted)(void *);
    int (*resolve)(void *, struct ko_identity *);
    int (*open)(void *); /* non-seizing only */
    void (*subscribe)(void *, struct ko_observer *);
    void (*close)(void *);
    void (*emit)(void *, const char *, uint64_t, unsigned, int64_t);
};
struct ko_observer {
    struct ko_ops ops;
    void *ctx;
    int ble, opened, ready, gap, removed, saw_down, saw_up, finished;
    unsigned held_count, events;
    uint64_t last_ns;
    unsigned char held[256];
    struct ko_identity identity;
};
int ko_start(struct ko_observer *, struct ko_ops, void *, int ble, uint64_t device, uint64_t event);
void ko_value_callback(struct ko_observer *, const struct ko_value *);
void ko_remove_callback(struct ko_observer *);
int ko_finish(struct ko_observer *);
#endif
