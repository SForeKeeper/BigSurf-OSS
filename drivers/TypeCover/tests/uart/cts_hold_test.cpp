// #863: the EC holds CTS while the host transmits. The production transmit
// queue (UARTTransport.hpp TransmitQueue, as VoodooUARTController drives it)
// runs against a DesignWare FIFO double whose transmitter stops while CTS is
// deasserted (auto flow control). Linux keeps such bytes queued
// (serdev_device_write_buf into the port's transmit buffer); the frames must
// leave whole and in order once CTS returns, however long it was held.
#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include <assert.h>
#include <stdio.h>
#include <vector>
using namespace BigSurfUART;

namespace {
const uint64_t ms = 1000000ULL;

struct DWPort {
    static const size_t Depth = 64;
    std::vector<uint8_t> fifo, wire;
    bool cts = true;
    unsigned reads = 0, writes = 0;
    bool fifoHasRoom() { ++reads; return fifo.size() < Depth; }
    bool fifoEmpty() { ++reads; return fifo.empty(); }
    void write(uint8_t byte) { ++writes; assert(fifo.size() < Depth); fifo.push_back(byte); }
    // The shift register sends while CTS is asserted; true when the FIFO ran empty
    // (the THRE interrupt with the TX trigger at "empty").
    bool shift() {
        if (!cts || fifo.empty()) return false;
        wire.insert(wire.end(), fifo.begin(), fifo.end());
        fifo.clear();
        return true;
    }
};

// The controller's sequence: queue, THRE interrupt on, prime the FIFO
// (transmitDataGated); each THRE interrupt fills again and turns the
// interrupt off once nothing is left (transmitAndReceiveData).
struct Controller {
    TransmitQueue<transmitCapacity> tx;
    DWPort port;
    bool thri = false;
    bool transmit(const std::vector<uint8_t> &frame, uint64_t now) {
        if (!tx.queue(frame.data(), frame.size(), now)) return false;
        thri = true;
        if (tx.fill(port, now)) thri = false;
        return true;
    }
    void run(uint64_t now) {
        while (thri && port.shift())
            if (tx.fill(port, now)) thri = false;
    }
};

std::vector<uint8_t> frame(uint8_t tag, size_t length) {
    std::vector<uint8_t> f(length);
    f[0] = 0xaa; f[1] = 0x55; // SYN
    for (size_t i = 2; i < length; ++i) f[i] = static_cast<uint8_t>(tag + i);
    return f;
}

void heldCTSKeepsEveryFrame() {
    Controller uart;
    const auto ack1 = frame(0x10, 10), request = frame(0x40, 26), ack2 = frame(0x20, 10),
               retry = request, ack3 = frame(0x30, 10);
    uart.port.cts = false; // EC busy: its RTS (our CTS) deasserted for 1.2 s
    assert(uart.transmit(ack1, 1 * ms)); // uptime is never 0 (DelayStat: 0 = no stamp)
    assert(uart.transmit(request, 1 * ms));
    assert(uart.transmit(ack2, 5 * ms));
    assert(!uart.tx.lateBacklog(60 * ms)); // the old 50 ms timeout cleared the FIFO here
    assert(uart.transmit(retry, 1000 * ms)); // SSH ACK timeout: the request again
    assert(uart.tx.lateBacklog(1000 * ms) && !uart.tx.lateBacklog(1001 * ms)); // one snapshot
    assert(uart.transmit(ack3, 1001 * ms)); // 82 bytes: more than the FIFO holds
    assert(uart.port.fifo.size() == DWPort::Depth && uart.tx.size() == 82 - DWPort::Depth);
    assert(uart.port.wire.empty() && uart.thri);
    uart.run(1100 * ms);
    assert(uart.port.wire.empty()); // still held: nothing lost, nothing sent
    uart.port.cts = true;
    uart.run(1200 * ms);
    std::vector<uint8_t> expected;
    for (const auto *f : {&ack1, &request, &ack2, &retry, &ack3}) expected.insert(expected.end(), f->begin(), f->end());
    assert(uart.port.wire == expected); // whole frames, in order
    assert(!uart.thri && !uart.tx.pending() && !uart.tx.size());
    assert(uart.tx.backlog.late == 1 && uart.tx.backlog.max_ns == 1199 * ms);
    assert(uart.tx.high == 82 - DWPort::Depth); // the software queue beyond the FIFO
}

void fullQueueRefusesWholeFrame() {
    Controller uart;
    uart.port.cts = false;
    const auto f = frame(0x50, 64);
    size_t accepted = 0;
    while (uart.transmit(f, 0)) ++accepted;
    assert(accepted == (transmitCapacity + DWPort::Depth) / 64); // FIFO plus queue
    const size_t queued = uart.tx.size();
    assert(!uart.tx.queue(f.data(), f.size(), 0) && uart.tx.size() == queued); // no partial frame
    uart.port.cts = true;
    uart.run(10 * ms);
    assert(uart.port.wire.size() == accepted * 64 && !uart.thri);
    assert(uart.transmit(f, 11 * ms)); // room again
}

void registerBudget() {
    Controller uart;
    // Nothing queued: an RX interrupt's fill touches no TX register.
    assert(uart.tx.fill(uart.port, 0) && uart.port.reads == 0 && uart.port.writes == 0);
    // A 10-byte ACK into an empty FIFO: 10 room reads, 10 writes, 1 empty read.
    assert(uart.transmit(frame(0x60, 10), 1 * ms));
    assert(uart.port.writes == 10 && uart.port.reads == 11 && uart.thri);
    // The THRE interrupt when the FIFO ran empty: one read, interrupt off.
    uart.run(2 * ms);
    assert(uart.port.reads == 12 && uart.port.writes == 10 && !uart.thri);
    assert(uart.tx.backlog.max_ns == 1 * ms && !uart.tx.backlog.late);
    // Stop (stopCommunication) drops what is queued and ends the backlog.
    uart.port.cts = false;
    assert(uart.transmit(frame(0x70, 100), 3 * ms) && uart.tx.pending());
    uart.tx.clear();
    assert(!uart.tx.pending() && !uart.tx.size() && uart.tx.age(4 * ms) == 0);
}
}

int main() {
    heldCTSKeepsEveryFrame();
    fullQueueRefusesWholeFrame();
    registerBudget();
    // A CTS stall keeps the last ACK in the hardware FIFO after software TX
    // empties. The production standby drain must leave those bytes intact.
    Controller uart;
    auto ack = frame(0x70, 10);
    uart.port.cts = false;
    assert(uart.transmit(ack, ms));
    unsigned elapsed = 0;
    auto drain = [&] {
        return drainForStandby([&] { return uart.tx.pending(); }, [&] { uart.tx.fill(uart.port, ms); },
            [&] { return uart.port.fifoEmpty(); }, [&] { ++elapsed; uart.port.shift(); });
    };
    assert(!drain() && elapsed == 100 && uart.port.fifo == ack);
    uart.port.cts = true;
    assert(drain() && uart.port.wire == ack && elapsed == 101);
    puts("PASS: CTS hold keeps frames whole and in order, full queue refuses whole frames, TX register budget");
}
