// -sam-smc key table, encodings and cache (#220): SMCKeys.hpp as SMCPlugin.cpp uses it, fed by the
// real TelemetryCore collect() over a fake SAM transport.
#include "../SMCKeys.hpp"
#include "../../../kexts/BigSurfPower/SMCKeys.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
using namespace BigSurfSAM;
static std::string name(uint32_t k) { return std::string{char(k), char(k >> 8), char(k >> 16), char(k >> 24)}; }
// Stats v3.0.26 decoders (SMC/smc.swift getValue): fpe2 (b0 << 6) + (b1 >> 2), sp78 (b0 * 256 + b1) / 256.
static int statsFpe2(const uint8_t *b) { return (int(b[0]) << 6) + (int(b[1]) >> 2); }
static double statsSp78(const uint8_t *b) { return (int(b[0]) * 256 + int(b[1])) / 256.0; }
// SAM replies as the Surface gives them: mask 0x077f, instance n at (2731 + 300 + n) decikelvin, fan 3536 rpm.
struct Fake final : Transport {
    unsigned requests = 0; bool fail = false; uint16_t mask = 0x077f, rpm = 3536, invalidInstance = 0;
    bool read(const Command &c, uint8_t *p, uint16_t capacity, uint16_t &actual) override {
        ++requests; actual = 0;
        if (fail) return false;
        if (c.category == 3 && c.command == 4) { p[0] = uint8_t(mask); p[1] = uint8_t(mask >> 8); actual = 2; return true; }
        if (c.category == 3 && c.command == 1) {
            if (c.instance == invalidInstance) return false;
            const uint16_t dk = uint16_t(2731 + 300 + c.instance); p[0] = uint8_t(dk); p[1] = uint8_t(dk >> 8); actual = 2; return true;
        }
        if (c.category == 5 && c.command == 1) { p[0] = uint8_t(rpm); p[1] = uint8_t(rpm >> 8); actual = 2; return true; }
        (void)capacity; return false;
    }
};
static void encodings() {
    uint8_t b[2];
    smc::fpe2(3536, b); assert(b[0] == 0x37 && b[1] == 0x40 && statsFpe2(b) == 3536);
    smc::fpe2(0, b); assert(!b[0] && !b[1]);
    smc::fpe2(0x3fff, b); assert(statsFpe2(b) == 0x3fff);
    smc::fpe2(70000, b); assert(b[0] == 0xff && b[1] == 0xff);
    // 34.7 C (decikelvin 3078): within 1/256 C below, as Stats reads it.
    smc::sp78(34700, b); assert(b[0] == 0x22 && b[1] == 0xb3);
    const double c = statsSp78(b); assert(c <= 34.7 && c > 34.7 - 1.0 / 256);
    smc::sp78(0, b); assert(!b[0] && !b[1]);
    smc::sp78(-5000, b); assert(b[0] == 0x85 && b[1] == 0x00);   // sign and magnitude, as encodeSp
    smc::sp78(200000, b); assert(b[0] == 0x7f && b[1] == 0xff);
    uint8_t f[16]; smc::fanName(f);
    assert(f[0] == 0 && f[1] == 1 && f[2] == 0x0a && f[3] == 0 && !memcmp(f + 4, "Fan         ", 12));
}
static void table() {
    smc::Key k[smc::MaxKeys];
    const unsigned n = smc::buildKeys(k, 0x077f, true);
    assert(n == 14);
    const char *expect[] = {"F0Ac", "F0ID", "F0Mn", "FNum", "TZ0C", "TZ1C", "TZ2C", "TZ3C", "TZ4C", "TZ5C", "TZ6C", "TZ7C", "TZ8C", "TZ9C"};
    const uint8_t sensor[] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 10};   // instance - 1; instance 8 (bit 7) not advertised
    for (unsigned i = 0; i < n; ++i) assert(name(k[i].name) == expect[i]);
    for (unsigned i = 1; i < n; ++i) assert(smc::order(k[i - 1].name) < smc::order(k[i].name));
    for (unsigned i = 0; i < 10; ++i) assert(k[4 + i].source == smc::Source::Temperature && k[4 + i].sensor == sensor[i] && k[4 + i].type == smc::Sp78 && k[4 + i].size == 2);
    assert(k[0].type == smc::Fpe2 && k[0].size == 2 && k[1].type == smc::Fds && k[1].size == 16);
    assert(k[2].type == smc::Fpe2 && k[3].type == smc::Ui8 && k[3].size == 1);
    for (unsigned i = 0; i < n; ++i) assert(name(k[i].name) != "F0Mx");
    // More than ten advertised sensors: the first ten by instance; none advertised: fan keys only.
    assert(smc::buildKeys(k, 0xffff, false) == 10 && k[9].sensor == 9 && name(k[9].name) == "TZ9C");
    assert(smc::buildKeys(k, 0, true) == 4);
    assert(smc::buildKeys(k, 0, false) == 0);
    // FNum overrides VirtualSMC's stock key: loadPlugin erases it from our storage, which frees the
    // array only if it empties. It must never be the only key.
    for (uint16_t mask : {uint16_t(0), uint16_t(1), uint16_t(0x077f)}) for (bool fan : {false, true}) {
        const unsigned m = smc::buildKeys(k, mask, fan);
        unsigned stock = 0;
        for (unsigned i = 0; i < m; ++i) stock += name(k[i].name) == "FNum";
        assert(!stock || m > stock);
    }
    // VirtualSMC 1.3.8 stock keys (Info.plist Keystore Generic): only FNum is overridden.
    const char *stockKeys[] = {"FNum", "MSTc", "MSTf", "MSTm", "BATP", "LsNM", "MSTg", "MSTe", "MSTi", "MSTj"};
    // BigSurfPower -bsp-smc's widest table: no key in common (a second override of a stock key panics
    // VirtualSMC; a duplicate new key would hide one plugin's value).
    bsp::smc::Key power[bsp::smc::MaxKeys];
    const unsigned p = bsp::smc::buildKeys(power, 8, true, true);
    std::set<std::string> theirs;
    for (unsigned i = 0; i < p; ++i) theirs.insert(name(power[i].name));
    const unsigned m = smc::buildKeys(k, 0xffff, true);
    for (unsigned i = 0; i < m; ++i) {
        assert(!theirs.count(name(k[i].name)));
        for (const char *s : stockKeys) assert(name(k[i].name) == "FNum" || name(k[i].name) != s);
    }
}
static void cache() {
    Fake sam; smc::Cache c {}; smc::Key k[smc::MaxKeys];
    Sample s = collect(sam, true, false, false);
    const unsigned pollRequests = sam.requests;
    assert(pollRequests == 1 + 1 + 1 + 10 + 1);   // presence, AC, mask, ten sensors, fan: collect() as without -sam-smc
    const unsigned n = smc::buildKeys(k, s.sensors, true);
    uint8_t b[16];
    // Before the first poll every value reads 0; constants read their value.
    smc::read(k[0], c, 1, b); assert(!b[0] && !b[1]);
    smc::read(k[3], c, 1, b); assert(b[0] == 1);
    smc::read(k[4], c, 1, b); assert(!b[0] && !b[1]);
    const uint64_t now = 1000, stale = 95;
    smc::publish(c, s, now, stale);
    // Operation budget: SMC reads never reach SAM.
    for (unsigned r = 0; r < 1000; ++r) for (unsigned i = 0; i < n; ++i) smc::read(k[i], c, now + 1, b);
    assert(sam.requests == pollRequests && c.reads == 3 + 1000ULL * n);
    smc::read(k[0], c, now + 1, b); assert(statsFpe2(b) == 3536);
    for (unsigned i = 4; i < n; ++i) {
        smc::read(k[i], c, now + 1, b);
        const unsigned instance = k[i].sensor + 1U;
        const double expect = (300 + int(instance)) / 10.0;   // SAM: (decikelvin - 2731) / 10 C
        assert(statsSp78(b) <= expect && statsSp78(b) > expect - 0.01);
    }
    smc::read(k[1], c, now + 1, b); assert(!memcmp(b + 4, "Fan", 3));
    // A sensor the EC fails reads 0 (Stats drops it); the others keep their value.
    sam.invalidInstance = 2; s = collect(sam, true, false, false); smc::publish(c, s, now, stale);
    smc::read(k[5], c, now + 1, b); assert(!b[0] && !b[1]);
    smc::read(k[4], c, now + 1, b); assert(statsSp78(b) > 30);
    // Fan read failed: F0Ac 0, FNum stays 1.
    sam.invalidInstance = 0; sam.rpm = 0; s = collect(sam, true, false, false); smc::publish(c, s, now, stale);
    smc::read(k[0], c, now + 1, b); assert(!b[0] && !b[1]);
    // Stale: three missed polls.
    s = collect(sam, true, false, false); smc::publish(c, s, now, stale);
    smc::read(k[6], c, now + stale - 1, b); assert(statsSp78(b) > 30);
    smc::read(k[6], c, now + stale, b); assert(!b[0] && !b[1]);
    // Transport gone (publishUnavailable / epoch discard / stop): everything 0 at once.
    smc::publish(c, s, now, stale); smc::invalidate(c);
    for (unsigned i = 0; i < n; ++i) {
        smc::read(k[i], c, now + 1, b);
        if (k[i].source == smc::Source::Temperature || k[i].source == smc::Source::FanActual) assert(!b[0] && !b[1]);
    }
    smc::read(k[3], c, now + 1, b); assert(b[0] == 1);
    // A failed poll (no sensor mask): nothing valid.
    sam.fail = true; s = collect(sam, true, false, false); smc::publish(c, s, now, stale);
    smc::read(k[4], c, now + 1, b); assert(!b[0] && !b[1]);
}
int main() {
    encodings(); table(); cache();
    puts("PASS: -sam-smc fpe2/sp78/{fds} encodings as Stats decodes them, key table against the 0x077f mask, no key shared with BigSurfPower or overriding a stock key but FNum, SMC reads issue no SAM request, invalid/stale/unavailable read 0");
}
