// SMC keys for the SAM fan and thermal sensors under -sam-smc.
// key table, value encodings and the cache the SMC read callback reads. Pure; SMCPlugin.cpp holds the
// VirtualSMC side. A key read only loads this cache: it never issues a SAM request (VirtualSMC runs
// readAccess inside its emulated MMIO/PMIO handling, where nothing may block). The cache is written
// by SAMTelemetry::refresh on the telemetry work loop, i.e. by the existing 30 s poll and its events.
#ifndef BIGSURF_SAM_SMC_KEYS_HPP
#define BIGSURF_SAM_SMC_KEYS_HPP
#include <stdint.h>
#include <stddef.h>
#include "TelemetryCore.hpp"
namespace BigSurfSAM { namespace smc {
// VirtualSMCSDK/AppleSmc.h SMC_MAKE_IDENTIFIER outside EFI: the four characters in memory order.
constexpr uint32_t key(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 | uint32_t(uint8_t(s[3])) << 24;
}
constexpr uint32_t Ui8 = key("ui8 "), Fpe2 = key("fpe2"), Sp78 = key("sp78"), Fds = key("{fds");
// VirtualSMCKeyValue::compare (kern_keyvalue.hpp): order of the byte-swapped key, i.e. by name.
inline uint32_t order(uint32_t k) { return __builtin_bswap32(k); }
enum class Source : uint8_t { FanCount, FanName, FanActual, FanMinimum, Temperature };
struct Key { uint32_t name, type; uint8_t size; Source source; uint8_t sensor; };
// Stats v3.0.26 lists TZ0C..TZ9C as "Thermal zone 1..n" in key order (values.swift "TZ%C", all
// platforms; readers.swift expands % over 0..9). The SAM sensors are the platform's ACPI thermal
// zones: SSDT16 creates TZ0n (_UID n, _STR RTS1..8 / VTS1..4) only when TZSM bit n-1 is set, the
// same bit SAM's TC 3 CID 4 mask has for instance n. Advertised sensors take TZ0C.. in instance order.
constexpr unsigned MaxTemperatureKeys = 10, MaxKeys = 4 + MaxTemperatureKeys;
// Fan keys (only when the fan is polled): FNum ui8 1 (overrides VirtualSMC's stock FNum 0), F0Ac fpe2
// (the type VirtualSMC's SuperIO/Dell fan plugins use; Stats decodes fpe2 and flt), F0ID {fds} "Fan"
// (Stats reads only {fds}), F0Mn fpe2 0 (the fan stops at idle: FanRPM 0 in every idle capture). No
// F0Mx: SAM reports no maximum (Linux surface_fan reads only TC 5 CID 1), and without it Stats prints
// RPM instead of a percentage of a guessed maximum. Returned sorted, as VirtualSMC requires.
inline unsigned buildKeys(Key *out, uint16_t availableSensors, bool fan) {
    unsigned n = 0;
    if (fan) {
        out[n++] = Key {key("F0Ac"), Fpe2, 2, Source::FanActual, 0};
        out[n++] = Key {key("F0ID"), Fds, 16, Source::FanName, 0};
        out[n++] = Key {key("F0Mn"), Fpe2, 2, Source::FanMinimum, 0};
        out[n++] = Key {key("FNum"), Ui8, 1, Source::FanCount, 0};
    }
    unsigned t = 0;
    for (uint8_t i = 0; i < 16 && t < MaxTemperatureKeys; ++i) {
        if (!(availableSensors & (1U << i))) continue;
        const char name[5] = {'T', 'Z', char('0' + t++), 'C', 0};
        out[n++] = Key {key(name), Sp78, 2, Source::Temperature, i};
    }
    return n;
}
// fpe2: unsigned 14.2 fixed point, big endian (VirtualSMCAPI::encodeIntFp; Stats fromFPE2).
inline void fpe2(uint32_t rpm, uint8_t out[2]) {
    const uint32_t bits = rpm > 0x3fff ? 0xffff : rpm << 2;
    out[0] = uint8_t(bits >> 8); out[1] = uint8_t(bits);
}
// sp78: sign and magnitude with 8 fraction bits, big endian (VirtualSMCAPI::encodeSp, as BigSurfPower's
// sp78), from the SAM reading in milli-degrees C (decikelvin - 2731, x 100), truncated.
inline void sp78(int32_t milliCelsius, uint8_t out[2]) {
    const bool negative = milliCelsius < 0;
    const uint64_t magnitude = uint64_t(negative ? -int64_t(milliCelsius) : int64_t(milliCelsius)) * 256 / 1000;
    const uint16_t bits = uint16_t((magnitude > 0x7fff ? 0x7fff : magnitude) | (negative ? 0x8000 : 0));
    out[0] = uint8_t(bits >> 8); out[1] = uint8_t(bits);
}
// {fds}: type, zone, location, reserved, 12-character function name (VirtualSMC SMCDellSensors
// FanTypeDescStruct). Header bytes as MacBookAir7,2's F0ID (00 01 0a 00); the name is space padded
// because Stats trims only whitespace.
inline void fanName(uint8_t out[16]) {
    const uint8_t header[4] = {0x00, 0x01, 0x0a, 0x00};
    const char name[] = "Fan";
    for (unsigned i = 0; i < 4; ++i) out[i] = header[i];
    for (unsigned i = 0; i < 12; ++i) out[4 + i] = i < sizeof(name) - 1 ? uint8_t(name[i]) : uint8_t(' ');
}
// Written on the telemetry work loop, read from any context with relaxed atomics. A read that mixes
// two polls returns values from one of them for each key, which is what a later read would show.
struct Cache {
    int32_t milliCelsius[16];
    uint32_t valid;       // bit i: sensor i read this poll; bit 16: the fan RPM read this poll
    uint32_t rpm;
    uint64_t freshUntil;  // mach absolute time; 0 = nothing valid
    uint64_t reads;
};
constexpr uint32_t FanValid = 1U << 16;
// Three missed 30 s polls make every value read as 0, as for a sensor the EC reports invalid.
constexpr uint64_t StaleNS = 95000000000ULL;
inline void publish(Cache &c, const Sample &s, uint64_t now, uint64_t staleAbs) {
    for (unsigned i = 0; i < 16; ++i) __atomic_store_n(&c.milliCelsius[i], s.milliCelsius[i], __ATOMIC_RELAXED);
    __atomic_store_n(&c.rpm, uint32_t(s.fan), __ATOMIC_RELAXED);
    const uint32_t valid = (s.sensorsValid ? uint32_t(s.temperatureValid) : 0) | (s.fanValid ? FanValid : 0);
    __atomic_store_n(&c.valid, valid, __ATOMIC_RELAXED);
    __atomic_store_n(&c.freshUntil, now + staleAbs, __ATOMIC_RELEASE);
}
inline void invalidate(Cache &c) {
    __atomic_store_n(&c.freshUntil, uint64_t(0), __ATOMIC_RELEASE);
    __atomic_store_n(&c.valid, uint32_t(0), __ATOMIC_RELAXED);
}
// The SMC read: writes key.size bytes. An invalid or stale value reads as 0 (Stats drops a
// temperature of 0 and shows a fan at 0 RPM); the constant keys always read their value.
inline void read(const Key &k, Cache &c, uint64_t now, uint8_t *out) {
    __atomic_fetch_add(&c.reads, uint64_t(1), __ATOMIC_RELAXED);
    for (unsigned i = 0; i < k.size; ++i) out[i] = 0;
    const bool fresh = now < __atomic_load_n(&c.freshUntil, __ATOMIC_ACQUIRE);
    const uint32_t valid = fresh ? __atomic_load_n(&c.valid, __ATOMIC_RELAXED) : 0;
    switch (k.source) {
    case Source::FanCount: out[0] = 1; break;
    case Source::FanName: fanName(out); break;
    case Source::FanMinimum: break;
    case Source::FanActual: if (valid & FanValid) fpe2(__atomic_load_n(&c.rpm, __ATOMIC_RELAXED), out); break;
    case Source::Temperature:
        if (k.sensor < 16 && (valid & (1U << k.sensor))) sp78(__atomic_load_n(&c.milliCelsius[k.sensor], __ATOMIC_RELAXED), out);
        break;
    }
}
} }
#endif
