// SPDX-License-Identifier: GPL-2.0-or-later
// Automatic Surface Flex Keyboard pairing inside bigsurf-btusb: IOHIDManager
// matching/removal callbacks for 045E:0C8F ("Surface Flex Pairing", published
// by TypeCoverHID while the Flex is attached) run on a private serial HID
// queue. On each attach it reads capability 0x70, writes the controller's
// public address (learned by the core from Read BD_ADDR) to feature 0x56,
// waits for input 0x6E, decides with BTUSBFlexWatch, and when pairing:
// draws a TK, arms the core in process, writes output 0x6F and wipes the TK.
// The core reports results through its notify callback. A 1 s poll of the
// hub's TypeCoverConnected treats detach/reattach as removal/attach, because
// TypeCoverSAM keeps 0C8F published across them (#52). Every line goes through
// the core's timestamped log on the core queue.
//
// Automatic pairing is a setting (#642): the Bool FlexAutomaticPairing in the
// any-user, any-host preferences of org.bigsurf.bluetooth
// (/Library/Preferences/org.bigsurf.bluetooth.plist; absent or not a Bool is
// on). The watcher reads it at start and again on the Darwin notification
// org.bigsurf.bluetooth.settings, which aced posts after writing it. Off holds
// back every pairing decision except one asked for by SIGUSR1. The value in
// use is published as the notify state of org.bigsurf.bluetooth.flex-automatic-pairing
// (pid << 32 | 2 | on; 0 when the watcher stops), posted after each change,
// so aced reads it back from this process.
#import <Foundation/Foundation.h>
#include "BTUSBFlexHID.h"
#include "BTUSBFlexChannel.h"
#include "BTUSBFlexWatch.h"
#include "BTUSBSmp.h"
#include "BTUSBStore.h"
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDManager.h>
#include <notify.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/sysctl.h>

#define SETTLE_MS 1000u
#define COVER_POLL_MS 1000u
#define SETTINGS_DOMAIN CFSTR("org.bigsurf.bluetooth")
#define SETTING_AUTOMATIC CFSTR("FlexAutomaticPairing")
#define SETTINGS_NOTIFICATION "org.bigsurf.bluetooth.settings"
#define AUTOMATIC_STATE "org.bigsurf.bluetooth.flex-automatic-pairing"

struct btusb_flex_hid {
    struct btusb *core;
    dispatch_queue_t coreQueue, queue;
    IOHIDManagerRef manager;
    dispatch_semaphore_t cancelled;
    dispatch_source_t forget, cover;
    io_service_t hub;
    int coverKnown, coverConnected;
    IOHIDDeviceRef device;
    struct btusb_flex_watch watch;
    int waitingAddress, waitingReport, waitingLink, linkBonded, stopping;
    int settingsToken, stateToken, settingKnown;
    uint64_t hostSentAt; /* when feature 0x56 was issued, for the 0x6E latency */
    uint8_t input[64];
    /* #790: 0x70/0x56 run on requestQueue under channel, persisted in stateDir. */
    struct btusb_flex_channel channel;
    dispatch_queue_t requestQueue;
    int stateDir;
    uint64_t boot;
    int waitingChannel, retryScheduled, orphaned;
    unsigned abandonedNoted; /* the attach whose abandoned channel was logged */
};

static void hlog(struct btusb_flex_hid *h, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void hlog(struct btusb_flex_hid *h, const char *fmt, ...) {
    char line[256];
    va_list a;
    va_start(a, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    NSString *copy = [NSString stringWithUTF8String:line];
    struct btusb *core = h->core;
    dispatch_async(h->coreQueue, ^{ btusb_log(core, copy.UTF8String); });
}
static uint64_t now_ms(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000u; }
static struct btusb_flex_status core_status(struct btusb_flex_hid *h) {
    __block struct btusb_flex_status s;
    struct btusb *core = h->core;
    dispatch_sync(h->coreQueue, ^{ btusb_flex_status(btusb_flex_of(core), &s); });
    return s;
}
static void exchange(struct btusb_flex_hid *h, unsigned attach);
static int cover_read(struct btusb_flex_hid *h);
static int channel_ready(struct btusb_flex_hid *h, unsigned attach);
static void request_capability(struct btusb_flex_hid *h, unsigned attach, const uint8_t address[6]);
static void request_host(struct btusb_flex_hid *h, unsigned attach, const uint8_t address[6]);
static void report_timeout(struct btusb_flex_hid *h, unsigned attach) {
    if (h->watch.attach != attach || !h->waitingReport)
        return;
    h->waitingReport = 0;
    hlog(h, "flex attach %u: no report 0x6E within %u s; nothing decided (reattach to retry)", attach,
         BTUSB_FLEX_REPORT_WAIT_MS / 1000);
}
static void exchange(struct btusb_flex_hid *h, unsigned attach) {
    if (h->stopping || !h->device || !h->watch.present || h->watch.attach != attach || h->waitingReport)
        return;
    /* The channel stays published while the cover is detached (#52); its
     * requests then wait out SAM timeouts. Wait for the reattach edge. */
    if (!cover_read(h)) {
        btusb_flex_watch_removed(&h->watch);
        h->coverKnown = 1;
        h->coverConnected = 0;
        hlog(h, "flex attach %u: cover not connected; waiting for it to be reattached", attach);
        return;
    }
    struct btusb_flex_status s = core_status(h);
    if (!s.publicValid) {
        if (!h->waitingAddress)
            hlog(h, "flex attach %u: waiting for the controller public address (Read BD_ADDR)", attach);
        h->waitingAddress = 1;
        return;
    }
    h->waitingAddress = 0;
    /* #633: 0x56 written while the keyboard holds a Bluetooth link got no
     * 0x6E (2026-11-18 10:55:15 and 11:18:23, 2 of 2; every exchange with no
     * link was answered within 3 ms). Omarchy removes the bond, dropping the
     * link, before its exchange, and only for a stale bond (#403): a link up
     * and encrypted with the stored bond is healthy and needs no exchange.
     * Any other link waits for the link to go down, except for bluetoothd's
     * held Pairing Request, which needs the link. */
    switch (btusb_flex_watch_link_gate(&h->watch, &s)) {
    case BTUSB_FLEX_LINK_BONDED:
        if (!h->linkBonded)
            hlog(h, "flex attach %u: exchange not needed (link up, stored bond)", attach);
        h->linkBonded = 1;
        h->waitingLink = 0;
        return;
    case BTUSB_FLEX_LINK_WAIT:
        if (!h->waitingLink)
            hlog(h, "flex attach %u: keyboard linked over Bluetooth; exchange waits for the link to go down", attach);
        h->waitingLink = 1;
        return;
    case BTUSB_FLEX_LINK_EXCHANGE:
        break;
    }
    h->waitingLink = 0;
    if (channel_ready(h, attach))
        request_capability(h, attach, s.publicAddress);
}
static const char *channel_next(const struct btusb_flex_channel *c) {
    return c->abandoned ? "; abandoned until the cover is reattached" : "; next request in 30 s";
}
/* 1 when a request may go out now. Otherwise the exchange runs again when
 * the request in flight answers, when the backoff ends, or (abandoned) on
 * the next reattach. */
static int channel_ready(struct btusb_flex_hid *h, unsigned attach) {
    uint64_t wait = 0;
    switch (btusb_flex_channel_gate(&h->channel, now_ms(), &wait)) {
    case BTUSB_FLEX_CHANNEL_GO:
        return 1;
    case BTUSB_FLEX_CHANNEL_BUSY:
        h->waitingChannel = 1;
        return 0;
    case BTUSB_FLEX_CHANNEL_LATER:
        if (h->retryScheduled)
            return 0;
        h->retryScheduled = 1;
        hlog(h, "flex attach %u: pairing channel backing off (strike %u of %u); next request in %llu s", attach,
             h->channel.strikes, BTUSB_FLEX_CHANNEL_STRIKES, (unsigned long long)((wait + 999) / 1000));
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)wait * NSEC_PER_MSEC), h->queue, ^{
            h->retryScheduled = 0;
            exchange(h, attach);
        });
        return 0;
    case BTUSB_FLEX_CHANNEL_ABANDONED:
        if (h->abandonedNoted != attach)
            hlog(h, "flex attach %u: pairing channel abandoned after %u slow requests; reattach the cover to retry",
                 attach, h->channel.strikes);
        h->abandonedNoted = attach;
        return 0;
    }
    return 0;
}
static void channel_save(struct btusb_flex_hid *h) {
    (void)btusb_flex_channel_save(&h->channel, h->stateDir, h->boot);
}
static void channel_overdue(struct btusb_flex_hid *h, unsigned attach, const char *what, unsigned strikes) {
    channel_save(h);
    if (h->orphaned)
        return;
    if (h->watch.attach == attach)
        h->waitingReport = 0;
    hlog(h, "flex attach %u: %s no answer in %u ms; exchange dropped, pairing channel strike %u of %u%s", attach, what,
         h->channel.deadlineMs, strikes, BTUSB_FLEX_CHANNEL_STRIKES, channel_next(&h->channel));
}
/* After the result line: 1 when this exchange stops here (struck, late,
 * superseded or stopping). A dropped exchange asks the gate again, which
 * schedules the retry or records the abandonment. */
static int channel_answered(struct btusb_flex_hid *h, unsigned attach, const char *what, int struck, int late) {
    channel_save(h);
    if (struck)
        hlog(h, "flex attach %u: %s slow or timed out; pairing channel strike %u of %u%s", attach, what,
             h->channel.strikes, BTUSB_FLEX_CHANNEL_STRIKES, channel_next(&h->channel));
    if (late)
        hlog(h, "flex attach %u: %s answered after its deadline; that exchange was already dropped", attach, what);
    int drop = struck || late || h->stopping || !h->device || h->watch.attach != attach;
    int again = drop && h->waitingChannel;
    h->waitingChannel = 0;
    if (drop && h->watch.attach == attach)
        h->waitingReport = 0;
    if ((struck || late || again) && !h->stopping)
        exchange(h, h->watch.attach);
    return drop;
}
/* #790 readout: request times on the request queue. */
static void request_capability(struct btusb_flex_hid *h, unsigned attach, const uint8_t address[6]) {
    IOHIDDeviceRef device = (IOHIDDeviceRef)CFRetain(h->device);
    NSMutableData *cap = [NSMutableData dataWithLength:8];
    ((uint8_t *)cap.mutableBytes)[0] = BTUSB_FLEX_RID_CAPABILITY;
    __block CFIndex length = (CFIndex)cap.length;
    NSData *host = [NSData dataWithBytes:address length:6];
    int r = btusb_flex_channel_issue(
        &h->channel, h->queue, h->requestQueue, ^{ return now_ms(); },
        ^int {
            return (int)IOHIDDeviceGetReport(device, kIOHIDReportTypeFeature, BTUSB_FLEX_RID_CAPABILITY,
                                             cap.mutableBytes, &length);
        },
        ^(unsigned strikes) { channel_overdue(h, attach, "feature 0x70", strikes); },
        ^(int result, uint64_t ms, int struck, int late) {
            CFRelease(device);
            if (h->orphaned) {
                channel_save(h);
                return;
            }
            int capable = result == 0 ? btusb_flex_capability(cap.bytes, (size_t)length) : -1;
            hlog(h, "flex attach %u: feature 0x70 result=0x%08x length=%ld Seamless Pair Capable=%d (%llu ms)", attach,
                 (unsigned)result, (long)length, capable, (unsigned long long)ms);
            if (channel_answered(h, attach, "feature 0x70", struck, late) || capable != 1)
                return;
            if (channel_ready(h, attach))
                request_host(h, attach, host.bytes);
        });
    if (r)
        CFRelease(device);
    else
        channel_save(h);
}
static void request_host(struct btusb_flex_hid *h, unsigned attach, const uint8_t address[6]) {
    IOHIDDeviceRef device = (IOHIDDeviceRef)CFRetain(h->device);
    NSMutableData *host = [NSMutableData dataWithLength:BTUSB_FLEX_HOST_REPORT];
    btusb_flex_host_report(host.mutableBytes, address);
    char text[18];
    btusb_address_text(address, text);
    NSString *shown = [NSString stringWithUTF8String:text];
    /* 0x6E can arrive before this queue sees the 0x56 answer. */
    h->waitingReport = 1;
    h->hostSentAt = now_ms();
    int r = btusb_flex_channel_issue(
        &h->channel, h->queue, h->requestQueue, ^{ return now_ms(); },
        ^int {
            return (int)IOHIDDeviceSetReport(device, kIOHIDReportTypeFeature, BTUSB_FLEX_RID_HOST, host.bytes,
                                             (CFIndex)host.length);
        },
        ^(unsigned strikes) { channel_overdue(h, attach, "feature 0x56", strikes); },
        ^(int result, uint64_t ms, int struck, int late) {
            CFRelease(device);
            if (h->orphaned) {
                channel_save(h);
                return;
            }
            hlog(h, "flex attach %u: feature 0x56 host %s (public) result=0x%08x (%llu ms)", attach, shown.UTF8String,
                 (unsigned)result, (unsigned long long)ms);
            if (channel_answered(h, attach, "feature 0x56", struck, late))
                return;
            if (result) {
                h->waitingReport = 0;
                return;
            }
            if (!h->waitingReport)
                return; /* 0x6E already arrived and was decided */
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)BTUSB_FLEX_REPORT_WAIT_MS * NSEC_PER_MSEC),
                           h->queue, ^{ report_timeout(h, attach); });
        });
    if (r) {
        h->waitingReport = 0;
        CFRelease(device);
    } else {
        channel_save(h);
    }
}
/* 1 on, 0 off; *how says why when the value is not a Bool. */
static int read_automatic(const char **how) {
    *how = NULL;
    CFPreferencesSynchronize(SETTINGS_DOMAIN, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    CFPropertyListRef v = CFPreferencesCopyValue(SETTING_AUTOMATIC, SETTINGS_DOMAIN, kCFPreferencesAnyUser,
                                                 kCFPreferencesAnyHost);
    if (!v)
        return 1;
    int on = 1;
    if (CFGetTypeID(v) == CFBooleanGetTypeID())
        on = CFBooleanGetValue((CFBooleanRef)v);
    else
        *how = "not a Bool; taken as on";
    CFRelease(v);
    return on;
}
static void publish_automatic(struct btusb_flex_hid *h, int on) {
    if (h->stateToken == NOTIFY_TOKEN_INVALID)
        return;
    notify_set_state(h->stateToken, (uint64_t)(uint32_t)getpid() << 32 | 2u | (on ? 1u : 0u));
    notify_post(AUTOMATIC_STATE);
}
/* On the HID queue. */
static void apply_automatic(struct btusb_flex_hid *h, const char *why) {
    if (h->stopping)
        return;
    const char *how;
    int on = read_automatic(&how), was = !h->watch.autoPairOff;
    int again = btusb_flex_watch_set_automatic(&h->watch, on);
    publish_automatic(h, on);
    if (!h->settingKnown || was != on || how)
        hlog(h, "flex automatic pairing %s (FlexAutomaticPairing, %s%s%s)", on ? "on" : "off", why, how ? ", " : "",
             how ? how : "");
    h->settingKnown = 1;
    if (again && h->device && !h->waitingReport) {
        hlog(h, "flex attach %u: automatic pairing turned on; deciding again", h->watch.attach);
        exchange(h, h->watch.attach);
    }
}
static void decide(struct btusb_flex_hid *h, const struct btusb_flex_report *k) {
    unsigned attach = h->watch.attach;
    struct btusb_flex_status s = core_status(h);
    char text[18];
    btusb_address_text(k->address, text);
    hlog(h, "flex attach %u: report 0x6E keyboard %s (%s) HostPairingExists=%u (%llu ms after 0x56)", attach, text,
         k->random ? "random" : "public", k->pairingExists, (unsigned long long)(now_ms() - h->hostSentAt));
    enum btusb_flex_decision d = btusb_flex_watch_decide(&h->watch, k, &s, now_ms());
    hlog(h, "flex attach %u: %s", attach, btusb_flex_decision_text(d));
    struct btusb *core = h->core;
    if (d == BTUSB_FLEX_SKIP_BONDED) {
        /* #633: a bond that does not bring the link up while attached is
         * stale (Omarchy verify_bond); the core notifies and we re-pair. */
        dispatch_sync(h->coreQueue, ^{ btusb_flex_bond_check(btusb_flex_of(core), BTUSB_FLEX_BOND_CHECK_MS); });
        return;
    }
    if (!btusb_flex_decision_pairs(d))
        return;
    btusb_flex_watch_begin(&h->watch);
    __block int armed = -1;
    struct btusb_flex_watch *w = &h->watch;
    struct btusb_flex_report key = *k;
    dispatch_sync(h->coreQueue, ^{
        armed = btusb_flex_arm(btusb_flex_of(core), key.address, key.random, w->tk, BTUSB_FLEX_EXPIRY_DEFAULT_S,
                               BTUSB_FLEX_JUST_WORKS);
    });
    if (armed) {
        btusb_flex_watch_release(&h->watch);
        hlog(h, "flex attach %u: bridge refused to arm", attach);
        return;
    }
    uint8_t report[BTUSB_FLEX_KEY_REPORT];
    btusb_flex_key_report(report, k, h->watch.tk);
    btusb_flex_watch_release(&h->watch);
    IOReturn r = IOHIDDeviceSetReport(h->device, kIOHIDReportTypeOutput, BTUSB_FLEX_RID_KEY, report, sizeof(report));
    btusb_smp_wipe(report, sizeof(report));
    if (r != kIOReturnSuccess) {
        dispatch_sync(h->coreQueue, ^{ btusb_flex_disarm(btusb_flex_of(core), "output 0x6F failed"); });
        hlog(h, "flex attach %u: output 0x6F result=0x%08x; pairing abandoned", attach, r);
        return;
    }
    if (btusb_flex_decision_connects(d))
        dispatch_sync(h->coreQueue, ^{ btusb_flex_auto_connect_ready(btusb_flex_of(core)); });
    hlog(h, "flex attach %u: pairing key sent (not logged); bridge armed for %u s: detach the keyboard to pair "
            "over Bluetooth", attach, BTUSB_FLEX_EXPIRY_DEFAULT_S);
}
static void input_report(void *ctx, IOReturn result, void *sender, IOHIDReportType type, uint32_t id,
                         uint8_t *report, CFIndex length) {
    (void)sender;
    struct btusb_flex_hid *h = ctx;
    if (result != kIOReturnSuccess || type != kIOHIDReportTypeInput || id != BTUSB_FLEX_RID_DEVICE || h->stopping)
        return;
    struct btusb_flex_report k;
    if (btusb_flex_parse_device_report(report, (size_t)length, id, &k))
        return;
    if (!h->waitingReport) {
        hlog(h, "flex report 0x6E outside an attach exchange ignored");
        return;
    }
    h->waitingReport = 0;
    decide(h, &k);
}
static void matched(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)sender;
    struct btusb_flex_hid *h = ctx;
    if (result != kIOReturnSuccess || h->stopping || h->device)
        return;
    h->device = (IOHIDDeviceRef)CFRetain(device);
    btusb_flex_watch_attached(&h->watch);
    dispatch_sync(h->coreQueue, ^{ btusb_flex_ownership(btusb_flex_of(h->core), 1); });
    h->waitingReport = h->waitingAddress = h->waitingLink = h->linkBonded = 0;
    unsigned attach = h->watch.attach;
    hlog(h, "flex attach %u: Surface Flex Pairing channel present", attach);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)SETTLE_MS * NSEC_PER_MSEC), h->queue,
                   ^{ exchange(h, attach); });
}
static void removed(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)result;
    (void)sender;
    struct btusb_flex_hid *h = ctx;
    if (!h->device || device != h->device)
        return;
    int held = h->watch.tkHeld;
    btusb_flex_watch_removed(&h->watch);
    h->waitingReport = h->waitingAddress = h->waitingLink = h->linkBonded = 0;
    dispatch_sync(h->coreQueue, ^{
        btusb_flex_bond_check_cancel(btusb_flex_of(h->core));
        btusb_flex_ownership(btusb_flex_of(h->core), 0);
    });
    CFRelease(h->device);
    h->device = NULL;
    btusb_flex_channel_reattached(&h->channel); /* a new 0C8F device starts fresh */
    channel_save(h);
    hlog(h, "flex attach %u: pairing channel removed%s", h->watch.attach, held ? " before the key was sent; TK wiped" : "");
}
/* TypeCoverSAM keeps the HID children, including 0C8F, published across a
 * detach (#52), so IOHIDManager reports no removal or match on reattach. The
 * hub's TypeCoverConnected property still follows the cover: treat its edges
 * as removal and attach for the exchange. */
/* 1 connected, 0 detached, -1 unknown (no hub or property). */
static int cover_read(struct btusb_flex_hid *h) {
    if (!h->hub)
        h->hub = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("SurfaceSerialHubDriver"));
    if (!h->hub)
        return -1;
    CFTypeRef v = IORegistryEntryCreateCFProperty(h->hub, CFSTR("TypeCoverConnected"), kCFAllocatorDefault, 0);
    if (!v) {
        IOObjectRelease(h->hub); /* hub gone or restarted: look it up again */
        h->hub = IO_OBJECT_NULL;
        return -1;
    }
    int connected = CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
    CFRelease(v);
    return connected;
}
static void cover_poll(struct btusb_flex_hid *h) {
    if (h->stopping)
        return;
    int connected = cover_read(h);
    if (connected < 0)
        return;
    int was = h->coverConnected, known = h->coverKnown;
    h->coverKnown = 1;
    h->coverConnected = connected;
    if (!known || was == connected || !h->device)
        return;
    if (!connected) {
        int held = h->watch.tkHeld;
        btusb_flex_watch_removed(&h->watch);
        h->waitingReport = h->waitingAddress = h->waitingLink = h->linkBonded = 0;
        dispatch_sync(h->coreQueue, ^{
            btusb_flex_bond_check_cancel(btusb_flex_of(h->core));
            btusb_flex_ownership(btusb_flex_of(h->core), 0);
        });
        hlog(h, "flex attach %u: cover detached (pairing channel kept)%s", h->watch.attach,
             held ? "; TK not yet sent was wiped" : "");
        return;
    }
    btusb_flex_watch_attached(&h->watch);
    h->waitingReport = h->waitingAddress = h->waitingLink = h->linkBonded = 0;
    unsigned attach = h->watch.attach;
    /* #790: a physical reattach is the only fresh start for a slow channel;
     * a bridge restart's first match is not one. */
    int struck = h->channel.strikes || h->channel.abandoned;
    btusb_flex_channel_reattached(&h->channel);
    channel_save(h);
    hlog(h, "flex attach %u: cover reattached (pairing channel kept)%s", attach,
         struck ? "; pairing channel strikes cleared" : "");
    dispatch_sync(h->coreQueue, ^{ btusb_flex_ownership(btusb_flex_of(h->core), 1); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)SETTLE_MS * NSEC_PER_MSEC), h->queue,
                   ^{ exchange(h, attach); });
}
static void core_notify(void *ctx, unsigned what) {
    struct btusb_flex_hid *h = ctx;
    if (what == BTUSB_FLEX_NOTIFY_ADDRESS) {
        dispatch_async(h->queue, ^{
            if (h->waitingAddress)
                exchange(h, h->watch.attach);
        });
        return;
    }
    if (what == BTUSB_FLEX_NOTIFY_LINK_DOWN) {
        dispatch_async(h->queue, ^{
            if (h->waitingLink)
                exchange(h, h->watch.attach);
        });
        return;
    }
    if (what == BTUSB_FLEX_NOTIFY_PAIR_REQUEST) {
        /* #410: the core holds bluetoothd's Pairing Request; arm now. An
         * exchange already waiting for 0x6E decides with the flag set. */
        dispatch_async(h->queue, ^{
            btusb_flex_watch_host_request(&h->watch);
            if (h->stopping || !h->device || (h->coverKnown && !h->coverConnected) || h->waitingReport ||
                h->waitingAddress)
                return;
            hlog(h, "flex attach %u: bluetoothd asked to pair the attached keyboard over its link",
                 h->watch.attach);
            exchange(h, h->watch.attach);
        });
        return;
    }
    if (what == BTUSB_FLEX_NOTIFY_STALE) {
        /* Attached now: re-pair in this attach, as SIGUSR1 does. Detached:
         * the next attach decides PAIR_STALE. */
        dispatch_async(h->queue, ^{
            if (h->stopping || !h->device || (h->coverKnown && !h->coverConnected) || h->waitingReport ||
                h->waitingAddress)
                return;
            hlog(h, "flex attach %u: recorded bond stale while attached; pairing again", h->watch.attach);
            h->watch.pairedThisAttach = 0;
            exchange(h, h->watch.attach);
        });
        return;
    }
    struct btusb_flex_status s;
    btusb_flex_status(btusb_flex_of(h->core), &s); /* on the core queue */
    enum btusb_flex_result result = s.lastResult;
    dispatch_async(h->queue, ^{
        if (!btusb_flex_watch_result(&h->watch, result, now_ms()))
            return;
        if (h->watch.failures >= BTUSB_FLEX_FAILURE_LIMIT)
            hlog(h, "flex pairing failed %u times; next attempt on an attach at least %u min from now",
                 h->watch.failures, BTUSB_FLEX_BACKOFF_MS / 60000);
        else
            hlog(h, "flex pairing failure %u of %u before backoff", h->watch.failures, BTUSB_FLEX_FAILURE_LIMIT);
    });
}
struct btusb_flex_hid *btusb_flex_hid_start(struct btusb *core, dispatch_queue_t coreQueue) {
    if (!btusb_flex_of(core))
        return NULL;
    struct btusb_flex_hid *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->core = core;
    h->coreQueue = coreQueue;
    h->queue = dispatch_queue_create("org.bigsurf.btusb.flex", DISPATCH_QUEUE_SERIAL);
    h->requestQueue = dispatch_queue_create("org.bigsurf.btusb.flex.request", DISPATCH_QUEUE_SERIAL);
    h->cancelled = dispatch_semaphore_create(0);
    btusb_flex_channel_init(&h->channel);
    struct timeval bt = {0};
    size_t btSize = sizeof(bt);
    if (!sysctlbyname("kern.boottime", &bt, &btSize, NULL, 0))
        h->boot = (uint64_t)bt.tv_sec * 1000000u + (uint64_t)bt.tv_usec;
    h->stateDir = btusb_store_open(BTUSB_STATE_ROOT);
    /* #790: a bridge that stopped with a request out does not ask again at once. */
    if (btusb_flex_channel_load(&h->channel, h->stateDir, h->boot, now_ms()))
        hlog(h, "flex pairing channel: the previous bridge stopped with a request out; strike %u of %u%s",
             h->channel.strikes, BTUSB_FLEX_CHANNEL_STRIKES, channel_next(&h->channel));
    else if (h->channel.strikes || h->channel.abandoned)
        hlog(h, "flex pairing channel: carried from the previous bridge: strike %u of %u%s", h->channel.strikes,
             BTUSB_FLEX_CHANNEL_STRIKES, channel_next(&h->channel));
    channel_save(h);
    h->settingsToken = h->stateToken = NOTIFY_TOKEN_INVALID;
    dispatch_sync(coreQueue, ^{ btusb_set_flex_notify(core, core_notify, h); });
    h->manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!h->manager) {
        hlog(h, "flex watcher: IOHIDManagerCreate failed; automatic pairing disabled");
        return h;
    }
    NSDictionary *match = @{@kIOHIDVendorIDKey : @(BTUSB_FLEX_VID), @kIOHIDProductIDKey : @(BTUSB_FLEX_PID)};
    IOHIDManagerSetDeviceMatching(h->manager, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(h->manager, matched, h);
    IOHIDManagerRegisterDeviceRemovalCallback(h->manager, removed, h);
    IOHIDManagerRegisterInputReportCallback(h->manager, input_report, h);
    IOHIDManagerSetDispatchQueue(h->manager, h->queue);
    dispatch_semaphore_t cancelled = h->cancelled;
    IOHIDManagerSetCancelHandler(h->manager, ^{ dispatch_semaphore_signal(cancelled); });
    /* The setting is in place before the first attach is decided. */
    if (notify_register_check(AUTOMATIC_STATE, &h->stateToken) != NOTIFY_STATUS_OK)
        h->stateToken = NOTIFY_TOKEN_INVALID;
    if (notify_register_dispatch(SETTINGS_NOTIFICATION, &h->settingsToken, h->queue,
                                 ^(int token) {
                                     (void)token;
                                     apply_automatic(h, "changed");
                                 }) != NOTIFY_STATUS_OK) {
        h->settingsToken = NOTIFY_TOKEN_INVALID;
        hlog(h, "flex watcher: %s not registered; FlexAutomaticPairing is read at start only", SETTINGS_NOTIFICATION);
    }
    dispatch_sync(h->queue, ^{ apply_automatic(h, "start"); });
    IOReturn r = IOHIDManagerOpen(h->manager, kIOHIDOptionsTypeNone);
    IOHIDManagerActivate(h->manager);
    hlog(h, "flex watcher active for %04X:%04X (open result=0x%08x); SIGUSR1 forgets the recorded bond", BTUSB_FLEX_VID,
         BTUSB_FLEX_PID, r);
    /* SIGUSR1: mark the bond stale and re-run the exchange if attached. */
    signal(SIGUSR1, SIG_IGN);
    h->forget = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, h->queue);
    dispatch_source_set_event_handler(h->forget, ^{
        dispatch_sync(h->coreQueue, ^{ btusb_flex_forget(btusb_flex_of(h->core)); });
        hlog(h, "flex SIGUSR1: recorded bond forgotten");
        btusb_flex_watch_request(&h->watch); /* asked for: pairs even with automatic pairing off */
        if (h->device && !h->waitingReport) {
            exchange(h, h->watch.attach);
        }
    });
    dispatch_resume(h->forget);
    h->cover = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, h->queue);
    dispatch_source_set_timer(h->cover, dispatch_time(DISPATCH_TIME_NOW, (int64_t)COVER_POLL_MS * NSEC_PER_MSEC),
                              (uint64_t)COVER_POLL_MS * NSEC_PER_MSEC, 100 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(h->cover, ^{ cover_poll(h); });
    dispatch_resume(h->cover);
    return h;
}
void btusb_flex_hid_stop(struct btusb_flex_hid *h) {
    if (!h)
        return;
    dispatch_sync(h->queue, ^{ h->stopping = 1; });
    if (h->settingsToken != NOTIFY_TOKEN_INVALID)
        notify_cancel(h->settingsToken);
    if (h->stateToken != NOTIFY_TOKEN_INVALID) {
        notify_set_state(h->stateToken, 0);
        notify_post(AUTOMATIC_STATE);
        notify_cancel(h->stateToken);
    }
    if (h->forget)
        dispatch_source_cancel(h->forget);
    if (h->cover)
        dispatch_source_cancel(h->cover);
    if (h->manager) {
        IOHIDManagerCancel(h->manager);
        dispatch_semaphore_wait(h->cancelled, DISPATCH_TIME_FOREVER);
    }
    dispatch_sync(h->queue, ^{
        btusb_flex_watch_removed(&h->watch);
        if (h->hub)
            IOObjectRelease(h->hub);
        h->hub = IO_OBJECT_NULL;
        if (h->device)
            CFRelease(h->device);
        h->device = NULL;
        /* #790: a request still out keeps h until it answers; the store
         * already marks it in flight for the next start. */
        h->orphaned = btusb_flex_channel_busy(&h->channel);
    });
    if (h->manager) {
        IOHIDManagerClose(h->manager, kIOHIDOptionsTypeNone);
        CFRelease(h->manager);
    }
    struct btusb *core = h->core;
    dispatch_sync(h->coreQueue, ^{ btusb_set_flex_notify(core, NULL, NULL); });
    if (h->orphaned)
        return; /* the process exits; the request's answer finds h->orphaned */
    if (h->stateDir >= 0)
        close(h->stateDir);
    btusb_smp_wipe(h, sizeof(*h));
    free(h);
}
