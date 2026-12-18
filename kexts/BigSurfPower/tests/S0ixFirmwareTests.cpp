// SPDX-License-Identifier: MIT
#include "../S0ixFirmware.hpp"
#include <cassert>
#include <cstring>
#include <vector>

using namespace bsp::s0ix;

namespace {
void sleepParameters() {
    uint8_t data[SleepParametersLength] {2, 0, 0, 0, 7};
    assert(finalDeepIdle(data, sizeof(data), 7, true));
    assert(!finalDeepIdle(data, sizeof(data), 7, false));
    assert(!finalDeepIdle(data, sizeof(data), 2, true));
    assert(!finalDeepIdle(nullptr, sizeof(data), 7, true));
    assert(!finalDeepIdle(data, sizeof(data) - 1, 7, true));
    data[4] = 1;
    assert(!finalDeepIdle(data, sizeof(data), 7, true));
    data[4] = 7;
    data[0] = 1;
    assert(!finalDeepIdle(data, sizeof(data), 7, true));
}

void fixChecksum(uint8_t (&table)[276]) {
    table[9] = 0;
    uint8_t checksum = 0;
    for (auto value : table) checksum -= value;
    table[9] = checksum;
}

void wakeRoutes() {
    uint8_t fadt[276] {};
    std::memcpy(fadt, "FACP", 4);
    bsp::firmware::put32(fadt + 4, sizeof(fadt));
    fadt[46] = 9;
    bsp::firmware::put32(fadt + 80, 0x1860);
    fadt[92] = 0x20;
    bsp::firmware::put32(fadt + 112, LowPowerS0);
    fadt[220] = fadt[223] = 1;
    bsp::firmware::put32(fadt + 224, 0x1860);
    fixChecksum(fadt);
    assert(surfaceWakeFadt(fadt, sizeof(fadt)));
    fadt[224] ^= 1;
    fixChecksum(fadt);
    assert(!surfaceWakeFadt(fadt, sizeof(fadt)));
    fadt[224] ^= 1;
    fadt[46] = 14;
    fixChecksum(fadt);
    assert(!surfaceWakeFadt(fadt, sizeof(fadt)));

    uint8_t route[8] {14, 0, 0, 0, 7};
    assert(surfaceButtonSpecifier(route, sizeof(route)));
    assert(!surfaceButtonSpecifier(route, sizeof(route) - 1));
    route[4] = 5;
    assert(!surfaceButtonSpecifier(route, sizeof(route)));
}

struct Recorder {
    std::vector<unsigned> calls;
    unsigned fail {};
    bool operator()(DsmVendor vendor, unsigned fn) {
        unsigned n = vendor == DsmVendor::Intel ? fn : fn + 10;
        calls.push_back(n);
        return n != fail;
    }
};

void firmwareTransitions() {
    DsmMasks full {0x7f, 0x3ff};
    assert(canEnterPepd(full));
    uint32_t attempted = 0;
    Recorder io;
    assert(enterPepd(full, attempted, io));
    assert(attempted == 31);
    assert((io.calls == std::vector<unsigned> {3, 13, 17, 15, 5}));
    io.calls.clear();
    assert(leavePepd(full, attempted, true, io));
    assert((io.calls == std::vector<unsigned> {6, 16, 19, 18, 14, 4}));

    io.calls.clear();
    io.fail = 17;
    assert(!enterPepd(full, attempted, io));
    assert(attempted == 7);
    assert((io.calls == std::vector<unsigned> {3, 13, 17}));
    io.calls.clear();
    io.fail = 18;
    assert(!leavePepd(full, attempted, false, io));
    assert((io.calls == std::vector<unsigned> {18, 14, 4}));

    const DsmMasks subset {0x11, 0x319};
    assert(canEnterPepd(subset));
    io.calls.clear();
    io.fail = 0;
    assert(enterPepd(subset, attempted, io));
    assert(attempted == 2);
    assert((io.calls == std::vector<unsigned> {13}));
    io.calls.clear();
    assert(leavePepd(subset, attempted, true, io));
    assert((io.calls == std::vector<unsigned> {19, 18, 14, 4}));

    assert(!canEnterPepd({1U << 3, 0}));
    assert(!canEnterPepd({0, 0}));
}
}

// Display sleep runs only the applicable PEPD pairs. Firmware can fail after changing a GPIO;
// the failed entry still has an inverse, and a failed inverse is retried before the next entry.
static void displayTransitions() {
    DisplayPepd cycle;
    const DsmMasks full {0x7f, 0x3ff};
    Recorder io;
    assert(cycle.enter(full, io) && cycle.pending == 23);
    assert(cycle.leave(io) && !cycle.pending);
    assert((io.calls == std::vector<unsigned>{3, 13, 17, 5, 6, 19, 18, 14, 4}));
    io.calls.clear();
    io.fail = 17;
    assert(!cycle.enter(full, io) && cycle.pending == 7);
    io.fail = 14;
    assert(!cycle.leave(io) && cycle.pending == 2);
    assert((io.calls == std::vector<unsigned>{3, 13, 17, 19, 18, 14, 4}));
    io.calls.clear();
    io.fail = 0;
    assert(cycle.enter({0x18, 0}, io));
    assert(cycle.leave(io) && !cycle.pending);
    assert((io.calls == std::vector<unsigned>{14, 3, 4}));
    io.calls.clear();
    // Intel 5/6 failure at entry still retains bit 4 (16) so exit clears DPOF first before MS 9/8/4 and Intel 4.
    io.fail = 5;
    assert(!cycle.enter(full, io) && cycle.pending == 23);
    io.fail = 6;
    assert(!cycle.leave(io) && cycle.pending == 16);
    assert((io.calls == std::vector<unsigned>{3, 13, 17, 5, 6, 19, 18, 14, 4}));
    io.calls.clear();
    io.fail = 0;
    assert(cycle.leave(io) && !cycle.pending);
    assert((io.calls == std::vector<unsigned>{6}));
    io.calls.clear();
    assert(cycle.enter(full, io));
    io.fail = 19;
    assert(!cycle.leave(io) && cycle.pending == 4);
    io.fail = 18;
    assert(!cycle.leave(io) && cycle.pending == 4);
    io.fail = 0;
    assert(cycle.leave(io) && !cycle.pending);
    assert((io.calls == std::vector<unsigned>{3, 13, 17, 5, 6, 19, 14, 4, 19, 18, 19, 18}));
    io.calls.clear();
    assert(!cycle.enter({0, 1U << 7}, io) && io.calls.empty());
    assert(cycle.enter({0, 0}, io) && cycle.leave(io) && !cycle.pending && io.calls.empty());
}

int main() {
    displayTransitions();
    sleepParameters();
    wakeRoutes();
    firmwareTransitions();
}
