#ifndef BIGSURF_UART_TRANSPORT_HPP
#define BIGSURF_UART_TRANSPORT_HPP
#include <stddef.h>
#include <stdint.h>

namespace BigSurfUART {
// FIFO control for this port as Linux sets it: the LPSS UART is PORT_16550A
// (8250_lpss.c, then dw8250_setup_port in 8250_dwlib.c), whose uart_config fcr
// (8250_port.c) is UART_FCR_ENABLE_FIFO | UART_FCR_R_TRIG_10: RX trigger at
// half the FIFO (32 of 64 bytes), TX trigger 00 (FIFO empty). Shorter frames
// (a 10-byte ACK) arrive through the character-timeout interrupt, which the
// same IER RX-available bit enables.
static const uint8_t fifoControl = 0x81;
static inline uint8_t fcrReceiveTrigger(uint8_t fcr) { return static_cast<uint8_t>(fcr >> 6); }
static inline uint8_t fcrTransmitTrigger(uint8_t fcr) { return static_cast<uint8_t>((fcr >> 4) & 3); }
// 8250_dw.c dw8250_handle_irq: a DesignWare UART can assert the RX timeout
// (IIR 0xC) with no data; without a dummy RX read it interrupts forever.
static inline bool rxTimeoutWithoutData(uint32_t iir, uint32_t lsr) {
    return (iir & 0x0f) == 0x0c && !(lsr & 0x11); // LSR DR | BI
}
// 8250_port.c serial8250_handle_irq + serial8250_handle_irq_locked: on entry to
// an owned interrupt (!(iir & UART_IIR_NO_INT)), LSR FIFOE (bit 7) without DR
// (bit 0) holds RLSI asserted on shared pin 16 until the RX FIFO is reset (#1026).
// Differs from serial8250_clear_and_reinit_fifos by pulsing only CLEAR_RCVR
// (0x02), never CLEAR_XMIT (0x04), so an in-flight SAM frame in the 64-byte TX
// FIFO is not truncated. Never runs on NO_INT foreground priming or terminal
// drain LSR samples.
template<class Port>
static inline bool clearStuckRxFifoError(Port &port, uint32_t iir, uint32_t entry_lsr, uint8_t configured_fcr) {
    if ((iir & 0x01U) || (entry_lsr & 0x01U) || !(entry_lsr & 0x80U)) return false;
    port.writeFifoControl(static_cast<uint8_t>(configured_fcr | 0x02U));
    port.writeFifoControl(configured_fcr);
    return true;
}
// IIR busy detect (0x7): cleared by reading USR.
static inline bool busyDetect(uint32_t iir) { return (iir & 0x0f) == 0x07; }
// An IIR read acknowledges THRE, so the cause the primary handler read
// belongs to the next gated FIFO service. The controller serializes this
// handoff with its IRQ-safe port lock. The workloop owns the FIFOs.
class SharedInterrupt {
    uint32_t saved = 1; // UART_IIR_NO_INT
    bool active = false, servicing = false;
    template<class Port> static void mask(Port &port) {
        // IER[3:0] are the interrupt enables. Bit 7 is the DW TX FIFO
        // threshold mode and belongs to the transmitter configuration.
        port.writeInterruptEnable(port.configuredIer() & ~0x0fU);
        port.flushInterruptEnable(); // complete the UART mask before releasing the port lock
    }
public:
    bool pending() const { return !(saved & 1); }
    void start() { active = true; }
    void stop() { active = servicing = false; saved = 1; }
    uint32_t pendingIir() const { return saved; }

    template<class Port> bool capture(Port &port) {
        if (!active || servicing || pending()) return false;
        const uint32_t iir = port.interruptId();
        // intel-lpss-pci marks a825 as 16550-compatible. The generic
        // serial8250_handle_irq() tests IIR NO_INT, including its FIFO flags.
        if (iir & 1) return false;
        saved = iir;
        mask(port);
        return true;
    }

    // A foreground TX or fallback poll can reach the FIFO first. Mask local
    // causes before dropping the port lock so the filter cannot consume an
    // IIR for data this pass is about to drain. A pending cause is already masked.
    template<class Port> uint32_t begin(Port &port) {
        if (pending()) {
            servicing = true;
            return saved;
        }
        const uint32_t iir = port.interruptId();
        if (active) {
            servicing = true;
            mask(port);
        }
        return iir;
    }

    template<class Port> void complete(Port &port, uint32_t old_ier, uint32_t ier) {
        if (servicing || old_ier != ier) port.writeInterruptEnable(ier);
        saved = 1;
        servicing = false;
    }
};

// All ring access is serialized by the controller workloop/command gate.
template<size_t Capacity> class ByteRing {
    uint8_t bytes[Capacity];
    size_t head = 0, used = 0;
public:
    bool push(uint8_t byte) {
        if (used == Capacity) return false;
        bytes[(head + used++) % Capacity] = byte;
        return true;
    }
    size_t read(uint8_t *out, size_t length) {
        size_t count = 0;
        while (count < length && used) {
            out[count++] = bytes[head];
            head = (head + 1) % Capacity;
            --used;
        }
        return count;
    }
    // A whole frame or nothing: a partial frame on the wire costs the EC a
    // NAK and the frame after it.
    bool pushAll(const uint8_t *input, size_t count) {
        if (!input || count > Capacity - used) return false;
        for (size_t i = 0; i < count; ++i) bytes[(head + used + i) % Capacity] = input[i];
        used += count;
        return true;
    }
    void clear() { head = used = 0; }
    size_t size() const { return used; }
    size_t space() const { return Capacity - used; }
};

// Stall readout shared by the UART, SAM and HID stages of the cover input path:
// the longest wait seen and the waits a typist notices. Caller serializes.
struct DelayStat {
    static const uint64_t lateNs = 100000000ULL; // 100 ms
    uint64_t max_ns = 0, late = 0, last_late_ns = 0;
    // from_ns 0 means no stamp. True when a published value changed.
    bool note(uint64_t from_ns, uint64_t to_ns) {
        if (!from_ns || to_ns < from_ns) return false;
        const uint64_t wait = to_ns - from_ns;
        bool changed = false;
        if (wait > max_ns) { max_ns = wait; changed = true; }
        if (wait >= lateNs) { ++late; last_late_ns = to_ns; changed = true; }
        return changed;
    }
};

// Protected by the adapter's lifecycle lock. Shutdown rejects new entrants;
// resources cannot be released until all previously admitted requests leave.
class RequestLifetime {
    bool closing = false;
    size_t active = 0;
public:
    bool enter() { if (closing) return false; ++active; return true; }
    void close() { closing = true; }
    void leave() { --active; }
    bool drained() const { return active == 0; }
};

// Host transmit as Linux runs it for the SAM serdev client. serdev_device_write_buf
// copies a frame into the port's transmit buffer (UART_XMIT_SIZE, one page) and
// returns (ssh_packet_layer.c ssh_ptl_tx_packet); the THRE interrupt moves bytes
// into the FIFO (8250_port.c serial8250_tx_chars). While the EC holds CTS, auto
// flow control stops the transmitter and the bytes wait; nothing discards them.
// A writer waits for room at most SSH_PTL_TX_TIMEOUT (HZ, ssh_packet_layer.c:193).
// Accepted bytes are copied; no caller pointer is retained.
// SAM closes admission first. Give queued frames and the shift register up
// to 100 ms (the port's late-backlog threshold) before vetoing display sleep.
template<class Queued, class Feed, class WireEmpty, class Delay>
bool drainForStandby(Queued queued, Feed feed, WireEmpty wireEmpty, Delay delay) {
    for (unsigned ms = 0; ; ++ms) {
        if (queued()) feed();
        if (!queued() && wireEmpty()) return true;
        if (ms == 100) return false;
        delay();
    }
}
static const size_t transmitCapacity = 4096;            // UART_XMIT_SIZE
static const uint64_t transmitRoomTimeoutNs = 1000000000ULL; // SSH_PTL_TX_TIMEOUT
template<size_t Capacity> class TransmitQueue {
    ByteRing<Capacity> ring;
    uint64_t since_ns = 0;  // first byte queued of the current backlog
    bool active = false, late_reported = false;
public:
    DelayStat backlog;      // queued until the FIFO is empty: host bytes not leaving
    size_t high = 0;        // most bytes left queued beyond the FIFO
    bool queue(const uint8_t *frame, size_t count, uint64_t now_ns) {
        if (!count || !ring.pushAll(frame, count)) return false;
        if (!active) { active = true; since_ns = now_ns; late_reported = false; }
        return true;
    }
    // Port: fifoHasRoom() (USR TFNF), write(byte) (THR), fifoEmpty() (USR TFE).
    // Returns true when nothing is left to send, queue and FIFO both empty: the
    // caller then turns the THRE interrupt off. The interrupt stays on until the
    // FIFO is empty, as Linux keeps it with UART_CAP_RPM, so the backlog ends
    // when the bytes have left. Nothing queued: no register access.
    template<class Port> bool fill(Port &port, uint64_t now_ns) {
        uint8_t byte;
        while (ring.size() && port.fifoHasRoom()) {
            ring.read(&byte, 1);
            port.write(byte);
        }
        if (ring.size()) {
            if (ring.size() > high) high = ring.size();
            return false;
        }
        if (!active) return true;
        if (!port.fifoEmpty()) return false;
        backlog.note(since_ns, now_ns);
        active = false;
        return true;
    }
    // True once per backlog that has waited DelayStat::lateNs: the moment to
    // capture the controller state while the bytes are still held.
    bool lateBacklog(uint64_t now_ns) {
        if (!active || late_reported || now_ns < since_ns || now_ns - since_ns < DelayStat::lateNs) return false;
        late_reported = true;
        return true;
    }
    void clear() { ring.clear(); active = false; }
    bool pending() const { return active; }
    size_t size() const { return ring.size(); }
    size_t space() const { return ring.space(); }
    uint64_t age(uint64_t now_ns) const { return active && now_ns >= since_ns ? now_ns - since_ns : 0; }
};

// #1020: the pin interrupt can stop arriving while the UART still asserts it.
// The LPSS UART has no MSI and its IO-APIC pin is shared with a PCI bridge; on
// the Surface the pin stayed masked after one interrupt, and the only receive
// path left was the drain in the transmit path, about once a second. A timer
// looks at the UART every watchPeriodMs: work that raises the interrupt (an
// unserviced primary claim, bytes in the RX FIFO, or queued TX behind an empty
// FIFO) seen at two ticks in a row with no interrupt serviced or newly claimed
// between them means the interrupt is lost. From then on every tick services
// the UART, until an interrupt is serviced again. Caller serializes (the
// controller workloop).
class InterruptWatch {
    uint64_t serviced_seen = 0, claims_seen = 0;
    bool pending_seen = false, polling_ = false;
public:
    static const unsigned watchPeriodMs = 100;
    uint64_t lost = 0, last_lost_ns = 0;
    void reset(uint64_t serviced, uint64_t claims = 0) {
        serviced_seen = serviced;
        claims_seen = claims;
        pending_seen = polling_ = false;
    }
    bool polling() const { return polling_; }
    // Port: receiveLevel() (RFL) and transmitLevel() (TFL, read only with TX
    // queued and RX empty). claim_pending and claims track SharedInterrupt
    // primary claims so a freshly claimed interrupt waiting for its gated turn
    // reads no MMIO and counts no false loss, while a claim stuck across two
    // ticks is still recovered. While polling the watch reads no register.
    template<class Port> bool tick(Port &port, bool transmit_pending, uint64_t serviced, uint64_t now_ns,
                                   bool claim_pending = false, uint64_t claims = 0) {
        if (serviced != serviced_seen) { // the interrupt is alive
            serviced_seen = serviced;
            claims_seen = claims;
            pending_seen = polling_ = false;
            return false;
        }
        if (!polling_ && claims != claims_seen) { // primary filter claimed since the previous tick
            claims_seen = claims;
            pending_seen = false;
            return false;
        }
        if (polling_) return true;
        const bool pending = claim_pending || port.receiveLevel() || (transmit_pending && !port.transmitLevel());
        if (pending && pending_seen) {
            polling_ = true;
            ++lost;
            last_lost_ns = now_ns;
            return true;
        }
        pending_seen = pending;
        return false;
    }
};

// Decoded 64-bit IOxAPIC redirection entry (82093AA / PCH IOxAPIC IOREDTBL and
// Linux arch/x86/include/asm/io_apic.h struct IO_APIC_route_entry). Under Intel
// VT-d interrupt remapping (bit 48 ir_format = 1), bits 7:0 (vector) and bits
// 16:12 (delivery_status, active_low, irr, is_level, masked) keep the same
// positions via ir_shared_0 and ir_shared_1 while bit 11 and bits 63:49 carry
// the 16-bit IRTE handle (#1026).
struct IOAPICRedirection {
    uint32_t low = 0, high = 0;
    uint64_t entry() const { return (static_cast<uint64_t>(high) << 32) | low; }
    uint8_t vector() const { return static_cast<uint8_t>(low & 0xffU); }
    uint8_t deliveryMode() const { return static_cast<uint8_t>((low >> 8) & 0x7U); }
    bool logicalDestination() const { return (low >> 11) & 1U; }
    bool deliveryPending() const { return (low >> 12) & 1U; }
    bool activeLow() const { return (low >> 13) & 1U; }
    bool remoteIRR() const { return (low >> 14) & 1U; }
    bool levelTriggered() const { return (low >> 15) & 1U; }
    bool masked() const { return (low >> 16) & 1U; }
    bool remapped() const { return (high >> 16) & 1U; }
    uint8_t destination() const { return static_cast<uint8_t>((high >> 24) & 0xffU); }
    uint16_t remapIndex() const {
        return static_cast<uint16_t>(((high >> 17) & 0x7fffU) | (((low >> 11) & 1U) << 15));
    }
};

// Read-only IOREDTBL[pin] snapshot through the IOxAPIC IOREGSEL (+0x00) and
// IOWIN (+0x10) pair. Caller holds AppleAPICInterruptController's spinlock with
// local CPU interrupts disabled so the shared IOREGSEL index cannot race any
// vector mask/unmask on another CPU. Budget: 2 IOREGSEL writes and 2 IOWIN
// reads, zero IOWIN writes (ioapic_readout_test.cpp).
template<class Window> inline IOAPICRedirection readIOAPICRedirection(Window &window, uint32_t pin) {
    IOAPICRedirection out;
    window.select(0x10U + 2U * pin);
    out.low = window.readWindow();
    window.select(0x11U + 2U * pin);
    out.high = window.readWindow();
    return out;
}

// Runtime layout invariants for XNU IOSharedInterruptController (kernel 25G241
// dSYM: DW_AT_byte_size 0xc8; IOSharedInterruptController::initInterruptController
// sets provider = this, numVectors <= kIOSharedInterruptControllerDefaultVectors = 128).
struct SharedControllerProbe {
    size_t class_size = 0;
    uintptr_t self_ptr = 0, provider_ptr = 0, vectors_ptr = 0, lock_ptr = 0;
    int32_t num_vectors = -1, vectors_registered = -1, vectors_enabled = -1;
};

inline bool validSharedControllerProbe(const SharedControllerProbe &p) {
    return p.class_size == 0xc8 &&
           p.self_ptr != 0 && p.provider_ptr == p.self_ptr &&
           p.vectors_ptr != 0 && p.lock_ptr != 0 &&
           p.num_vectors >= 0 && p.num_vectors <= 128 &&
           p.vectors_registered >= 0 && p.vectors_registered <= p.num_vectors &&
           p.vectors_enabled >= 0 && p.vectors_enabled <= p.vectors_registered;
}

// Runtime layout invariants for AppleAPICInterruptController (AppleAPIC.kext 1.7,
// 5625BF8C-71D7-3F05-976A-55EBB4078135, 25G241: MetaClass classSize 0xf8; start()
// stores ~vectors at +0xf0, Base Vector Number at +0xc8, Vector Count at +0xe0,
// IOMemoryMap* at +0xb0, virtual base at +0xb8, IOSimpleLock* at +0xc0, and
// 8-byte logical/remapped tables at +0xd0/+0xd8). validAppleAPICHeader checks
// only in-object scalars before any member pointer is dereferenced.
struct AppleAPICProbe {
    size_t class_size = 0;
    uintptr_t vectors_ptr = 0, vectors_guard = 0;
    uintptr_t mmap_ptr = 0, mmap_vaddr = 0, apic_base = 0, apic_lock = 0;
    uintptr_t logical_table = 0, mapped_table = 0;
    uint64_t mmap_length = 0;
    int32_t field_base_vector = -1, prop_base_vector = -2;
    int32_t field_vector_count = -1, prop_vector_count = -2;
    int32_t pin = -1;
};

inline bool validAppleAPICHeader(const AppleAPICProbe &p) {
    return p.class_size == 0xf8 &&
           p.vectors_ptr != 0 && p.vectors_guard == ~p.vectors_ptr &&
           p.mmap_ptr != 0 && p.apic_base != 0 && p.apic_lock != 0 &&
           p.logical_table != 0 && p.mapped_table != 0 &&
           p.field_base_vector >= 0 && p.field_base_vector == p.prop_base_vector &&
           p.field_vector_count > 0 && p.field_vector_count <= 240 &&
           p.field_vector_count == p.prop_vector_count &&
           p.pin >= 0 && p.pin < p.field_vector_count;
}

inline bool validAppleAPICMap(const AppleAPICProbe &p) {
    return validAppleAPICHeader(p) && p.mmap_vaddr == p.apic_base && p.mmap_length >= 0x20;
}

// Mutually exclusive layer holding a lost interrupt on shared level pin 16 when
// InterruptWatch transitions UARTInterruptPolling from 0 to 1 (#1026).
enum PinLossSite : uint8_t {
    PinLossNone = 0,
    PinLossPendingClaim = 1,      // primary filter claimed IIR; gated service had not run
    PinLossUARTLocalMask = 2,     // UART IER[3:0] is 0 with no pending filter claim
    PinLossUARTUnasserted = 3,    // FIFO work pending while UART IIR reports NO_INT
    PinLossSharedPeerMasked = 4,  // peer consumer (TRP0) holds its shared vector soft-disabled
    PinLossSharedSelfMasked = 5,  // UA00 holds its shared vector soft-disabled
    PinLossControllerDesync = 6,  // shared consumers enabled while controller/APIC soft or hard disabled
    PinLossIOAPICMasked = 7,      // software enabled while hardware IOREDTBL mask bit 16 is 1
    PinLossIOAPICRemoteIRR = 8,   // hardware IOREDTBL unmasked with Remote IRR bit 14 stuck at 1
    PinLossLineSilent = 9,        // software and IOREDTBL unmasked with Remote IRR 0
};

struct SharedPinState {
    uint32_t pending_iir = 1, uart_ier = 0, uart_iir = 1;
    bool shared_present = false, shared_source_level = false;
    int32_t shared_vectors_registered = 0, shared_vectors_enabled = 0, shared_controller_disabled = 0;
    bool shared_self_disabled_soft = false, shared_self_active = false;
    uint32_t shared_peer_count = 0, shared_peer_disabled_soft = 0, shared_peer_active = 0;
    int32_t ioapic_pin = -1;
    uint32_t ioapic_specifier_flags = 0;
    bool apic_valid = false;
    int32_t apic_base_vector = 0, apic_vector_count = 0;
    bool apic_vector_active = false, apic_vector_disabled_soft = false;
    bool apic_vector_disabled_hard = false, apic_vector_registered = false;
    uint64_t apic_logical_entry = 0, apic_mapped_entry = 0;
    IOAPICRedirection ioapic {};
};

inline PinLossSite classifyPinLoss(const SharedPinState &s) {
    if (!(s.pending_iir & 1U)) return PinLossPendingClaim;
    if ((s.uart_ier & 0x0fU) == 0) return PinLossUARTLocalMask;
    if (s.uart_iir & 1U) return PinLossUARTUnasserted;
    if (s.shared_present) {
        if (s.shared_self_disabled_soft) return PinLossSharedSelfMasked;
        if (s.shared_peer_disabled_soft || s.shared_vectors_enabled < s.shared_vectors_registered)
            return PinLossSharedPeerMasked;
        if (s.shared_controller_disabled) return PinLossControllerDesync;
    }
    if (s.apic_valid) {
        if (s.apic_vector_disabled_soft || s.apic_vector_disabled_hard) return PinLossControllerDesync;
        if (s.ioapic.masked()) return PinLossIOAPICMasked;
        if (s.ioapic.remoteIRR()) return PinLossIOAPICRemoteIRR;
        return PinLossLineSilent;
    }
    return PinLossNone;
}

inline bool lunarConfiguration(uint32_t baud, uint8_t data, uint8_t stop,
                               uint8_t parity, bool flow) {
    return baud == 4000000 && data == 3 && stop == 1 && parity == 0 && flow;
}
// 100 MHz * 16/25 = 64 MHz; divisor 1 yields 4 Mbaud (16x oversampling).
constexpr uint32_t lunarClock = 0x80000001U | (25U << 16) | (16U << 1);
}
#endif
