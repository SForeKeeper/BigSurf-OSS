// Host checks for the shared IO-APIC pin-16 diagnostic readout, controller
// layout guards, loss-layer classification, and in-flight/stuck primary-claim
// handling in UARTTransport.hpp (#1026). Runs production helpers against an
// 82093AA/PCH IOxAPIC register-window double and a 16550A DesignWare UART
// double whose shared level pin can be held masked or stuck in Remote IRR.
#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include <assert.h>
#include <stdint.h>

using namespace BigSurfUART;

namespace {
const uint64_t ms = 1000000ULL;

// 82093AA / PCH IOxAPIC register window (+0x00 IOREGSEL, +0x10 IOWIN).
struct IOAPICWindowDouble {
    uint32_t regs[0x40] {};
    uint32_t regsel = 0;
    unsigned selects = 0, window_reads = 0, window_writes = 0;

    void setPin(uint32_t pin, uint32_t low, uint32_t high) {
        regs[0x10U + 2U * pin] = low;
        regs[0x11U + 2U * pin] = high;
    }
    void select(uint32_t reg) {
        assert(reg < 0x40U);
        regsel = reg;
        ++selects;
    }
    uint32_t readWindow() {
        ++window_reads;
        return regs[regsel];
    }
    void writeWindow(uint32_t value) {
        ++window_writes;
        regs[regsel] = value;
    }
};

// DesignWare 16550A port double where reading IIR acknowledges THRE and RX
// bytes raise RX data-available while IER[0] is enabled.
struct SharedPortDouble {
    uint32_t ier = 0x0d;
    uint32_t rfl = 0, tfl = 0;
    bool thre = false, modem_status = false;
    unsigned iir_reads = 0, level_reads = 0, ier_writes = 0, ier_flushes = 0;

    uint32_t configuredIer() const { return ier; }
    uint32_t interruptId() {
        ++iir_reads;
        if ((ier & 0x01U) && rfl) return 0xc4U;
        if ((ier & 0x02U) && thre) {
            thre = false;
            return 0xc2U;
        }
        if ((ier & 0x08U) && modem_status) return 0xc0U;
        return 0xc1U;
    }
    void writeInterruptEnable(uint32_t value) {
        ++ier_writes;
        ier = value;
    }
    void flushInterruptEnable() {
        assert((ier & 0x0fU) == 0);
        ++ier_flushes;
    }
    uint32_t receiveLevel() {
        ++level_reads;
        return rfl;
    }
    uint32_t transmitLevel() {
        ++level_reads;
        return tfl;
    }
};

// Pin 16 redirection readout budget and bit decoding across standard and Intel
// VT-d remapped formats (Linux arch/x86/include/asm/io_apic.h IO_APIC_route_entry).
void testIOAPICRedirectionReadoutAndBudget() {
    IOAPICWindowDouble ioapic;
    // Pin 16 on Surface io-apic-0 (base vector 64 -> vector 80 = 0x50, active
    // low bit 13, level-triggered bit 15, unmasked, destination APIC ID 0x04).
    ioapic.setPin(16, 0x0000a050U, 0x04000000U);
    const IOAPICRedirection live = readIOAPICRedirection(ioapic, 16);
    assert(ioapic.selects == 2 && ioapic.window_reads == 2 && ioapic.window_writes == 0);
    assert(live.entry() == 0x040000000000a050ULL);
    assert(live.vector() == 0x50 && live.deliveryMode() == 0 && !live.logicalDestination());
    assert(!live.deliveryPending() && live.activeLow() && !live.remoteIRR());
    assert(live.levelTriggered() && !live.masked() && !live.remapped());
    assert(live.destination() == 0x04);

    // Pin 16 held masked in hardware (bit 16 = 1) while send-pending (bit 12 = 1).
    ioapic.setPin(16, 0x0001b050U, 0x02000000U);
    const IOAPICRedirection masked = readIOAPICRedirection(ioapic, 16);
    assert(ioapic.selects == 4 && ioapic.window_reads == 4 && ioapic.window_writes == 0);
    assert(masked.masked() && masked.deliveryPending() && masked.levelTriggered() && masked.activeLow());
    assert(!masked.remoteIRR() && masked.vector() == 0x50 && masked.destination() == 0x02);

    // Pin 16 unmasked with Remote IRR (bit 14 = 1) stuck awaiting Local APIC EOI.
    ioapic.setPin(16, 0x0000e050U, 0x00000000U);
    const IOAPICRedirection stuck_irr = readIOAPICRedirection(ioapic, 16);
    assert(!stuck_irr.masked() && stuck_irr.remoteIRR() && stuck_irr.levelTriggered());

    // Intel VT-d interrupt-remapped entry: bit 48 = 1 (ir_format), IRTE handle
    // 0x8123 split across bit 11 (handle[15] = 1) and bits 63:49 (0x0123).
    const uint32_t remapped_low = 0x0001a050U | (1U << 11);
    const uint32_t remapped_high = (1U << 16) | (0x0123U << 17);
    ioapic.setPin(16, remapped_low, remapped_high);
    const IOAPICRedirection remapped = readIOAPICRedirection(ioapic, 16);
    assert(remapped.remapped() && remapped.remapIndex() == 0x8123U);
    assert(remapped.masked() && remapped.levelTriggered() && remapped.activeLow() && remapped.vector() == 0x50);
}

// Runtime layout guards reject shifted or corrupted XNU / AppleAPIC structures
// before any private pointer or MMIO window is dereferenced.
void testControllerLayoutGuards() {
    SharedControllerProbe shared {};
    shared.class_size = 0xc8;
    shared.self_ptr = 0xffffff8012340000ULL;
    shared.provider_ptr = shared.self_ptr;
    shared.vectors_ptr = 0xffffff8012350000ULL;
    shared.lock_ptr = 0xffffff8012360000ULL;
    shared.num_vectors = 2;
    shared.vectors_registered = 2;
    shared.vectors_enabled = 1;
    assert(validSharedControllerProbe(shared));

    SharedControllerProbe bad_shared = shared;
    bad_shared.class_size = 0xd0;
    assert(!validSharedControllerProbe(bad_shared));
    bad_shared = shared;
    bad_shared.provider_ptr = shared.self_ptr + 8;
    assert(!validSharedControllerProbe(bad_shared));
    bad_shared = shared;
    bad_shared.vectors_enabled = 3;
    assert(!validSharedControllerProbe(bad_shared));

    AppleAPICProbe apic {};
    apic.class_size = 0xf8;
    apic.vectors_ptr = 0xffffff8020001000ULL;
    apic.vectors_guard = ~apic.vectors_ptr;
    apic.mmap_ptr = 0xffffff8020002000ULL;
    apic.apic_base = 0xffffff8020003000ULL;
    apic.mmap_vaddr = apic.apic_base;
    apic.mmap_length = 0x100;
    apic.apic_lock = 0xffffff8020004000ULL;
    apic.logical_table = 0xffffff8020005000ULL;
    apic.mapped_table = 0xffffff8020006000ULL;
    apic.field_base_vector = 64;
    apic.prop_base_vector = 64;
    apic.field_vector_count = 48;
    apic.prop_vector_count = 48;
    apic.pin = 16;
    assert(validAppleAPICHeader(apic) && validAppleAPICMap(apic));

    AppleAPICProbe bad = apic;
    bad.class_size = 0x100;
    assert(!validAppleAPICHeader(bad));

    bad = apic;
    bad.vectors_guard ^= 1ULL; // corrupted ~vectors canary
    assert(!validAppleAPICHeader(bad));

    bad = apic;
    bad.field_base_vector = 112;
    assert(!validAppleAPICHeader(bad));

    bad = apic;
    bad.field_vector_count = 24;
    assert(!validAppleAPICHeader(bad));

    bad = apic;
    bad.pin = 48;
    assert(!validAppleAPICHeader(bad));

    bad = apic;
    bad.mmap_vaddr = apic.apic_base + 0x10;
    assert(validAppleAPICHeader(bad) && !validAppleAPICMap(bad));

    bad = apic;
    bad.mmap_length = 0x10; // too short to cover IOWIN at +0x10
    assert(!validAppleAPICMap(bad));
}

// Each shared-pin failure mode classifies to its exact layer.
void testLossLayerClassification() {
    SharedPinState base {};
    base.pending_iir = 1;
    base.uart_ier = 0x0d;
    base.uart_iir = 0xc4; // RX data available asserted
    base.shared_present = true;
    base.shared_source_level = true;
    base.shared_vectors_registered = 2;
    base.shared_vectors_enabled = 2;
    base.shared_controller_disabled = 0;
    base.shared_peer_count = 1;
    base.ioapic_pin = 16;
    base.ioapic_specifier_flags = 7;
    base.apic_valid = true;
    base.apic_base_vector = 64;
    base.apic_vector_count = 48;
    base.apic_vector_registered = true;
    base.ioapic = {0x0000a050U, 0x00000000U};

    // Everything unmasked and Remote IRR 0 while UART asserts IIR: line silent.
    assert(classifyPinLoss(base) == PinLossLineSilent);

    // Remote IRR stuck at 1 while IO-APIC mask bit 16 is 0.
    SharedPinState s = base;
    s.ioapic.low = 0x0000e050U;
    assert(classifyPinLoss(s) == PinLossIOAPICRemoteIRR);

    // Hardware IO-APIC mask bit 16 set while XNU software flags say enabled.
    s = base;
    s.ioapic.low = 0x0001a050U;
    assert(classifyPinLoss(s) == PinLossIOAPICMasked);

    // AppleAPIC vector hard-disabled while shared consumers are all enabled.
    s = base;
    s.apic_vector_disabled_hard = true;
    s.ioapic.low = 0x0001a050U;
    assert(classifyPinLoss(s) == PinLossControllerDesync);

    // IOSharedInterruptController left controllerDisabled = 1 after both vectors enabled.
    s = base;
    s.shared_controller_disabled = 1;
    s.apic_vector_disabled_soft = true;
    s.apic_vector_disabled_hard = true;
    s.ioapic.low = 0x0001a050U;
    assert(classifyPinLoss(s) == PinLossControllerDesync);

    // TRP0 bridge holds its plain IOInterruptEventSource vector soft-disabled.
    s = base;
    s.shared_peer_disabled_soft = 1;
    s.shared_vectors_enabled = 1;
    s.shared_controller_disabled = 1;
    s.apic_vector_disabled_soft = true;
    s.apic_vector_disabled_hard = true;
    s.ioapic.low = 0x0001a050U;
    assert(classifyPinLoss(s) == PinLossSharedPeerMasked);

    // UA00 vector soft-disabled.
    s = base;
    s.shared_self_disabled_soft = true;
    s.shared_vectors_enabled = 1;
    assert(classifyPinLoss(s) == PinLossSharedSelfMasked);

    // FIFO had work while UART IIR reports NO_INT.
    s = base;
    s.uart_iir = 0xc1;
    assert(classifyPinLoss(s) == PinLossUARTUnasserted);

    // UART IER[3:0] left masked with no pending primary claim.
    s = base;
    s.uart_ier = 0x80;
    assert(classifyPinLoss(s) == PinLossUARTLocalMask);

    // Primary filter already claimed IIR and masked IER; gated pass not yet run.
    s = base;
    s.pending_iir = 0xc4;
    s.uart_ier = 0x00;
    assert(classifyPinLoss(s) == PinLossPendingClaim);
}

// End-to-end simulation of VoodooUARTController::simulateInterrupt +
// SharedInterrupt + InterruptWatch + IO-APIC pin 16 snapshot on 0->1 transition.
void testWatchTransitionCapturesPin16AndGuardsInFlightClaims() {
    SharedPortDouble port;
    SharedInterrupt shared_irq;
    InterruptWatch watch;
    IOAPICWindowDouble ioapic;
    uint64_t serviced = 0, claims = 0;

    shared_irq.start();
    watch.reset(serviced, claims);
    ioapic.setPin(16, 0x0000a050U, 0x00000000U);

    // Fault 1: a primary filter claim arrives right before a 100 ms watch tick
    // (before the gated action runs). The watch must read zero MMIO FIFO-level
    // registers and must not count a false lost interrupt.
    port.rfl = 18;
    assert(shared_irq.capture(port));
    ++claims;
    const unsigned level_before = port.level_reads;
    assert(!watch.tick(port, false, serviced, 100 * ms, shared_irq.pending(), claims));
    assert(port.level_reads == level_before && watch.lost == 0 && !watch.polling());

    // Complete the normal gated service for that claim.
    assert(shared_irq.begin(port) == 0xc4U);
    port.rfl = 0;
    ++serviced;
    shared_irq.complete(port, 0x0dU, 0x0dU);
    assert(!watch.tick(port, false, serviced, 200 * ms, shared_irq.pending(), claims));

    // Fault 2: TRP0 leaves pin 16 masked in IO-APIC (0x0001a050) while RX bytes
    // sit in the UART FIFO across two 100 ms ticks. At the 0->1 polling
    // transition, the snapshot captures untouched IER = 0x0d and IO-APIC mask = 1,
    // and SharedInterrupt::begin performs the single IIR read (0xc4).
    ioapic.setPin(16, 0x0001a050U, 0x01000000U);
    port.rfl = 63;
    assert(!watch.tick(port, false, serviced, 300 * ms, shared_irq.pending(), claims));
    assert(!watch.polling() && watch.lost == 0);

    const bool was_polling = watch.polling();
    assert(watch.tick(port, false, serviced, 400 * ms, shared_irq.pending(), claims));
    assert(!was_polling && watch.polling() && watch.lost == 1 && watch.last_lost_ns == 400 * ms);

    SharedPinState snap {};
    snap.pending_iir = shared_irq.pendingIir();
    snap.uart_ier = port.ier; // untouched before SharedInterrupt::begin masks IER
    snap.shared_present = true;
    snap.shared_vectors_registered = 2;
    snap.shared_vectors_enabled = 1;
    snap.shared_controller_disabled = 1;
    snap.shared_peer_count = 1;
    snap.shared_peer_disabled_soft = 1;
    snap.apic_valid = true;
    snap.apic_vector_disabled_soft = true;
    snap.apic_vector_disabled_hard = true;
    snap.ioapic = readIOAPICRedirection(ioapic, 16);

    const unsigned iir_reads_before = port.iir_reads;
    snap.uart_iir = shared_irq.begin(port);
    assert(port.iir_reads == iir_reads_before + 1 && snap.uart_iir == 0xc4U);
    assert(snap.uart_ier == 0x0dU && snap.ioapic.masked());
    assert(classifyPinLoss(snap) == PinLossSharedPeerMasked);
    port.rfl = 0;
    shared_irq.complete(port, 0x0dU, 0x0dU);

    // Pin 16 recovers and delivers an owned RX interrupt: polling clears on the next tick.
    ioapic.setPin(16, 0x0000a050U, 0x01000000U);
    port.rfl = 10;
    assert(shared_irq.capture(port));
    ++claims;
    assert(shared_irq.begin(port) == 0xc4U);
    port.rfl = 0;
    ++serviced;
    shared_irq.complete(port, 0x0dU, 0x0dU);
    assert(!watch.tick(port, false, serviced, 500 * ms, shared_irq.pending(), claims));
    assert(!watch.polling() && watch.lost == 1);

    // Fault 3: a primary modem-status claim (0xc0, RFL == 0, no TX) is never
    // serviced on the workloop across two ticks after its initial claim tick.
    // claim_pending catches the stuck handoff without needing RFL > 0, and
    // SharedInterrupt::begin returns the saved 0xc0 without a second IIR read.
    port.modem_status = true;
    assert(shared_irq.capture(port));
    ++claims;
    port.modem_status = false;
    assert(!watch.tick(port, false, serviced, 600 * ms, shared_irq.pending(), claims)); // records new claim
    assert(!watch.tick(port, false, serviced, 700 * ms, shared_irq.pending(), claims)); // stuck tick 1
    assert(watch.tick(port, false, serviced, 800 * ms, shared_irq.pending(), claims));  // stuck tick 2 -> polling
    assert(watch.polling() && watch.lost == 2);

    SharedPinState claim_snap {};
    claim_snap.pending_iir = shared_irq.pendingIir();
    claim_snap.uart_ier = port.ier;
    const unsigned iir_reads_stuck = port.iir_reads;
    claim_snap.uart_iir = shared_irq.begin(port);
    assert(port.iir_reads == iir_reads_stuck && claim_snap.uart_iir == 0xc0U);
    assert(classifyPinLoss(claim_snap) == PinLossPendingClaim);
    ++serviced;
    shared_irq.complete(port, 0x0dU, 0x0dU);
}
} // namespace

int main() {
    testIOAPICRedirectionReadoutAndBudget();
    testControllerLayoutGuards();
    testLossLayerClassification();
    testWatchTransitionCapturesPin16AndGuardsInFlightClaims();
    return 0;
}
