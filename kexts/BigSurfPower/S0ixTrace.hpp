// SPDX-License-Identifier: MIT
#pragma once
// The S0ix sleep trace: how far one type-7 sleep cycle got and what woke it, kept where a reset or a power-off
// during the cycle leaves it readable at the next boot.
//
// BigSurfS0ixPlatform (S0ixPlatform.cpp) owns one Trace per boot and stores its text in the NVRAM variable
// bigsurf-s0ix-trace at every stage that runs in thread context: before each PEPD _DSM call, once the platform
// is prepared, first thing in the wake action, and once the wake action is done. The variable keeps the last
// cycle until the next one starts; `nvram bigsurf-s0ix-trace` reads it.
//
// Why NVRAM and not a CMOS byte: on the Surface Pro 11 the standard CMOS bank does not keep a RAM byte across a
// boot. ResumeTrace's byte at index 0x6c read back correctly within the boot that wrote it and read 0xff at the
// next boot, after a warm reset and after a boot from the power button (macOS 25G241). The NVRAM variable of
// that trace survived both.
//
// What the trace cannot mark: between the Prepared write and the Woke write the APs are parked and the boot CPU
// waits with interrupts off inside XNU's acpi_idle_kernel, where a variable write through IODTNVRAM is not
// callable. A cycle that ends there leaves stage Prepared. The PMC's SLP_S0 residency counter covers that
// interval by itself: it keeps counting across a reset (S0ixHandoff.hpp slpS0Ticks), so the next boot's reading
// minus slpS0Before is the residency the lost cycle reached.
#include "S0ixFirmware.hpp"
#include "S0ixHandoff.hpp"

namespace bsp { namespace s0ix {

enum class TraceStage : uint8_t {
    None,
    Entering,      // a PEPD entry _DSM call is in flight or has returned; `step` names it
    EntryAborted,  // an entry call failed and the attempted ones were reversed; no sleep follows
    Prepared,      // PEPD entered, LTRs ignored; the CPUs park next
    Woke,          // the wake action started: the boot CPU returned and the APs restarted
    Leaving,       // a PEPD exit _DSM call is in flight or has returned; `step` names it
    Resumed,       // the wake action finished; the power tree wakes next (ResumeTrace's wake-will follows)
};

inline const char *name(TraceStage stage) {
    switch (stage) {
    case TraceStage::None: return "none";
    case TraceStage::Entering: return "entering";
    case TraceStage::EntryAborted: return "entry-aborted";
    case TraceStage::Prepared: return "prepared";
    case TraceStage::Woke: return "woke";
    case TraceStage::Leaving: return "leaving";
    case TraceStage::Resumed: return "resumed";
    }
    return "none";
}

// IO-APIC vectors of the two routes the boot CPU waits on: AppleAPIC adds the GSI to its base vector 0x40
// (S0ixPlatform.cpp primaryApic checks the base). GSI 14 is the GPI5 controller's interrupt, shared by the power
// key (pin 28) and the Surface Aggregator wake pin (pin 40); BigSurfGPIO's readout tells the two apart.
constexpr unsigned SciVector = 0x40 + SciGsi, GpioVector = 0x40 + ButtonGsi;

enum class WakeSource : uint8_t {
    Unknown,        // no vector reading
    Gpio,           // GSI 14: power key or Surface Aggregator wake pin
    Lid,            // SCI with the lid GPE set and enabled
    Pm1,            // SCI with an enabled PM1 fixed event; detail = its bit (8 power button, 10 RTC)
    Gpe,            // SCI with another enabled GPE; detail = its number
    SciUnexplained, // SCI pending with no enabled status bit set at the return
    Stray,          // only vectors that are neither route; detail = the lowest one
    NoVector,       // the wait ended with no vector pending
};

inline const char *name(WakeSource source) {
    switch (source) {
    case WakeSource::Unknown: return "unknown";
    case WakeSource::Gpio: return "gpio";
    case WakeSource::Lid: return "lid";
    case WakeSource::Pm1: return "pm1";
    case WakeSource::Gpe: return "gpe";
    case WakeSource::SciUnexplained: return "sci";
    case WakeSource::Stray: return "stray";
    case WakeSource::NoVector: return "no-vector";
    }
    return "unknown";
}

struct Wake {
    WakeSource source {};
    uint16_t detail {};
    // Lowest pending vector that is neither wake route, 0 if none. The boot CPU waits with interrupts off and
    // MWAIT's interrupt break, so any pending vector ends the sleep: a local APIC source or a device MSI that
    // was left enabled shows here even when a wake route is pending as well.
    uint8_t stray {};
};

inline bool vectorSet(const uint32_t (&vectors)[8], unsigned vector) {
    return (vectors[vector / 32] >> (vector % 32)) & 1;
}

// Names the wake from the boot CPU's readings at its return. Linux decides the same question in
// acpi_s2idle_wake (fixed events, then GPEs) before it lets an SCI end suspend-to-idle; here the sleep has
// already ended, and the result only says why.
inline Wake classifyWake(const CpuBoundary &cpu) {
    Wake wake;
    if (!cpu.vectorsValid) return wake;
    for (unsigned vector = 0; vector < 256 && !wake.stray; ++vector)
        if (vector != SciVector && vector != GpioVector && vectorSet(cpu.vectors, vector)) wake.stray = uint8_t(vector);
    if (vectorSet(cpu.vectors, GpioVector)) {
        wake.source = WakeSource::Gpio;
    } else if (vectorSet(cpu.vectors, SciVector)) {
        wake.source = WakeSource::SciUnexplained;
        const uint16_t fixed = cpu.pm1Valid ? uint16_t(cpu.pm1Status & cpu.pm1Enable) : 0;
        const auto pendingGpe = [&](unsigned gpe) {
            return (cpu.gpeStatus[gpe / 32] & cpu.gpeEnable[gpe / 32] & (1U << (gpe % 32))) != 0;
        };
        if (pendingGpe(LidGpe)) {
            wake.source = WakeSource::Lid;
            wake.detail = LidGpe;
        } else if (fixed) {
            wake.source = WakeSource::Pm1;
            wake.detail = uint16_t(__builtin_ctz(fixed));
        } else {
            for (unsigned gpe = 0; gpe < 32 * Gpe0Words; ++gpe) {
                if (!pendingGpe(gpe)) continue;
                wake.source = WakeSource::Gpe;
                wake.detail = uint16_t(gpe);
                break;
            }
        }
    } else if (wake.stray) {
        wake.source = WakeSource::Stray;
        wake.detail = wake.stray;
    } else {
        wake.source = WakeSource::NoVector;
    }
    return wake;
}

// One cycle's record. Written by the sleep and wake platform actions, which do not overlap, and by the alive
// timer between a wake and the next sleep (S0ixPlatform.cpp stops the timer before a sleep action starts).
struct Trace {
    uint32_t boot {};          // nonce of this boot, also in the BigSurfS0ixPlatform registry dictionary: a
                               // record with another nonce is from an earlier boot
    uint32_t cycle {};
    TraceStage stage {};
    DsmVendor stepVendor {};   // the _DSM call last started, valid in Entering and Leaving and after them
    uint8_t stepFunction {};
    bool stepReturned {};      // that call came back (false in a stored record: the machine stopped inside it)
    uint32_t attempted {};     // enterPepd's attempted bits
    uint32_t entryRc {}, exitRc {};
    uint32_t ltrSaved {};      // LTR_IGN before the hold
    uint16_t ipuPmcsr {0xffff}, npuPmcsr {0xffff};   // at the sleep action
    uint32_t slpS0Before {};   // PMC counter at Prepared
    bool cpuValid {};          // cpu and wake hold this cycle's readings (from Woke on)
    CpuBoundary cpu {};
    Wake wake {};
    uint32_t aliveSeconds {};  // whole seconds the kernel kept running after Resumed, counted to AliveSeconds
};

// The alive count stops here. XNU suspends its spinlock, TLB-shootdown and cross-call timeouts for the first
// 5 s after a deep-idle wake (machine_timeout_suspended, ml_recent_wake in osfmk/i386/acpi.c), so a machine
// that stops at 5 s points at a CPU that was already stuck at the wake; 10 s covers that with margin.
constexpr uint32_t AliveSeconds = 10;

inline void begin(Trace &trace, uint32_t cycle) {
    const uint32_t boot = trace.boot;
    trace = Trace {};
    trace.boot = boot;
    trace.cycle = cycle;
}

// Wraps the _DSM invoker enterPepd and leavePepd drive, so that the stored record names a call before the AML
// runs: a machine that stops inside a call leaves that call with stepReturned false. Persist is called with the
// trace before each call; the return of the last call is stored by the caller's next stage write.
template<class Invoke, class Persist>
struct TracedDsm {
    Trace &trace;
    TraceStage stage;
    Invoke &invoke;
    Persist &persist;

    bool operator()(DsmVendor vendor, unsigned function) {
        trace.stage = stage;
        trace.stepVendor = vendor;
        trace.stepFunction = uint8_t(function);
        trace.stepReturned = false;
        persist(trace);
        const bool ok = invoke(vendor, function);
        trace.stepReturned = true;
        return ok;
    }
};

inline void markWoke(Trace &trace, const CpuBoundary &cpu) {
    trace.stage = TraceStage::Woke;
    trace.cpu = cpu;
    trace.wake = classifyWake(cpu);
    trace.cpuValid = true;
}

} }
