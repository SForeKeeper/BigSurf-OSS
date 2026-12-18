#pragma once
#include <stdint.h>

namespace bsp { namespace s0ix {

// XNU pre-sleep and post-resume actions. The cluster power-down lock spans both.
bool armCpuSleep();
void finishCpuSleep();
void resumeCpuRuntime(bool firmwareRestored);

// The PMC's LTR_IGN hold around a sleep (S0ix.hpp holdLtr/releaseLtr). Thread context, from the sleep and wake
// platform actions, which do not overlap. Both do nothing when the PMC is not mapped. The first returns the
// LTR_IGN value it saved (0 when not mapped).
uint32_t ignoreLtrForSleep();
void restoreLtrAfterSleep();

// Live SLP_S0 residency counter in 122 us ticks, 0 when the PMC is not mapped. On the Surface Pro 11 the
// counter read the same value before a warm reset and after it, and before and after a boot from the power
// button (macOS 25G241), so a value stored before a sleep compares with the next boot's reading.
uint32_t slpS0Ticks();

// What the boot CPU saw on both sides of its wait, as the sleep trace stores it. Written by the boot CPU with
// interrupts off; read by cpuBoundary() from the wake platform action, after that CPU returned.
struct CpuBoundary {
    const char *result {"none"};          // static string: none, armed, unarmed, wake_route_failed,
                                          // interrupt_pending, mwait_returned
    uint32_t slpS0Before {}, slpS0After {};
    uint64_t pc10Before {}, pc10After {}; // MSR_PKG_C10_RESIDENCY, TSC ticks
    bool pc10Valid {};
    uint64_t waitNS {};                   // time inside the wait, before XNU rebases the clock over it
    uint32_t parked {}, restarted {};     // one bit per AP
    uint32_t vectors[8] {};               // LAPIC vectors pending or in service at the return, bit = vector
    bool vectorsValid {};
    uint32_t gpeStatus[4] {}, gpeEnable[4] {};   // GPE0 block at the return
    uint16_t pm1Status {}, pm1Enable {};         // PM1a at the return
    bool pm1Valid {};
};
CpuBoundary cpuBoundary();
constexpr const char *RuntimeWake = "BigSurfPowerS0ixRuntimeWake";

enum class ParkRequest : uint32_t { Park, Restart, PowerOff, PoweredOff };

// Separate cache lines so a request wakes only its target CPU.
struct alignas(64) ParkSlot {
    uint32_t request {};

    void store(ParkRequest value) { __atomic_store_n(&request, uint32_t(value), __ATOMIC_RELEASE); }
    ParkRequest load() const { return ParkRequest(__atomic_load_n(&request, __ATOMIC_ACQUIRE)); }
    bool release(ParkRequest value) {
        uint32_t expected = uint32_t(ParkRequest::Park);
        return __atomic_compare_exchange_n(&request, &expected, uint32_t(value), false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
};

template<class Transport>
ParkRequest waitForRestart(ParkSlot &slot, unsigned hint, Transport &io) {
    for (;;) {
        auto request = slot.load();
        if (request != ParkRequest::Park) return request;
        io.monitor(slot);
        if (slot.load() == ParkRequest::Park) io.mwait(hint, 0);
    }
}

template<class Transport>
bool waitForInterrupt(ParkSlot &slot, unsigned hint, Transport &io) {
    bool waited = false;
    for (;;) {
        io.monitor(slot);
        if (io.pending()) return waited;
        // As in 25G241 xcpm_cpu_halt, an MWAIT exit alone does not wake the system.
        io.mwait(hint, 1);
        waited = true;
    }
}

} }
