// SPDX-License-Identifier: MIT
// Host tests of the S0ix sleep trace (S0ixTrace.hpp): the wake classification the boot CPU's readings feed, and
// the order in which the record is stored around the PEPD _DSM calls that S0ixFirmware.hpp's enterPepd and
// leavePepd make.
#include "../S0ixTrace.hpp"
#include <cassert>
#include <vector>

using namespace bsp::s0ix;

namespace {
CpuBoundary returned() {
    CpuBoundary cpu;
    cpu.result = "mwait_returned";
    cpu.vectorsValid = true;
    cpu.pm1Valid = true;
    return cpu;
}

void set(CpuBoundary &cpu, unsigned vector) { cpu.vectors[vector / 32] |= 1U << (vector % 32); }
void gpe(CpuBoundary &cpu, unsigned number, bool enabled) {
    cpu.gpeStatus[number / 32] |= 1U << (number % 32);
    if (enabled) cpu.gpeEnable[number / 32] |= 1U << (number % 32);
}

void wakeSources() {
    // A build without the InterruptStats callback has no vector reading.
    CpuBoundary cpu = returned();
    cpu.vectorsValid = false;
    assert(classifyWake(cpu).source == WakeSource::Unknown);

    // Power key or Surface Aggregator wake pin: the GPI5 controller's GSI 14.
    cpu = returned();
    set(cpu, 0x4e);
    Wake wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Gpio && wake.stray == 0);

    // Lid opened: SCI with GPE 0x2e set and enabled. A PME that latched at the same time does not take its place.
    cpu = returned();
    set(cpu, 0x49);
    gpe(cpu, 0x2e, true);
    gpe(cpu, 0x6d, true);
    wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Lid && wake.detail == 0x2e);

    // RTC alarm: PM1 status and enable bit 10. The wake status bit (15) has no enable and is not an event.
    cpu = returned();
    set(cpu, 0x49);
    cpu.pm1Status = 0x8400;
    cpu.pm1Enable = 0x0420;
    wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Pm1 && wake.detail == 10);

    // A PME from a device in D3 (the xHCI's PME_B0, GPE 0x6d). A status bit whose enable is clear is skipped.
    cpu = returned();
    set(cpu, 0x49);
    gpe(cpu, 0x05, false);
    gpe(cpu, 0x6d, true);
    wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Gpe && wake.detail == 0x6d);

    // An SCI whose cause was already cleared, or is only latched without enable.
    cpu = returned();
    set(cpu, 0x49);
    gpe(cpu, 0x05, false);
    cpu.pm1Status = 0x0100;
    assert(classifyWake(cpu).source == WakeSource::SciUnexplained);

    // A device MSI or a local APIC source that was left enabled: it ends the sleep with no wake route pending.
    cpu = returned();
    set(cpu, 0xd1);
    set(cpu, 0x72);
    wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Stray && wake.detail == 0x72 && wake.stray == 0x72);

    // The same stray vector beside a real key press is still reported.
    set(cpu, 0x4e);
    wake = classifyWake(cpu);
    assert(wake.source == WakeSource::Gpio && wake.stray == 0x72);

    // The wait ended on something that left no vector (interrupt_pending is decided before MWAIT).
    cpu = returned();
    assert(classifyWake(cpu).source == WakeSource::NoVector);
}

// The PEPD AML: records each call, and fails or "stops the machine" at a chosen one.
struct Firmware {
    std::vector<unsigned> calls;
    unsigned fail {};
    static unsigned id(DsmVendor vendor, unsigned fn) { return vendor == DsmVendor::Intel ? fn : fn + 10; }
    bool operator()(DsmVendor vendor, unsigned fn) {
        calls.push_back(id(vendor, fn));
        return id(vendor, fn) != fail;
    }
};

// The variable store: what the record said at each write, and how many AML calls had run by then.
struct Store {
    struct Entry { TraceStage stage; unsigned step; bool returned; size_t callsBefore; };
    Firmware &firmware;
    std::vector<Entry> entries;
    void operator()(const Trace &trace) {
        entries.push_back({trace.stage, Firmware::id(trace.stepVendor, trace.stepFunction), trace.stepReturned,
                           firmware.calls.size()});
    }
};

void storedBeforeEachCall() {
    const DsmMasks full {0x7f, 0x3ff};
    Trace trace;
    trace.boot = 0x1234;
    begin(trace, 3);
    assert(trace.boot == 0x1234 && trace.cycle == 3 && trace.stage == TraceStage::None);

    Firmware firmware;
    Store store {firmware, {}};
    TracedDsm<Firmware, Store> entering {trace, TraceStage::Entering, firmware, store};
    uint32_t attempted = 0;
    assert(enterPepd(full, attempted, entering));
    // Linux acpi_s2idle_prepare_late order, and one stored record per call, written before the call ran.
    const std::vector<unsigned> entry {3, 13, 17, 15, 5};
    assert(firmware.calls == entry && store.entries.size() == entry.size());
    for (size_t i = 0; i < entry.size(); ++i) {
        const auto &e = store.entries[i];
        assert(e.stage == TraceStage::Entering && e.step == entry[i] && !e.returned && e.callsBefore == i);
    }
    assert(trace.stepReturned);

    // The wake: readings first, then the exit calls, each stored before it runs.
    CpuBoundary cpu = returned();
    set(cpu, 0x4e);
    cpu.slpS0After = 77;
    markWoke(trace, cpu);
    assert(trace.stage == TraceStage::Woke && trace.cpuValid && trace.wake.source == WakeSource::Gpio &&
           trace.cpu.slpS0After == 77);
    firmware.calls.clear();
    store.entries.clear();
    TracedDsm<Firmware, Store> leaving {trace, TraceStage::Leaving, firmware, store};
    assert(leavePepd(full, attempted, true, leaving));
    const std::vector<unsigned> exit {6, 16, 19, 18, 14, 4};
    assert(firmware.calls == exit && store.entries.size() == exit.size());
    for (size_t i = 0; i < exit.size(); ++i)
        assert(store.entries[i].stage == TraceStage::Leaving && store.entries[i].step == exit[i] &&
               store.entries[i].callsBefore == i);

    // A new cycle drops the old readings and keeps the boot nonce.
    begin(trace, 4);
    assert(trace.boot == 0x1234 && trace.cycle == 4 && !trace.cpuValid && trace.wake.source == WakeSource::Unknown);
}

// The Modern Standby entry call (Microsoft function 7) returns an AML error: the last stored record names that
// call as started and not returned, which is also what a machine that stops inside the call leaves behind.
void failedEntryCall() {
    const DsmMasks full {0x7f, 0x3ff};
    Trace trace;
    begin(trace, 1);
    Firmware firmware;
    firmware.fail = 17;
    Store store {firmware, {}};
    TracedDsm<Firmware, Store> entering {trace, TraceStage::Entering, firmware, store};
    uint32_t attempted = 0;
    assert(!enterPepd(full, attempted, entering));
    assert(attempted == 7 && store.entries.size() == 3);
    assert(store.entries.back().step == 17 && !store.entries.back().returned);
    assert(trace.stepVendor == DsmVendor::Microsoft && trace.stepFunction == 7 && trace.stepReturned);
}
}

int main() {
    wakeSources();
    storedBeforeEachCall();
    failedEntryCall();
}
