// #1020: the UART's pin interrupt stops arriving while the UART still asserts
// it (Surface, 2026-11-21: IO-APIC pin 16, shared with a PCI bridge, stayed
// masked after interrupt 13162; RX was drained only by the transmit path about
// once a second, the EC cut its frames short and resent them). The production
// watch (UARTTransport.hpp InterruptWatch, as VoodooUARTController's timer
// drives it) and transmit queue run against a DesignWare FIFO double and an
// interrupt line that can stop delivering.
#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include <assert.h>
#include <stdio.h>
#include <vector>
using namespace BigSurfUART;

namespace {
const uint64_t ms = 1000000ULL;

struct DWPort {
    static const size_t Depth = 64;
    std::vector<uint8_t> rx, tx, wire;
    bool cts = true;
    unsigned level_reads = 0; // RFL and TFL reads: the watch's register budget
    // InterruptWatch's view.
    uint32_t receiveLevel() { ++level_reads; return static_cast<uint32_t>(rx.size()); }
    uint32_t transmitLevel() { ++level_reads; return static_cast<uint32_t>(tx.size()); }
    // TransmitQueue's view.
    bool fifoHasRoom() { return tx.size() < Depth; }
    bool fifoEmpty() { return tx.empty(); }
    void write(uint8_t byte) { assert(tx.size() < Depth); tx.push_back(byte); }
    // The EC sends; auto flow control (RTS) stops it at a full FIFO. Returns the bytes taken.
    size_t receive(const std::vector<uint8_t> &bytes) {
        size_t taken = 0;
        while (taken < bytes.size() && rx.size() < Depth) rx.push_back(bytes[taken++]);
        return taken;
    }
    void shift() { if (cts) { wire.insert(wire.end(), tx.begin(), tx.end()); tx.clear(); } }
};

// The controller's sequence: serviceInterrupt and the watch timer
// (simulateInterrupt) both end in transmitAndReceiveData, which drains the RX
// FIFO and fills the TX FIFO; transmitDataGated queues and primes.
struct Controller {
    DWPort port;
    TransmitQueue<transmitCapacity> tx;
    InterruptWatch watch;
    std::vector<uint8_t> received;
    uint64_t serviced = 0;
    bool line_delivers = true, thri = false;
    void service(uint64_t now) {
        received.insert(received.end(), port.rx.begin(), port.rx.end());
        port.rx.clear();
        if (tx.fill(port, tx.pending() ? now : 0)) thri = false;
    }
    // The UART asserts its line for RX data (trigger or character timeout) and,
    // with THRI on, for an empty TX FIFO. A delivering line reaches the handler.
    void line(uint64_t now) {
        port.shift();
        while (line_delivers && (!port.rx.empty() || (thri && port.tx.empty()))) {
            ++serviced;
            service(now);
            port.shift();
        }
    }
    bool transmit(const std::vector<uint8_t> &frame, uint64_t now) {
        if (!tx.queue(frame.data(), frame.size(), now)) return false;
        thri = true;
        service(now); // transmitDataGated primes the FIFO and drains RX
        return true;
    }
    // One watch-timer tick; true when the timer serviced the UART.
    bool tick(uint64_t now) {
        if (!watch.tick(port, tx.pending(), serviced, now)) return false;
        service(now);
        return true;
    }
};

std::vector<uint8_t> frame(uint8_t tag, size_t length) {
    std::vector<uint8_t> f(length);
    f[0] = 0xaa; f[1] = 0x55; // SYN
    for (size_t i = 2; i < length; ++i) f[i] = static_cast<uint8_t>(tag + i);
    return f;
}

void deliveredInterruptsNeverPoll() {
    Controller uart;
    uart.watch.reset(uart.serviced);
    std::vector<uint8_t> expected;
    for (unsigned i = 0; i < 50; ++i) {
        const auto event = frame(static_cast<uint8_t>(i), 18);
        assert(uart.port.receive(event) == event.size());
        uart.line((100 * i + 1) * ms);
        expected.insert(expected.end(), event.begin(), event.end());
        const unsigned reads = uart.port.level_reads;
        assert(!uart.tick((100 * i + 50) * ms));
        // Interrupt serviced since the last tick: the watch reads no register.
        assert(uart.port.level_reads == reads);
    }
    assert(uart.received == expected && uart.serviced == 50);
    // Idle ticks: one RFL read each, nothing else.
    const unsigned reads = uart.port.level_reads;
    for (unsigned i = 0; i < 10; ++i) assert(!uart.tick((6000 + 100 * i) * ms));
    assert(uart.port.level_reads == reads + 10);
    assert(!uart.watch.polling() && uart.watch.lost == 0);
}

void lostInterruptIsTakenOverByTheTimer() {
    Controller uart;
    uart.watch.reset(uart.serviced);
    const auto first = frame(0x10, 18);
    assert(uart.port.receive(first) == 18);
    uart.line(1 * ms);
    assert(uart.serviced == 1 && !uart.tick(100 * ms));
    // The pin stays masked: the UART asserts, nothing is delivered.
    uart.line_delivers = false;
    const auto event = frame(0x20, 18), response = frame(0x30, 146);
    assert(uart.port.receive(event) == 18);
    uart.line(150 * ms);
    assert(uart.received.size() == 18); // the event sits in the FIFO
    assert(!uart.tick(200 * ms) && !uart.watch.polling()); // seen once
    assert(uart.tick(300 * ms)); // seen twice, no interrupt between: lost
    assert(uart.watch.polling() && uart.watch.lost == 1 && uart.watch.last_lost_ns == 300 * ms);
    assert(uart.received.size() == 36);
    // From here every tick services the UART and the watch reads no register.
    // A 146-byte response passes the 64-byte FIFO whole: the EC waits on RTS.
    const unsigned reads = uart.port.level_reads;
    size_t sent = 0;
    for (uint64_t t = 305; sent < response.size(); t += 5) {
        sent += uart.port.receive(std::vector<uint8_t>(response.begin() + sent, response.end()));
        uart.line(t * ms);
        assert(uart.tick(t * ms));
    }
    assert(uart.port.level_reads == reads);
    std::vector<uint8_t> expected = first;
    expected.insert(expected.end(), event.begin(), event.end());
    expected.insert(expected.end(), response.begin(), response.end());
    assert(uart.received == expected && uart.serviced == 1 && uart.watch.lost == 1);
}

void transmitDrainDoesNotHideTheLoss() {
    // The state read on the Surface: the transmit path drained RX about once a
    // second (UARTReceivedOnTransmit rising, UARTServicedInterrupts fixed)
    // while the EC kept sending.
    Controller uart;
    uart.watch.reset(uart.serviced);
    uart.line_delivers = false;
    assert(uart.port.receive(frame(0x40, 18)) == 18);
    assert(!uart.tick(100 * ms));
    assert(uart.transmit(frame(0x50, 10), 150 * ms)); // an ACK: drains the FIFO
    assert(uart.received.size() == 18 && uart.port.rx.empty());
    assert(uart.port.receive(frame(0x60, 18)) == 18); // the EC's next frame
    uart.line(160 * ms);
    assert(uart.tick(200 * ms) && uart.watch.lost == 1);
    assert(uart.received.size() == 36);
}

void lostTransmitInterruptMovesTheQueue() {
    Controller uart;
    uart.watch.reset(uart.serviced);
    uart.line_delivers = false;
    const auto request = frame(0x70, 200); // beyond the 64-byte FIFO
    assert(uart.transmit(request, 1 * ms));
    uart.line(2 * ms); // the FIFO empties onto the wire; the THRE interrupt is not delivered
    assert(uart.port.wire.size() == DWPort::Depth && uart.tx.size() == 200 - DWPort::Depth);
    assert(!uart.tick(100 * ms));
    assert(uart.tick(200 * ms) && uart.watch.lost == 1);
    for (uint64_t t = 205; uart.tx.pending(); t += 5) {
        uart.line(t * ms);
        assert(uart.tick(t * ms));
    }
    assert(uart.port.wire == request && !uart.thri);
}

void heldCTSIsNotALostInterrupt() {
    // #863: the EC holds CTS for 1.2 s. TX is queued behind a FIFO that is not
    // empty, so no THRE interrupt is due and none is missing.
    Controller uart;
    uart.watch.reset(uart.serviced);
    uart.port.cts = false;
    assert(uart.transmit(frame(0x80, 26), 1 * ms));
    for (uint64_t t = 100; t <= 1200; t += 100) {
        uart.line(t * ms);
        assert(!uart.tick(t * ms));
    }
    assert(!uart.watch.polling() && uart.watch.lost == 0);
    uart.port.cts = true;
    uart.line(1250 * ms);
    assert(uart.port.wire.size() == 26 && !uart.tx.pending() && uart.serviced == 1);
}

void returningInterruptEndsPolling() {
    Controller uart;
    uart.watch.reset(uart.serviced);
    uart.line_delivers = false;
    assert(uart.port.receive(frame(0x90, 18)) == 18);
    assert(!uart.tick(100 * ms) && uart.tick(200 * ms) && uart.watch.polling());
    uart.line_delivers = true;
    assert(uart.port.receive(frame(0xa0, 18)) == 18);
    uart.line(201 * ms);
    assert(uart.serviced == 1);
    assert(!uart.tick(205 * ms) && !uart.watch.polling()); // back to watching
    assert(uart.watch.lost == 1);
    // A reconnect (prepareCommunication) starts the watch again.
    uart.line_delivers = false;
    assert(uart.port.receive(frame(0xb0, 18)) == 18);
    assert(!uart.tick(300 * ms));
    uart.watch.reset(uart.serviced);
    assert(!uart.tick(400 * ms) && uart.tick(500 * ms) && uart.watch.lost == 2);
}
}

int main() {
    deliveredInterruptsNeverPoll();
    lostInterruptIsTakenOverByTheTimer();
    transmitDrainDoesNotHideTheLoss();
    lostTransmitInterruptMovesTheQueue();
    heldCTSIsNotALostInterrupt();
    returningInterruptEndsPolling();
    puts("PASS: interrupt watch (delivered, lost RX, transmit drain, lost THRE, held CTS, return and reconnect)");
}
