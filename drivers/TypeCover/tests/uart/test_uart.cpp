#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include <assert.h>
#include <stdio.h>
using namespace BigSurfUART;
int main() {
    static_assert(lunarClock == 0x80190021U, "LPSS register oracle");
    static_assert(100000000ULL * 16 / 25 / 16 == 4000000, "baud oracle");
    assert(lunarConfiguration(4000000, 3, 1, 0, true));
    assert(!lunarConfiguration(3000000, 3, 1, 0, true));
    assert(!lunarConfiguration(4000000, 3, 1, 0, false));
    assert(!lunarConfiguration(4000000, 2, 1, 0, true));
    assert(!lunarConfiguration(4000000, 3, 2, 0, true));
    assert(!lunarConfiguration(4000000, 3, 1, 1, true));
    ByteRing<64> ring;
    uint8_t out[64];
    for (unsigned i = 0; i < 64; ++i) assert(ring.push(i));
    assert(!ring.push(99));
    assert(ring.read(out, 31) == 31);
    for (unsigned i = 0; i < 31; ++i) assert(out[i] == i);
    for (unsigned i = 64; i < 95; ++i) assert(ring.push(i));
    assert(ring.read(out, 64) == 64);
    for (unsigned i = 0; i < 64; ++i) assert(out[i] == i + 31);
    assert(!ring.size());
    for (unsigned cycle = 0; cycle < 1000; ++cycle) {
        assert(ring.push(cycle & 255));
        assert(ring.read(out, 64) == 1 && out[0] == (cycle & 255));
    }
    assert(ring.push(1)); ring.clear(); assert(!ring.size());
    RequestLifetime lifetime;
    assert(lifetime.enter()); // a transmitter admitted before shutdown
    assert(lifetime.enter()); // an already queued connection request
    lifetime.close();
    assert(!lifetime.enter()); // no new entrant can access a retiring gate
    assert(!lifetime.drained());
    lifetime.leave(); assert(!lifetime.drained());
    lifetime.leave(); assert(lifetime.drained());
    assert(!lifetime.enter()); // resources may now be released
    // A frame enters the transmit queue whole or not at all; the caller's
    // buffer is copied.
    ByteRing<16> frames;
    uint8_t input[17];
    for (unsigned i = 0; i < 17; ++i) input[i] = i;
    assert(!frames.pushAll(nullptr, 1) && !frames.pushAll(input, 17));
    assert(frames.pushAll(input, 10) && frames.space() == 6);
    input[0] = 255; // caller mutation cannot affect queued data
    assert(!frames.pushAll(input, 7) && frames.size() == 10); // no partial frame
    assert(frames.pushAll(input, 6) && !frames.space());
    assert(frames.read(out, 4) == 4 && out[0] == 0 && out[3] == 3);
    assert(frames.pushAll(input + 10, 4)); // wraps
    assert(frames.read(out, 16) == 16 && out[5] == 9 && out[6] == 255 && out[12] == 10 && out[15] == 13);
    // FCR: RX trigger field 2 (half of 64 bytes), TX trigger field 0 (empty).
    static_assert(fifoControl == 0x81, "Linux PORT_16550A fcr");
    assert(fcrReceiveTrigger(fifoControl) == 2 && fcrTransmitTrigger(fifoControl) == 0);
    assert((fifoControl & 1) && !(fifoControl & 0x0e));
    // RX timeout (IIR 0xC; FIFO-enabled bits 7:6 set) with nothing to read.
    assert(rxTimeoutWithoutData(0xcc, 0x60));
    assert(!rxTimeoutWithoutData(0xcc, 0x61) && !rxTimeoutWithoutData(0xcc, 0x70)); // DR, BI
    assert(!rxTimeoutWithoutData(0xc4, 0x60) && !rxTimeoutWithoutData(0xc1, 0x60)); // RX data, none
    // RX FIFO error (LSR bit 7) with no data ready (bit 0 clear) on entry to an
    // owned interrupt pulses CLEAR_RCVR (0x02) then restores FCR without
    // touching CLEAR_XMIT (0x04), and never runs on NO_INT or DR == 1.
    struct FifoPort {
        uint8_t writes[4]{};
        unsigned count = 0;
        bool rx_err = true, tx_inflight = true;
        void writeFifoControl(uint8_t v) {
            assert(count < 4);
            writes[count++] = v;
            if (v & 0x02U) rx_err = false;
            if (v & 0x04U) tx_inflight = false;
        }
    };
    {
        FifoPort fp;
        assert(!clearStuckRxFifoError(fp, 0xc1, 0x80, fifoControl) && fp.count == 0 && fp.rx_err); // NO_INT foreground priming
        assert(!clearStuckRxFifoError(fp, 0xc6, 0x81, fifoControl) && fp.count == 0 && fp.rx_err); // DR == 1: drain bytes instead
        assert(!clearStuckRxFifoError(fp, 0xc6, 0x60, fifoControl) && fp.count == 0 && fp.rx_err); // clean LSR
        assert(clearStuckRxFifoError(fp, 0xc6, 0xe0, fifoControl));
        assert(fp.count == 2 && fp.writes[0] == 0x83 && fp.writes[1] == fifoControl);
        assert(!fp.rx_err && fp.tx_inflight); // RX cleared, in-flight TX frame preserved
    }
    assert(busyDetect(0xc7) && !busyDetect(0xcc) && !busyDetect(0xc1));
    puts("PASS: clock/configuration, FIFO boundaries/wrap/full, whole-frame TX queue, FCR triggers, IIR timeout/busy/entry-FIFOE RX-only reset");
}
