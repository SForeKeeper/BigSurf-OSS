#ifndef BIGSURF_POWER_CORE_HPP
#define BIGSURF_POWER_CORE_HPP
#include "TelemetryCore.hpp"
namespace BigSurfSAM {
struct Power {
    bool valid, installed, external, charging, warning, critical, full;
    uint32_t current, maximum, voltage, cycles;
    int32_t amperage, minutes;
};
inline bool capacity(uint32_t raw, uint32_t unit, uint32_t voltage, uint32_t &out) {
    if (raw == Unknown || unit > 1 || (unit == 0 && (!voltage || voltage == Unknown))) return false;
    uint64_t value = unit ? raw : uint64_t(raw) * 1000 / voltage;
    if (value > 0x7fffffffU) return false;
    out = uint32_t(value); return true;
}
inline Power power(const Sample &s) {
    Power p {}; p.minutes = -1;
    p.external = s.acValid && s.ac != 0;
    if (!s.presenceValid) return p;
    p.installed = (s.presence & 0x10) != 0;
    if (!p.installed) { p.valid = s.acValid; return p; }
    // Bit 3 is ACPI "charge limiting" (Linux ACPI_BATTERY_STATE_CHARGE_LIMITING);
    // this firmware reports it on AC above its charge threshold (state 9).
    // Discharging wins when both direction bits are set, as in surface_battery.
    // macOS has one IOPMPowerSource: a failed AC read must not publish a valid
    // battery with ExternalConnected=false (Linux ADP1 returns an error, never offline).
    // SAMTelemetry fills transient failures from BatteryHold before this runs.
    if (!s.informationValid || !s.statusValid || !s.acValid || s.bst.state == Unknown ||
        (s.bst.state & ~0xfU)) return p;
    // Not from a reference: Linux reports energy units unconverted and
    // SurfaceBatteryNub rejects a missing design voltage. Present voltage is a
    // last-resort divisor, so MaxCapacity may vary between polls.
    const uint32_t unit = s.info.fields[0];
    const uint32_t designVoltage = s.info.fields[4] && s.info.fields[4] != Unknown ? s.info.fields[4] : s.bst.voltage;
    // Linux falls back to the design capacity when last-full is 0 or unknown.
    const uint32_t full = s.info.fields[2] && s.info.fields[2] != Unknown ? s.info.fields[2] : s.info.fields[1];
    if (!capacity(full, unit, designVoltage, p.maximum) || !p.maximum ||
        !capacity(s.bst.remaining, unit, designVoltage, p.current)) return p;
    if (p.current > p.maximum) p.current = p.maximum;
    p.voltage = s.bst.voltage == Unknown ? 0 : s.bst.voltage;
    p.cycles = s.info.fields[7] == Unknown ? 0 : s.info.fields[7];
    // surface_battery reads the BST bits alone, but the EC clears the charging
    // bit late after unplug (its 5 s AC re-check); requiring AC avoids showing
    // charging while unplugged.
    p.charging = p.external && (s.bst.state & 2U) && !(s.bst.state & 1U);
    p.critical = (s.bst.state & 4U) != 0;
    // surface_battery spwr_battery_is_full: state 0 and remaining >= last-full.
    p.full = p.external && s.bst.state == 0 && p.current >= p.maximum;
    p.warning = (s.bst.state & 1U) && s.info.fields[5] != Unknown && s.bst.remaining <= s.info.fields[5];
    uint32_t rate = 0;
    if (capacity(s.bst.rate, unit, p.voltage, rate)) {
        p.amperage = (s.bst.state & 1U) ? -int32_t(rate) : p.charging ? int32_t(rate) : 0;
        if (s.bst.rate && ((s.bst.state & 1U) || p.charging)) {
            uint32_t amount = p.charging ? (full > s.bst.remaining ? full - s.bst.remaining : 0) : s.bst.remaining;
            uint64_t minutes = uint64_t(amount) * 60 / s.bst.rate;
            if (minutes <= 0x7fffffffU) p.minutes = int32_t(minutes);
        }
    }
    p.valid = true; return p;
}
// Linux surface_battery tries STA/BST 3 times (ssam_retry); on failure the
// property read returns an error and the cached bat->sta/bst are left as they
// were (surface_battery.c:209-229, 552-554), so userspace keeps the last value.
// It never reports zero capacity, absent or offline for a transport error and
// never expires the cache. IOPMPowerSource has no "error, keep value" state, so
// a field that fails is published from its last good reading while that
// reading is at most HoldLimitNs old. The bound is time, not a count of
// refreshes: battery events start partial refreshes seconds apart, and three
// of them failing in a row must not drop the battery (#713, #863). A lost link
// still shows once the newest good reading of a field is older than the bound.
constexpr uint64_t HoldLimitNs = 180ULL * 1000000000ULL;
enum : uint32_t { HeldPresence = 1, HeldInformation = 2, HeldStatus = 4, HeldAC = 8 };
// One instance per telemetry client; accessed only on its workloop.
struct BatteryHold {
    bool presenceGood = false, informationGood = false, statusGood = false, acGood = false;
    uint32_t presence = 0, ac = 0;
    Information info {};
    Status bst {};
    uint32_t presenceFailed = 0, informationFailed = 0, statusFailed = 0, acFailed = 0;
    // Uptime of each field's last good read.
    uint64_t presenceAt = 0, informationAt = 0, statusAt = 0, acAt = 0;
    uint32_t heldPolls = 0; // polls with at least one held field; survives reset
    uint32_t epoch = 0;
    // Transport loss or quiesce: nothing read before it is held across it.
    void reset(uint32_t next) { const uint32_t polls = heldPolls; *this = BatteryHold {}; heldPolls = polls; epoch = next; }
};
inline bool fresh(uint64_t at, uint64_t now) { return now < at || now - at <= HoldLimitNs; }
template <typename T>
inline bool holdField(bool &valid, T &value, bool &good, T &stored, uint32_t &failed, uint64_t &at, uint64_t now) {
    if (valid) { stored = value; good = true; failed = 0; at = now; return false; }
    if (failed < 0xffffffffU) ++failed;
    if (!good || !fresh(at, now)) return false;
    value = stored; valid = true; return true;
}
// A field this refresh did not read is not a failure: it keeps its last good
// value without counting or being reported held. One that failed since its
// last good read is kept only within the same bound.
template <typename T>
inline void keepField(bool &valid, T &value, bool good, const T &stored, uint32_t failed, uint64_t at, uint64_t now) {
    if (good && (!failed || fresh(at, now))) { value = stored; valid = true; }
}
// Fills failed and unread battery fields of s from h; returns the mask of held
// (read and failed) fields. mask holds the groups this refresh read. staleSince,
// when given, gets the oldest last-good time among the held fields (0: none).
inline uint32_t hold(BatteryHold &h, Sample &s, uint64_t now, uint32_t mask = ReadAll, uint64_t *staleSince = nullptr) {
    uint32_t held = 0;
    const bool presenceRead = s.presenceValid;
    if (!(mask & ReadPresence)) keepField(s.presenceValid, s.presence, h.presenceGood, h.presence, h.presenceFailed, h.presenceAt, now);
    else if (holdField(s.presenceValid, s.presence, h.presenceGood, h.presence, h.presenceFailed, h.presenceAt, now)) held |= HeldPresence;
    if (presenceRead && !(s.presence & 0x10)) {
        // A battery reported absent drops its held data; a new one starts fresh.
        h.informationGood = h.statusGood = false; h.informationFailed = h.statusFailed = 0;
    } else if (s.presenceValid && (s.presence & 0x10)) {
        if (!(mask & ReadInformation)) keepField(s.informationValid, s.info, h.informationGood, h.info, h.informationFailed, h.informationAt, now);
        else if (holdField(s.informationValid, s.info, h.informationGood, h.info, h.informationFailed, h.informationAt, now)) held |= HeldInformation;
        if (!(mask & ReadStatus)) keepField(s.statusValid, s.bst, h.statusGood, h.bst, h.statusFailed, h.statusAt, now);
        else if (holdField(s.statusValid, s.bst, h.statusGood, h.bst, h.statusFailed, h.statusAt, now)) held |= HeldStatus;
    }
    if (!(mask & ReadAC)) keepField(s.acValid, s.ac, h.acGood, h.ac, h.acFailed, h.acAt, now);
    else if (holdField(s.acValid, s.ac, h.acGood, h.ac, h.acFailed, h.acAt, now)) held |= HeldAC;
    if (held) ++h.heldPolls;
    if (staleSince) {
        uint64_t oldest = 0;
        const uint64_t at[] = {h.presenceAt, h.informationAt, h.statusAt, h.acAt};
        for (unsigned i = 0; i < 4; ++i)
            if ((held & (1U << i)) && (!oldest || at[i] < oldest)) oldest = at[i];
        *staleSince = oldest;
    }
    return held;
}
// Readout of what the menu shows (#713, #863): how often the published battery
// went from valid to unavailable, and when it last did (uptime ns).
struct Availability {
    bool shown = false;
    uint32_t drops = 0;
    uint64_t lastDropNs = 0;
    void note(bool valid, uint64_t now) {
        if (shown && !valid) { ++drops; lastDropNs = now; }
        shown = valid;
    }
};
// surface_charger spwr_ac_update returns old != state and only a change calls
// power_supply_changed, whose external_power_changed schedules the battery's
// 5 s BST update. Call before hold() stores the new reading.
inline bool adapterChanged(const BatteryHold &h, const Sample &s) {
    return s.acValid && h.acGood && h.ac != s.ac;
}
// One accepted refresh: what the power source gets (failed fields held, unread
// fields kept), the held mask, the groups it settled, whether PSR changed; shown
// takes the groups this refresh read.
struct Applied { Sample published; uint32_t held, groups; bool adapterChanged; uint64_t staleSince; };
inline Applied apply(BatteryHold &h, Sample &shown, const Sample &s, uint32_t reads, uint64_t now) {
    Applied a {};
    a.groups = settled(reads, s);
    a.adapterChanged = adapterChanged(h, s);
    a.published = s;
    a.held = hold(h, a.published, now, reads, &a.staleSince);
    merge(shown, s, a.groups);
    return a;
}
inline uint8_t fanProfile(uint32_t profile) { return profile == 1 ? 2 : profile == 2 ? 1 : profile <= 4 ? uint8_t(profile) : 0; }
}
#endif
