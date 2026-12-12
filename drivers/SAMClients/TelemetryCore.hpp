// Read-only SSAM telemetry wire contracts. No packed/native-endian casts.
#ifndef BIGSURF_SAM_TELEMETRY_CORE_HPP
#define BIGSURF_SAM_TELEMETRY_CORE_HPP
#include <stdint.h>
#include <stddef.h>
namespace BigSurfSAM {
constexpr uint32_t Unknown = 0xffffffffU;
struct Command { uint8_t category, target, instance, command; uint16_t size; uint32_t argument = 0; bool hasArgument = false; };
constexpr Command BatteryPresence {2, 1, 1, 1, 4};
constexpr Command BatteryInformation {2, 1, 1, 2, 119};
constexpr Command BatteryStatus {2, 1, 1, 3, 16};
constexpr Command ACSource {2, 1, 1, 0x0d, 4};
constexpr Command ThermalSensors {3, 1, 0, 4, 2};
constexpr Command FanRPM {5, 1, 1, 1, 2};
inline uint16_t le16(const uint8_t *p) { return uint16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8); }
inline uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
inline bool scalar32(const uint8_t *p, size_t n, uint32_t &out) {
    if (!p || n != 4) return false;
    out = le32(p); return true;
}
struct Information {
    uint32_t fields[15]; // ACPI _BIX revision 0 order, power unit first.
    char model[22], serial[12], chemistry[6], manufacturer[22];
};
inline void text(char *out, const uint8_t *in, size_t n) {
    for (size_t i = 0; i < n; ++i) out[i] = char(in[i]);
    out[n] = 0;
}
inline bool information(const uint8_t *p, size_t n, Information &out) {
    // Linux surface_battery warns on a revision other than 0 and keeps the layout.
    if (!p || n != 119 || le32(p + 1) > 1) return false;
    Information value {};
    for (size_t i = 0; i < 15; ++i) value.fields[i] = le32(p + 1 + i * 4);
    text(value.model, p + 61, 21); text(value.serial, p + 82, 11);
    text(value.chemistry, p + 93, 5); text(value.manufacturer, p + 98, 21);
    out = value; return true;
}
struct Status { uint32_t state, rate, remaining, voltage; };
inline bool status(const uint8_t *p, size_t n, Status &out) {
    if (!p || n != 16) return false;
    out = {le32(p), le32(p + 4), le32(p + 8), le32(p + 12)}; return true;
}
// Battery values are unsigned magnitudes, never signed currents; state carries direction.
inline bool microUnits(uint32_t raw, uint64_t &out) {
    if (raw == Unknown) return false;
    out = uint64_t(raw) * 1000; return true;
}
inline bool temperature(const uint8_t *p, size_t n, int32_t &milliCelsius) {
    if (!p || n != 2) return false;
    // Linux surface_temp: unsigned decikelvin, offset 2731 (not 2731.5).
    milliCelsius = (int32_t(le16(p)) - 2731) * 100; return true;
}
inline bool word(const uint8_t *p, size_t n, uint16_t &out) {
    if (!p || n != 2) return false;
    out = le16(p); return true;
}
struct PostureSources { uint32_t count, ids[4]; };
inline bool postureSources(const uint8_t *p, size_t n, PostureSources &out, bool padded = false) {
    if (!p || n < 4 || n > (padded ? 24u : 20u)) return false;
    const uint32_t count = le32(p);
    if (count > 4 || n < 4 + count * 4) return false;
    if (!padded && n != 4 + count * 4) return false;
    for (size_t i = 4 + count * 4; i < n; ++i) if (p[i]) return false;
    PostureSources value {}; value.count = count;
    for (uint32_t i = 0; i < count; ++i) value.ids[i] = le32(p + 4 + i * 4);
    out = value; return true;
}
// Unknown source/state has no asserted tablet interpretation.
inline bool tabletMode(uint32_t source, uint32_t state, bool &tablet) {
    if (source == 0 && state >= 1 && state <= 6) { tablet = state != 2 && state != 3; return true; }
    if (source == 3 && state <= 3) { tablet = state >= 2; return true; }
    return false;
}
enum class Notification { Ignore, Information, Status, AC, Posture };
inline Notification notification(uint8_t tc, uint8_t tid, uint8_t iid, uint8_t cid) {
    // tabletsw.c registers POS with SSAM_EVENT_MASK_TARGET: target only, any instance.
    if (tc == 0x26 && tid == 1 && cid == 3) { (void)iid; return Notification::Posture; }
    if (tc != 2) return Notification::Ignore;
    // Adapter events are global; Linux accepts every target/instance.
    if (cid == 0x17) return Notification::AC;
    // surface_battery: SSAM_EVENT_MASK_TARGET (SAM registry, tid 1), then a
    // manual instance check (spwr_notify_bat).
    if (tid != 1 || iid != 1) return Notification::Ignore;
    if (cid == 0x15) return Notification::Information;
    if (cid == 0x16) return Notification::Status;
    return Notification::Ignore;
}
// A response must be complete and exactly sized. Transport failure cannot be
// confused with valid zero/unknown data; each poll starts with an empty sample.
class Transport {
public:
    virtual bool read(const Command &, uint8_t *, uint16_t, uint16_t &) = 0;
    virtual ~Transport() = default;
};
inline bool read(Transport &transport, const Command &command, uint8_t *buffer) {
    uint16_t actual = 0;
    return transport.read(command, buffer, command.size, actual) && actual == command.size;
}
inline bool sensorName(const uint8_t *bytes, size_t size, char (&name)[18]) {
    if (!bytes || size != 21) return false;
    for (size_t i = 0; i < 18; ++i) {
        uint8_t c = bytes[3 + i];
        if (!c) { name[i] = 0; return i != 0; }
        if (c < 0x20 || c > 0x7e || i == 17) return false;
        name[i] = char(c);
    }
    return false;
}
struct Sample {
    bool presenceValid, informationValid, statusValid, acValid, sensorsValid, fanValid;
    uint32_t presence, ac;
    Information info;
    Status bst;
    uint16_t sensors, temperatureValid, fan;
    int32_t milliCelsius[16];
    uint16_t nameValid;
    char names[16][18];
    bool postureValid, tabletValid, tablet;
    uint32_t postureSource, postureState;
};
// The groups a refresh reads. The 30 s timer reads every group; an event reads
// only what its Linux handler re-reads (surface_battery spwr_notify_bat,
// surface_charger spwr_notify_ac, surface_aggregator_tabletsw).
enum : uint32_t { ReadPresence = 1, ReadInformation = 2, ReadStatus = 4, ReadAC = 8,
    ReadSensors = 16, ReadFan = 32, ReadPosture = 64, ReadProfile = 128 };
constexpr uint32_t ReadAll = 0xff;
// spwr_battery_update_bst: STA, then BST. Event reads pass cached=false, so the
// cache_time rule (property reads only) does not apply to them.
constexpr uint32_t ReadBatteryStatus = ReadPresence | ReadStatus;
// spwr_battery_update_bix_unlocked: STA, BIX, then BST.
constexpr uint32_t ReadBatteryInformation = ReadPresence | ReadInformation | ReadStatus;
constexpr uint32_t ReadBattery = ReadPresence | ReadInformation | ReadStatus | ReadAC;
inline uint32_t reads(Notification n) {
    switch (n) {
    case Notification::Status: return ReadBatteryStatus;
    case Notification::Information: return ReadBatteryInformation;
    case Notification::AC: return ReadAC; // spwr_ac_update: PSR only
    case Notification::Posture: return ReadPosture;
    default: return 0;
    }
}
// What starts a refresh. The periodic sweep reads everything and absorbs pending
// event reads; the 5 s adapter recheck is spwr_battery_update_bst_workfn.
enum class RefreshSource { Periodic, Event, AdapterRecheck, PostureRecheck };
inline uint32_t refreshReads(RefreshSource source, uint32_t pending) {
    switch (source) {
    case RefreshSource::Periodic: return ReadAll;
    case RefreshSource::AdapterRecheck: return pending | ReadBatteryStatus;
    case RefreshSource::PostureRecheck: return pending | ReadPosture;
    default: return pending;
    }
}
// sp11-linux kernel/sp11-tablet-mode-resume-resync.patch (ssam_tablet_sw
// delayed_update_count): posture re-queries 2 s apart. Resume schedules one; a
// KIP connection change schedules up to 15 while the cover re-enumerates. A
// settled answer ends a connection-change sequence; a failed read or an unknown
// state (the patch's -EAGAIN for a KIP state outside 1..6) keeps it going.
// Accessed only on the client's workloop.
constexpr unsigned PostureSettleDelayMs = 2000, PostureResumeUpdates = 1, PostureConnectionUpdates = 15;
struct PostureSettle {
    unsigned count = 0;
    void schedule(unsigned updates) { count = updates; }
    void cancel() { count = 0; }
    // ssam_tablet_sw_delayed_update_workfn: false when nothing is scheduled.
    bool fire() { if (!count) return false; --count; return true; }
    // ssam_tablet_sw_update_workfn's out: label, after any posture read.
    void answered(bool settled) { if (settled && count > 1) count = 0; }
    bool rearm() const { return count != 0; }
};
// Event reads requested from the provider thread and taken by one refresh on
// the workloop: events before the refresh starts share it; an event after it
// starts gets its own, since the reads may predate it.
struct RefreshRequests {
    uint32_t pending = 0;
    void request(uint32_t mask) { __atomic_fetch_or(&pending, mask, __ATOMIC_SEQ_CST); }
    uint32_t take() { return __atomic_exchange_n(&pending, 0U, __ATOMIC_SEQ_CST); }
    bool waiting() { return __atomic_load_n(&pending, __ATOMIC_SEQ_CST) != 0; }
};
// One instance per telemetry client; accessed only on its workloop.
struct PostureCache {
    bool valid = false;
    uint32_t source = 0, epoch = 0;
    void reset(uint32_t next) { valid = false; source = 0; epoch = next; }
};
// Reads the groups in mask; a group outside it stays invalid in the sample.
// BIX and BST are read only after STA reports the battery present.
inline Sample collect(Transport &transport, bool fanEnabled = false, bool postureEnabled = false, bool labelsEnabled = false, PostureCache *cache = nullptr, uint32_t mask = ReadAll) {
    Sample s {}; uint8_t bytes[119];
    if (mask & ReadPresence)
        s.presenceValid = read(transport, BatteryPresence, bytes) && scalar32(bytes, 4, s.presence) && s.presence != Unknown;
    if (s.presenceValid && (s.presence & 0x10)) {
        if (mask & ReadInformation) s.informationValid = read(transport, BatteryInformation, bytes) && information(bytes, 119, s.info);
        if (mask & ReadStatus) s.statusValid = read(transport, BatteryStatus, bytes) && status(bytes, 16, s.bst);
    }
    if (mask & ReadAC) s.acValid = read(transport, ACSource, bytes) && scalar32(bytes, 4, s.ac) && s.ac != Unknown;
    if (!(mask & ReadSensors)) labelsEnabled = false;
    if (!(mask & ReadFan)) fanEnabled = false;
    if (!(mask & ReadPosture)) postureEnabled = false;
    if (mask & ReadSensors) s.sensorsValid = read(transport, ThermalSensors, bytes) && word(bytes, 2, s.sensors);
    if (s.sensorsValid) {
        for (uint8_t i = 0; i < 16; ++i) {
            if (!(s.sensors & (uint16_t(1) << i))) continue;
            Command c {3, 1, uint8_t(i + 1), 1, 2};
            if (read(transport, c, bytes) && temperature(bytes, 2, s.milliCelsius[i]))
                s.temperatureValid |= uint16_t(1) << i;
            Command name {3, 1, uint8_t(i + 1), 0x0e, 21};
            if (labelsEnabled && read(transport, name, bytes) && sensorName(bytes, 21, s.names[i]))
                s.nameValid |= uint16_t(1) << i;
        }
    }
    if (fanEnabled) s.fanValid = read(transport, FanRPM, bytes) && word(bytes, 2, s.fan);
    if (postureEnabled) {
        uint16_t actual = 0; PostureSources sources {};
        bool selected = cache && cache->valid;
        if (selected) s.postureSource = cache->source;
        else {
            const uint16_t capacity = cache ? 24 : 20;
            Command sourcesCommand {0x26, 1, 0, 1, capacity};
            selected = transport.read(sourcesCommand, bytes, capacity, actual) &&
                postureSources(bytes, actual, sources, cache != nullptr) && sources.count >= 1;
            if (selected) {
                s.postureSource = sources.ids[0];
                if (cache) { cache->source = s.postureSource; cache->valid = true; }
            }
        }
        if (selected) {
            Command stateCommand {0x26, 1, 0, 2, 4, s.postureSource, true};
            s.postureValid = read(transport, stateCommand, bytes) && scalar32(bytes, 4, s.postureState);
            if (s.postureValid) s.tabletValid = tabletMode(s.postureSource, s.postureState, s.tablet);
            else if (cache) cache->valid = false;
        }
    }
    return s;
}
// The groups a refresh with this mask settled: STA reporting no battery
// settles BIX and BST as absent.
inline uint32_t settled(uint32_t mask, const Sample &s) {
    if ((mask & ReadPresence) && s.presenceValid && !(s.presence & 0x10)) mask |= ReadInformation | ReadStatus;
    return mask;
}
// The sample the Telemetry dictionary shows: the groups in reads (settled())
// from this refresh, valid flag included; every other group as the last
// refresh that read it left it. A full sweep replaces all of it.
inline void merge(Sample &shown, const Sample &s, uint32_t reads) {
    if (reads & ReadPresence) { shown.presenceValid = s.presenceValid; shown.presence = s.presence; }
    if (reads & ReadInformation) { shown.informationValid = s.informationValid; shown.info = s.info; }
    if (reads & ReadStatus) { shown.statusValid = s.statusValid; shown.bst = s.bst; }
    if (reads & ReadAC) { shown.acValid = s.acValid; shown.ac = s.ac; }
    if (reads & ReadSensors) {
        shown.sensorsValid = s.sensorsValid; shown.sensors = s.sensors; shown.temperatureValid = s.temperatureValid;
        shown.nameValid = s.nameValid;
        for (unsigned i = 0; i < 16; ++i) {
            shown.milliCelsius[i] = s.milliCelsius[i];
            for (unsigned j = 0; j < 18; ++j) shown.names[i][j] = s.names[i][j];
        }
    }
    if (reads & ReadFan) { shown.fanValid = s.fanValid; shown.fan = s.fan; }
    if (reads & ReadPosture) {
        shown.postureValid = s.postureValid; shown.tabletValid = s.tabletValid; shown.tablet = s.tablet;
        shown.postureSource = s.postureSource; shown.postureState = s.postureState;
    }
}
}
#endif
