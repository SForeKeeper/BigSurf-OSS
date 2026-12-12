#include "../TelemetryCore.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace BigSurfSAM;
static void put32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i * 8)); }
static std::vector<uint8_t> bix() {
    std::vector<uint8_t> b(119, 0);
    // Literal ACPI _BIX revision-0 wire fixture: units=mAh, design=5000,
    // full=4800, technology=1, voltage=7600, warning=200, low=100, cycles=42.
    const uint8_t numeric[] = {0, 1,0,0,0, 0x88,0x13,0,0, 0xc0,0x12,0,0, 1,0,0,0,
        0xb0,0x1d,0,0, 0xc8,0,0,0, 0x64,0,0,0, 0x2a,0,0,0};
    memcpy(b.data(), numeric, sizeof(numeric));
    memcpy(b.data()+61, "Surface Battery", 15); memcpy(b.data()+82, "12345678901", 11);
    memcpy(b.data()+93, "LION", 4); memset(b.data()+98, 'X', 21);
    return b;
}
struct Fake final : Transport {
    bool oversize = false, zeroLength = false, fail = false, shortStatus = false, absent = false, unknown = false;
    bool bixRequested = false, bstRequested = false, fanRequested = false, postureArgument = false;
    bool read(const Command &c, uint8_t *p, uint16_t capacity, uint16_t &actual) override {
        actual = 0;
        if (fail) return false;
        if (oversize) { actual = capacity + 1; return true; }
        if (zeroLength) return true;
        std::vector<uint8_t> result;
        assert(c.target == 1);
        if (c.category == 2) {
            assert(c.instance == 1 && !c.hasArgument);
            if (c.command == 1) result = {uint8_t(absent ? 15 : 31),0,0,0};
            else if (c.command == 2) { bixRequested = true; result = bix(); }
            else if (c.command == 3) { bstRequested = true; result = {1,0,0,0, 0x34,0x12,0,0, 0x10,0x27,0,0, 0xb0,0x1d,0,0}; if (shortStatus) result.pop_back(); }
            else { assert(c.command == 13); result = {1,0,0,0}; }
            if (unknown && (c.command == 1 || c.command == 13)) result = {255,255,255,255};
        } else if (c.category == 3) {
            if (c.command == 4) { assert(c.instance == 0); result = {1,128}; }
            else { assert(c.command == 1 && (c.instance == 1 || c.instance == 16)); result = c.instance == 1 ? std::vector<uint8_t>{0xab,0x0a} : std::vector<uint8_t>{0,0}; }
        } else if (c.category == 5) { assert(c.command == 1 && c.instance == 1); fanRequested = true; result = {0x34,0x12}; }
        else { assert(c.category == 0x26 && c.instance == 0); if (c.command == 1) result = {1,0,0,0,0,0,0,0}; else { assert(c.command == 2 && c.hasArgument && c.argument == 0); postureArgument = true; result = {5,0,0,0}; } }
        assert(result.size() <= capacity);
        memcpy(p, result.data(), result.size()); actual = uint16_t(result.size()); return true;
    }
};
int main() {
    { // Literal Linux TMP name reply: three opaque bytes then 18 name bytes.
        uint8_t reply[21] {0x12, 0x34, 0x56, 'T', 'M', 'P', '0', 0};
        char label[18] {};
        assert(sensorName(reply, 21, label) && label[0] == 'T' && label[4] == 0);
        assert(!sensorName(reply, 20, label));
        for (unsigned i = 3; i < 21; ++i) reply[i] = 'X';
        assert(!sensorName(reply, 21, label));
        reply[3] = 0; assert(!sensorName(reply, 21, label));
        reply[3] = 1; assert(!sensorName(reply, 21, label));
    }

    auto b = bix(); Information info {};
    assert(information(b.data(), b.size(), info));
    assert(info.fields[0] == 1 && info.fields[1] == 5000 && info.fields[2] == 4800 && info.fields[4] == 7600 && info.fields[7] == 42);
    assert(!strcmp(info.model, "Surface Battery") && strlen(info.serial) == 11 && strlen(info.manufacturer) == 21);
    for (size_t n=0; n<119; ++n) assert(!information(b.data(),n,info));
    assert(!information(b.data(),120,info) && !information(nullptr,119,info));
    // Linux warns on another _BIX revision but keeps the revision-0 layout.
    b[0] = 1; assert(information(b.data(),119,info)); b[0] = 0;
    put32(b.data()+1, 2); assert(!information(b.data(),119,info));
    put32(b.data()+1, 0); put32(b.data()+5, Unknown); assert(information(b.data(),119,info) && info.fields[1] == Unknown);
    uint64_t micro = 7; assert(!microUnits(Unknown,micro) && micro == 7);
    assert(microUnits(0x80000000U,micro) && micro == 2147483648000ULL);
    const uint8_t bst[] = {7,0,0,0,255,255,255,255, 0,0,0,128, 0,0,0,0}; Status st {};
    assert(status(bst,16,st) && st.state == 7 && st.rate == Unknown && st.remaining == 0x80000000U);
    for (size_t n=0;n<16;++n) assert(!status(bst,n,st)); assert(!status(bst,17,st));
    int32_t temp=0; const uint8_t freezing[] = {0xab,0x0a}, hot[] = {0x9f,0x0b}, zero[] = {0,0}, high[] = {255,255};
    assert(temperature(freezing,2,temp) && temp == 0);
    assert(temperature(hot,2,temp) && temp == 24400);
    assert(temperature(zero,2,temp) && temp == -273100);
    assert(temperature(high,2,temp) && temp == 6280400); // unsigned, no undocumented sentinel
    assert(!temperature(zero,1,temp) && !temperature(zero,3,temp) && !temperature(nullptr,2,temp));
    assert(notification(2,1,1,0x15)==Notification::Information);
    assert(notification(2,1,1,0x16)==Notification::Status);
    assert(notification(2,2,2,0x17)==Notification::AC);
    // Linux matches the SAM registry target (tid 1) and then the instance.
    assert(notification(2,2,1,0x15)==Notification::Ignore); // MASK_TARGET: SAM registry tid 1
    assert(notification(2,1,2,0x16)==Notification::Ignore);
    assert(notification(3,1,1,0x16)==Notification::Ignore);
    assert(notification(2,1,1,0x53)==Notification::Ignore);
    assert(notification(0x26,1,0,3)==Notification::Posture);
    assert(notification(0x26,1,1,3)==Notification::Posture); // any instance
    assert(notification(0x26,2,0,3)==Notification::Ignore);
    PostureSources sources {}; uint8_t list[20] {1,0,0,0,3,0,0,0};
    assert(postureSources(list,8,sources) && sources.count == 1 && sources.ids[0] == 3);
    assert(!postureSources(list,7,sources) && !postureSources(list,20,sources));
    put32(list,0xffffffff); assert(!postureSources(list,4,sources));
    bool tablet=false; assert(tabletMode(0,1,tablet) && tablet); assert(tabletMode(0,3,tablet) && !tablet);
    assert(tabletMode(3,2,tablet) && tablet); assert(!tabletMode(4,1,tablet) && !tabletMode(0,0,tablet));
    Fake f; Sample s = collect(f,true,true);
    assert(s.presenceValid && s.informationValid && s.statusValid && s.acValid && s.ac == 1);
    assert(s.sensors == 0x8001 && s.temperatureValid == 0x8001 && s.milliCelsius[15] == -273100);
    assert(s.fanValid && s.fan == 4660 && s.postureValid && s.tabletValid && s.tablet && f.postureArgument);
    f.shortStatus=true; s=collect(f); assert(!s.statusValid && s.bst.rate == 0 && !s.fanValid);
    Fake absent; absent.absent=true; s=collect(absent); assert(s.presenceValid && !s.informationValid && !s.statusValid && !absent.bixRequested && !absent.bstRequested && s.acValid);
    Fake unknown; unknown.unknown=true; s=collect(unknown); assert(!s.presenceValid && !s.acValid && !unknown.bixRequested);
    Fake fail; fail.fail=true; s=collect(fail,true,true); assert(!s.presenceValid && !s.statusValid && !s.sensorsValid && !s.fanValid && !s.postureValid);
    Fake oversized; oversized.oversize=true; s=collect(oversized,true,true); assert(!s.presenceValid && !s.statusValid && !s.acValid && !s.postureValid);
    Fake empty; empty.zeroLength=true; s=collect(empty,true,true); assert(!s.presenceValid && !s.sensorsValid && !s.fanValid);
    std::puts("PASS: BIX/BST/AC, units/unknowns, unsigned thermal, notification identities, posture, bounded collection/failure reset");
}
